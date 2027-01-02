/// @file
/// @brief Self-Contained BLAKE3 Cryptographic Hasher, `StableHash128`, and `Digest256`.
///
/// Zero-dependency C++23 (`-fno-exceptions -fno-rtti`) implementation of the
/// standard BLAKE3 hash function and `derive_key` domain-separation mode,
/// producing bit-identical digests to the reference Rust `blake3` and C
/// `libblake3` implementations.

#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace sv {

/// Compact 128-bit cryptographic hash suitable for content-addressed identity and
/// interface early-cutoff digests.
struct StableHash128 {
  /// Low 64 bits (little-endian bytes `[0..8)` of a BLAKE3 digest).
  uint64_t lo = 0;
  /// High 64 bits (little-endian bytes `[8..16)` of a BLAKE3 digest).
  uint64_t hi = 0;

  /// Returns `true` when both halves are zero.
  [[nodiscard]] constexpr bool IsZero() const noexcept { return lo == 0u && hi == 0u; }

  /// Equality comparison operator.
  constexpr bool operator==(const StableHash128&) const noexcept = default;
  /// Three-way comparison operator.
  constexpr auto operator<=>(const StableHash128&) const noexcept = default;

  /// Formats this 128-bit hash as 32 lowercase hexadecimal characters matching the
  /// first 16 bytes of a standard BLAKE3 hex digest.
  [[nodiscard]] std::string ToHex() const;

  /// Parses 32 hexadecimal characters (case-insensitive) into a `StableHash128`.
  [[nodiscard]] static std::optional<StableHash128> FromHex(std::string_view hex) noexcept;
};

/// Full 256-bit cryptographic digest (32 raw bytes in canonical BLAKE3 output order).
struct Digest256 {
  /// Raw 32-byte digest payload.
  std::array<uint8_t, 32> bytes{};

  /// Returns `true` when all 32 bytes are zero.
  [[nodiscard]] constexpr bool IsZero() const noexcept {
    for (const uint8_t b : bytes) {
      if (b != 0u) {
        return false;
      }
    }
    return true;
  }

  /// Equality comparison operator.
  constexpr bool operator==(const Digest256&) const noexcept = default;
  /// Three-way comparison operator.
  constexpr auto operator<=>(const Digest256&) const noexcept = default;

  /// Formats this 256-bit digest as 64 lowercase hexadecimal characters.
  [[nodiscard]] std::string ToHex() const;

  /// Parses 64 hexadecimal characters (case-insensitive) into a `Digest256`.
  [[nodiscard]] static std::optional<Digest256> FromHex(std::string_view hex) noexcept;

  /// Truncates the first 16 bytes of this 256-bit digest into a `StableHash128`.
  [[nodiscard]] constexpr StableHash128 Truncate128() const noexcept {
    uint64_t lo = 0;
    uint64_t hi = 0;
    for (size_t i = 0; i < 8u; ++i) {
      lo |= static_cast<uint64_t>(bytes[i]) << (i * 8u);
      hi |= static_cast<uint64_t>(bytes[8u + i]) << (i * 8u);
    }
    return StableHash128{.lo = lo, .hi = hi};
  }
};

/// Incremental streaming BLAKE3 hasher supporting standard hashing and domain-separated
/// key derivation (`WithDomain`).
class Blake3Hasher {
 public:
  /// Constructs a standard unkeyed BLAKE3 hasher.
  Blake3Hasher() noexcept;

  /// Constructs a domain-separated BLAKE3 hasher using standard BLAKE3 `derive_key`
  /// mode for `context`.
  [[nodiscard]] static Blake3Hasher WithDomain(std::string_view context) noexcept;

  /// Feeds raw bytes into the hasher.
  void Update(std::span<const uint8_t> data) noexcept;

  /// Feeds UTF-8 / raw character bytes into the hasher.
  void Update(std::string_view text) noexcept;

  /// Feeds a single byte into the hasher.
  void UpdateU8(uint8_t value) noexcept;

  /// Feeds a 32-bit unsigned integer in canonical little-endian byte order.
  void UpdateU32(uint32_t value) noexcept;

  /// Feeds a 64-bit unsigned integer in canonical little-endian byte order.
  void UpdateU64(uint64_t value) noexcept;

  /// Feeds a 64-bit little-endian length prefix followed by `text` bytes.
  void UpdateLengthPrefixed(std::string_view text) noexcept;

  /// Computes and returns the 256-bit BLAKE3 digest without mutating hasher state.
  [[nodiscard]] Digest256 Finalize256() const noexcept;

  /// Computes and returns the truncated 128-bit BLAKE3 digest without mutating hasher state.
  [[nodiscard]] StableHash128 Finalize128() const noexcept;

  /// One-shot 256-bit BLAKE3 hash of raw bytes.
  [[nodiscard]] static Digest256 Hash256(std::span<const uint8_t> data) noexcept;

  /// One-shot 256-bit BLAKE3 hash of a string view.
  [[nodiscard]] static Digest256 Hash256(std::string_view text) noexcept;

  /// One-shot 128-bit BLAKE3 hash of raw bytes.
  [[nodiscard]] static StableHash128 Hash128(std::span<const uint8_t> data) noexcept;

  /// One-shot 128-bit BLAKE3 hash of a string view.
  [[nodiscard]] static StableHash128 Hash128(std::string_view text) noexcept;

 private:
  struct ChunkState {
    std::array<uint32_t, 8> chaining_value{};
    uint64_t chunk_counter = 0;
    std::array<uint8_t, 64> block{};
    uint8_t block_len = 0;
    uint8_t blocks_compressed = 0;
    uint32_t flags = 0;

    [[nodiscard]] size_t Len() const noexcept {
      return (static_cast<size_t>(blocks_compressed) * 64u) + static_cast<size_t>(block_len);
    }
    [[nodiscard]] uint32_t StartFlag() const noexcept { return blocks_compressed == 0u ? 1u : 0u; }
  };

  Blake3Hasher(const std::array<uint32_t, 8>& key_words, uint32_t flags) noexcept;
  void AddChunkChainingValue(std::array<uint32_t, 8> new_cv, uint64_t total_chunks) noexcept;

  ChunkState chunk_state_{};
  std::array<uint32_t, 8> key_words_{};
  std::array<std::array<uint32_t, 8>, 54> cv_stack_{};
  uint8_t cv_stack_len_ = 0;
  uint32_t flags_ = 0;
};

}  // namespace sv

namespace std {

/// Standard hash specialization for `sv::StableHash128`.
template <>
struct hash<sv::StableHash128> {
  /// Returns a 64-bit hash combining both halves of `h`.
  [[nodiscard]] size_t operator()(const sv::StableHash128& h) const noexcept {
    // Mix both 64-bit halves cleanly for hash containers.
    const uint64_t mixed = h.lo ^ (h.hi * 0x9e3779b97f4a7c15ULL);
    return static_cast<size_t>(mixed ^ (mixed >> 32u));
  }
};

/// Standard hash specialization for `sv::Digest256`.
template <>
struct hash<sv::Digest256> {
  /// Returns a 64-bit hash derived from `d`.
  [[nodiscard]] size_t operator()(const sv::Digest256& d) const noexcept {
    return hash<sv::StableHash128>{}(d.Truncate128());
  }
};

}  // namespace std
