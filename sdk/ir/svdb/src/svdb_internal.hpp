/// @file
/// @brief Internal shared hashing, file I/O, and unit section codecs for `sv::db`.

#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/db/svdb.hpp"
#include "sv/syntax/interface_summary.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"

namespace sv::db::detail {

inline constexpr uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ULL;
inline constexpr uint64_t kFnvPrime = 0x100000001b3ULL;

class Fnv1a64Hasher {
 public:
  void Update(std::span<const uint8_t> data) noexcept {
    for (const uint8_t b : data) {
      hash_ ^= static_cast<uint64_t>(b);
      hash_ *= kFnvPrime;
    }
  }

  void UpdateByte(uint8_t b) noexcept {
    hash_ ^= static_cast<uint64_t>(b);
    hash_ *= kFnvPrime;
  }

  void UpdateU32(uint32_t v) noexcept {
    std::array<uint8_t, 4> buf{};
    for (size_t i = 0; i < buf.size(); ++i) {
      buf[i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xffu);
    }
    Update(buf);
  }

  void UpdateU64(uint64_t v) noexcept {
    std::array<uint8_t, 8> buf{};
    for (size_t i = 0; i < buf.size(); ++i) {
      buf[i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xffu);
    }
    Update(buf);
  }

  [[nodiscard]] uint64_t Finish() const noexcept { return hash_; }

 private:
  uint64_t hash_ = kFnvOffsetBasis;
};

[[nodiscard]] Result<std::vector<uint8_t>> ReadFileBytes(const std::filesystem::path& path);

[[nodiscard]] uint64_t ComputeSectionChecksum(std::span<const uint8_t> data,
                                              uint32_t header_flags) noexcept;

[[nodiscard]] Result<std::vector<uint8_t>> EncodePreprocessedUnitSection(
    const syntax::PreprocessOutput& pp, const syntax::SourceManager& sm,
    std::span<const Diagnostic> diagnostics = {});

[[nodiscard]] Result<syntax::PreprocessOutput> DecodePreprocessedUnitSection(
    std::span<const uint8_t> sec_bytes, syntax::SourceManager& sm,
    std::vector<Diagnostic>* out_diagnostics = nullptr);

[[nodiscard]] Result<std::vector<uint8_t>> EncodeInterfaceSummarySection(
    const syntax::ReducedInterfaceSummary& bmi);

[[nodiscard]] Result<syntax::ReducedInterfaceSummary> DecodeInterfaceSummarySection(
    std::span<const uint8_t> sec_bytes);

}  // namespace sv::db::detail
