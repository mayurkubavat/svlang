/// @file
/// @brief Cross-Platform Read-Only Memory-Mapped File (`MappedFile`).
///
/// Zero-dependency move-only RAII wrapper around POSIX `mmap(PROT_READ, MAP_PRIVATE)`
/// and Windows `CreateFileMappingW` / `MapViewOfFile`, handling empty 0-byte files
/// cleanly without invoking `mmap` with length 0.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>

#include "sv/base/error.hpp"

namespace sv {

/// Move-only RAII read-only memory-mapped file view.
class MappedFile {
 public:
  MappedFile() noexcept = default;
  MappedFile(const MappedFile&) = delete;
  MappedFile& operator=(const MappedFile&) = delete;

  /// Move constructor transferring ownership of the mapped view.
  MappedFile(MappedFile&& other) noexcept;

  /// Move assignment operator releasing any existing mapping and taking ownership of `other`.
  MappedFile& operator=(MappedFile&& other) noexcept;

  /// Unmaps the file view if currently mapped.
  ~MappedFile() noexcept;

  /// Opens and memory-maps `path` read-only. Empty 0-byte regular files succeed with an
  /// empty `Data()` span and `IsOpen() == true`.
  [[nodiscard]] static Result<MappedFile> Open(const std::filesystem::path& path);

  /// Returns a read-only byte span over the mapped file contents.
  [[nodiscard]] std::span<const uint8_t> Data() const noexcept {
    if (data_ == nullptr || size_ == 0u) {
      return {};
    }
    return {data_, size_};
  }

  /// Returns the mapped file size in bytes.
  [[nodiscard]] size_t Size() const noexcept { return size_; }

  /// Returns `true` when the mapped file has zero bytes.
  [[nodiscard]] bool Empty() const noexcept { return size_ == 0u; }

  /// Returns `true` when this object holds an opened (possibly empty) file mapping.
  [[nodiscard]] bool IsOpen() const noexcept { return open_; }

  /// Explicitly releases the underlying OS mapping.
  void Close() noexcept;

 private:
  const uint8_t* data_ = nullptr;
  size_t size_ = 0;
  bool open_ = false;
};

}  // namespace sv
