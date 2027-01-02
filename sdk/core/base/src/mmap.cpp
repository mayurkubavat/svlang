/// @file
/// @brief Cross-Platform Read-Only Memory-Mapped File Implementation.

#include "sv/base/mmap.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <utility>

#include "sv/base/format.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#endif

namespace sv {

MappedFile::MappedFile(MappedFile&& other) noexcept
    : data_(std::exchange(other.data_, nullptr)),
      size_(std::exchange(other.size_, 0u)),
      open_(std::exchange(other.open_, false)) {}

MappedFile& MappedFile::operator=(MappedFile&& other) noexcept {
  if (this != &other) {
    Close();
    data_ = std::exchange(other.data_, nullptr);
    size_ = std::exchange(other.size_, 0u);
    open_ = std::exchange(other.open_, false);
  }
  return *this;
}

MappedFile::~MappedFile() noexcept {
  Close();
}

void MappedFile::Close() noexcept {
  if (data_ != nullptr && size_ > 0u) {
#ifdef _WIN32
    ::UnmapViewOfFile(data_);
#else
    ::munmap(const_cast<uint8_t*>(data_), size_);
#endif
  }
  data_ = nullptr;
  size_ = 0u;
  open_ = false;
}

Result<MappedFile> MappedFile::Open(const std::filesystem::path& path) {
#ifdef _WIN32
  const std::wstring wpath = path.wstring();
  HANDLE file_handle =
      ::CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file_handle == INVALID_HANDLE_VALUE) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, sv::Format("failed to open '{}' for memory mapping", path.string())));
  }

  if (::GetFileType(file_handle) != FILE_TYPE_DISK) {
    ::CloseHandle(file_handle);
    return std::unexpected(Error::Make(
        ErrorCode::kIo, sv::Format("cannot memory-map non-disk file '{}'", path.string())));
  }

  LARGE_INTEGER file_size{};
  if (::GetFileSizeEx(file_handle, &file_size) == 0 || file_size.QuadPart < 0 ||
      std::cmp_greater(file_size.QuadPart, std::numeric_limits<size_t>::max())) {
    ::CloseHandle(file_handle);
    return std::unexpected(Error::Make(
        ErrorCode::kIo, sv::Format("invalid or unsupported size for '{}'", path.string())));
  }

  if (file_size.QuadPart == 0) {
    ::CloseHandle(file_handle);
    MappedFile mapped;
    mapped.open_ = true;
    return mapped;
  }

  const auto byte_size = static_cast<size_t>(file_size.QuadPart);
  HANDLE mapping_handle = ::CreateFileMappingW(file_handle, nullptr, PAGE_READONLY, 0, 0, nullptr);
  if (mapping_handle == nullptr) {
    ::CloseHandle(file_handle);
    return std::unexpected(Error::Make(
        ErrorCode::kIo, sv::Format("failed to create file mapping for '{}'", path.string())));
  }

  void* view = ::MapViewOfFile(mapping_handle, FILE_MAP_READ, 0, 0, 0);
  ::CloseHandle(mapping_handle);
  ::CloseHandle(file_handle);
  if (view == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("failed to map view of '{}'", path.string())));
  }

  MappedFile mapped;
  mapped.data_ = static_cast<const uint8_t*>(view);
  mapped.size_ = byte_size;
  mapped.open_ = true;
  return mapped;
#else
  const std::string native = path.string();
  unsigned open_flags = static_cast<unsigned>(O_RDONLY) | static_cast<unsigned>(O_NONBLOCK);
#ifdef O_CLOEXEC
  open_flags |= static_cast<unsigned>(O_CLOEXEC);
#endif
  const int fd = ::open(native.c_str(), static_cast<int>(open_flags));
  if (fd < 0) {
    const int err = errno;
    return std::unexpected(Error::Make(
        ErrorCode::kIo, sv::Format("failed to open '{}': {}", native, std::strerror(err))));
  }

  struct stat st{};
  if (::fstat(fd, &st) != 0) {
    const int err = errno;
    ::close(fd);
    return std::unexpected(Error::Make(
        ErrorCode::kIo, sv::Format("failed to stat '{}': {}", native, std::strerror(err))));
  }

  if (!S_ISREG(st.st_mode)) {
    ::close(fd);
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("cannot memory-map non-regular file '{}'", native)));
  }

  if (st.st_size < 0 || std::cmp_greater(st.st_size, std::numeric_limits<size_t>::max())) {
    ::close(fd);
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid or unsupported size for '{}'", native)));
  }

  if (st.st_size == 0) {
    ::close(fd);
    MappedFile mapped;
    mapped.open_ = true;
    return mapped;
  }

  const auto byte_size = static_cast<size_t>(st.st_size);
  void* ptr = ::mmap(nullptr, byte_size, PROT_READ, MAP_PRIVATE, fd, 0);
  const int map_err = errno;
  ::close(fd);
  if (ptr == MAP_FAILED) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, sv::Format("failed to mmap '{}': {}", native, std::strerror(map_err))));
  }

  MappedFile mapped;
  mapped.data_ = static_cast<const uint8_t*>(ptr);
  mapped.size_ = byte_size;
  mapped.open_ = true;
  return mapped;
#endif
}

}  // namespace sv
