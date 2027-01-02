/// @file
/// @brief Self-Contained BLAKE3 Cryptographic Hasher Implementation.

#include "sv/base/hash.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace sv {

namespace {

constexpr size_t kBlockLen = 64u;
constexpr size_t kChunkLen = 1024u;

constexpr uint32_t kFlagChunkEnd = 1u << 1u;
constexpr uint32_t kFlagParent = 1u << 2u;
constexpr uint32_t kFlagRoot = 1u << 3u;
constexpr uint32_t kFlagDeriveKeyContext = 1u << 5u;
constexpr uint32_t kFlagDeriveKeyMaterial = 1u << 6u;

constexpr std::array<uint32_t, 8> kIv = {
    0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
    0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
};

constexpr std::array<size_t, 16> kMsgPermutation = {
    2u, 6u, 3u, 10u, 7u, 0u, 4u, 13u, 1u, 11u, 12u, 5u, 9u, 14u, 15u, 8u,
};

constexpr std::string_view kHexDigits = "0123456789abcdef";

[[nodiscard]] constexpr int ParseHexNibble(char ch) noexcept {
  if (ch >= '0' && ch <= '9') {
    return ch - '0';
  }
  if (ch >= 'a' && ch <= 'f') {
    return 10 + (ch - 'a');
  }
  if (ch >= 'A' && ch <= 'F') {
    return 10 + (ch - 'A');
  }
  return -1;
}

[[nodiscard]] inline uint32_t LoadLe32(const uint8_t* ptr) noexcept {
  return static_cast<uint32_t>(ptr[0]) | (static_cast<uint32_t>(ptr[1]) << 8u) |
         (static_cast<uint32_t>(ptr[2]) << 16u) | (static_cast<uint32_t>(ptr[3]) << 24u);
}

inline void StoreLe32(uint8_t* ptr, uint32_t v) noexcept {
  ptr[0] = static_cast<uint8_t>(v & 0xffu);
  ptr[1] = static_cast<uint8_t>((v >> 8u) & 0xffu);
  ptr[2] = static_cast<uint8_t>((v >> 16u) & 0xffu);
  ptr[3] = static_cast<uint8_t>((v >> 24u) & 0xffu);
}

[[nodiscard]] inline std::array<uint32_t, 16> WordsFromLeBytes64(
    const std::array<uint8_t, kBlockLen>& block) noexcept {
  std::array<uint32_t, 16> words{};
  for (size_t i = 0; i < 16u; ++i) {
    words[i] = LoadLe32(block.data() + (i * 4u));
  }
  return words;
}

inline void G(std::array<uint32_t, 16>& s, size_t a, size_t b, size_t c, size_t d, uint32_t mx,
              uint32_t my) noexcept {
  s[a] = s[a] + s[b] + mx;
  s[d] = std::rotr(s[d] ^ s[a], 16);
  s[c] = s[c] + s[d];
  s[b] = std::rotr(s[b] ^ s[c], 12);
  s[a] = s[a] + s[b] + my;
  s[d] = std::rotr(s[d] ^ s[a], 8);
  s[c] = s[c] + s[d];
  s[b] = std::rotr(s[b] ^ s[c], 7);
}

inline void Round(std::array<uint32_t, 16>& state, const std::array<uint32_t, 16>& m) noexcept {
  // Mix columns.
  G(state, 0u, 4u, 8u, 12u, m[0], m[1]);
  G(state, 1u, 5u, 9u, 13u, m[2], m[3]);
  G(state, 2u, 6u, 10u, 14u, m[4], m[5]);
  G(state, 3u, 7u, 11u, 15u, m[6], m[7]);
  // Mix diagonals.
  G(state, 0u, 5u, 10u, 15u, m[8], m[9]);
  G(state, 1u, 6u, 11u, 12u, m[10], m[11]);
  G(state, 2u, 7u, 8u, 13u, m[12], m[13]);
  G(state, 3u, 4u, 9u, 14u, m[14], m[15]);
}

[[nodiscard]] inline std::array<uint32_t, 16> Permute(const std::array<uint32_t, 16>& m) noexcept {
  std::array<uint32_t, 16> out{};
  for (size_t i = 0; i < 16u; ++i) {
    out[i] = m[kMsgPermutation[i]];
  }
  return out;
}

[[nodiscard]] std::array<uint32_t, 16> Compress(const std::array<uint32_t, 8>& cv,
                                                const std::array<uint32_t, 16>& block_words,
                                                uint64_t counter, uint32_t block_len,
                                                uint32_t flags) noexcept {
  std::array<uint32_t, 16> state = {
      cv[0],
      cv[1],
      cv[2],
      cv[3],
      cv[4],
      cv[5],
      cv[6],
      cv[7],
      kIv[0],
      kIv[1],
      kIv[2],
      kIv[3],
      static_cast<uint32_t>(counter),
      static_cast<uint32_t>(counter >> 32u),
      block_len,
      flags,
  };

  std::array<uint32_t, 16> m = block_words;
  Round(state, m);  // round 1
  m = Permute(m);
  Round(state, m);  // round 2
  m = Permute(m);
  Round(state, m);  // round 3
  m = Permute(m);
  Round(state, m);  // round 4
  m = Permute(m);
  Round(state, m);  // round 5
  m = Permute(m);
  Round(state, m);  // round 6
  m = Permute(m);
  Round(state, m);  // round 7

  for (size_t i = 0; i < 8u; ++i) {
    state[i] ^= state[i + 8u];
    state[i + 8u] ^= cv[i];
  }
  return state;
}

[[nodiscard]] inline std::array<uint32_t, 8> First8Words(
    const std::array<uint32_t, 16>& state) noexcept {
  std::array<uint32_t, 8> out{};
  for (size_t i = 0; i < 8u; ++i) {
    out[i] = state[i];
  }
  return out;
}

struct OutputNode {
  std::array<uint32_t, 8> input_chaining_value{};
  std::array<uint32_t, 16> block_words{};
  uint64_t counter = 0;
  uint32_t block_len = 0;
  uint32_t flags = 0;

  [[nodiscard]] std::array<uint32_t, 8> ChainingValue() const noexcept {
    return First8Words(Compress(input_chaining_value, block_words, counter, block_len, flags));
  }

  [[nodiscard]] Digest256 RootDigest256() const noexcept {
    const std::array<uint32_t, 16> words =
        Compress(input_chaining_value, block_words, 0u, block_len, flags | kFlagRoot);
    Digest256 digest;
    for (size_t i = 0; i < 8u; ++i) {
      StoreLe32(digest.bytes.data() + (i * 4u), words[i]);
    }
    return digest;
  }
};

[[nodiscard]] OutputNode MakeParentOutput(const std::array<uint32_t, 8>& left_cv,
                                          const std::array<uint32_t, 8>& right_cv,
                                          const std::array<uint32_t, 8>& key_words,
                                          uint32_t flags) noexcept {
  std::array<uint32_t, 16> block_words{};
  for (size_t i = 0; i < 8u; ++i) {
    block_words[i] = left_cv[i];
    block_words[8u + i] = right_cv[i];
  }
  return OutputNode{
      .input_chaining_value = key_words,
      .block_words = block_words,
      .counter = 0u,
      .block_len = static_cast<uint32_t>(kBlockLen),
      .flags = kFlagParent | flags,
  };
}

}  // namespace

std::string StableHash128::ToHex() const {
  std::string out(32u, '0');
  for (size_t i = 0; i < 8u; ++i) {
    const auto b_lo = static_cast<uint32_t>((lo >> (i * 8u)) & 0xffu);
    out[i * 2u] = kHexDigits[(b_lo >> 4u) & 0x0fu];
    out[(i * 2u) + 1u] = kHexDigits[b_lo & 0x0fu];

    const auto b_hi = static_cast<uint32_t>((hi >> (i * 8u)) & 0xffu);
    out[16u + (i * 2u)] = kHexDigits[(b_hi >> 4u) & 0x0fu];
    out[16u + (i * 2u) + 1u] = kHexDigits[b_hi & 0x0fu];
  }
  return out;
}

std::optional<StableHash128> StableHash128::FromHex(std::string_view hex) noexcept {
  if (hex.size() != 32u) {
    return std::nullopt;
  }
  StableHash128 out;
  for (size_t i = 0; i < 16u; ++i) {
    const int hi_nib = ParseHexNibble(hex[i * 2u]);
    const int lo_nib = ParseHexNibble(hex[(i * 2u) + 1u]);
    if (hi_nib < 0 || lo_nib < 0) {
      return std::nullopt;
    }
    const uint64_t byte = (static_cast<uint64_t>(hi_nib) << 4u) | static_cast<uint64_t>(lo_nib);
    if (i < 8u) {
      out.lo |= byte << (i * 8u);
    } else {
      out.hi |= byte << ((i - 8u) * 8u);
    }
  }
  return out;
}

std::string Digest256::ToHex() const {
  std::string out(64u, '0');
  for (size_t i = 0; i < 32u; ++i) {
    const auto b = static_cast<uint32_t>(bytes[i]);
    out[i * 2u] = kHexDigits[(b >> 4u) & 0x0fu];
    out[(i * 2u) + 1u] = kHexDigits[b & 0x0fu];
  }
  return out;
}

std::optional<Digest256> Digest256::FromHex(std::string_view hex) noexcept {
  if (hex.size() != 64u) {
    return std::nullopt;
  }
  Digest256 out;
  for (size_t i = 0; i < 32u; ++i) {
    const int hi_nib = ParseHexNibble(hex[i * 2u]);
    const int lo_nib = ParseHexNibble(hex[(i * 2u) + 1u]);
    if (hi_nib < 0 || lo_nib < 0) {
      return std::nullopt;
    }
    out.bytes[i] =
        static_cast<uint8_t>((static_cast<uint32_t>(hi_nib) << 4u) | static_cast<uint32_t>(lo_nib));
  }
  return out;
}

Blake3Hasher::Blake3Hasher() noexcept : Blake3Hasher(kIv, 0u) {}

Blake3Hasher::Blake3Hasher(const std::array<uint32_t, 8>& key_words, uint32_t flags) noexcept
    : key_words_(key_words), flags_(flags) {
  chunk_state_.chaining_value = key_words_;
  chunk_state_.flags = flags_;
}

Blake3Hasher Blake3Hasher::WithDomain(std::string_view context) noexcept {
  Blake3Hasher context_hasher(kIv, kFlagDeriveKeyContext);
  context_hasher.Update(context);
  const Digest256 context_key = context_hasher.Finalize256();
  std::array<uint32_t, 8> context_key_words{};
  for (size_t i = 0; i < 8u; ++i) {
    context_key_words[i] = LoadLe32(context_key.bytes.data() + (i * 4u));
  }
  return {context_key_words, kFlagDeriveKeyMaterial};
}

void Blake3Hasher::AddChunkChainingValue(std::array<uint32_t, 8> new_cv,
                                         uint64_t total_chunks) noexcept {
  while ((total_chunks & 1ULL) == 0u) {
    --cv_stack_len_;
    new_cv = MakeParentOutput(cv_stack_[cv_stack_len_], new_cv, key_words_, flags_).ChainingValue();
    total_chunks >>= 1u;
  }
  cv_stack_[cv_stack_len_] = new_cv;
  ++cv_stack_len_;
}

void Blake3Hasher::Update(std::span<const uint8_t> data) noexcept {
  size_t offset = 0;
  while (offset < data.size()) {
    if (chunk_state_.Len() == kChunkLen) {
      const OutputNode chunk_out{
          .input_chaining_value = chunk_state_.chaining_value,
          .block_words = WordsFromLeBytes64(chunk_state_.block),
          .counter = chunk_state_.chunk_counter,
          .block_len = static_cast<uint32_t>(chunk_state_.block_len),
          .flags = chunk_state_.flags | chunk_state_.StartFlag() | kFlagChunkEnd,
      };
      const std::array<uint32_t, 8> chunk_cv = chunk_out.ChainingValue();
      const uint64_t total_chunks = chunk_state_.chunk_counter + 1u;
      AddChunkChainingValue(chunk_cv, total_chunks);
      chunk_state_ = ChunkState{};
      chunk_state_.chaining_value = key_words_;
      chunk_state_.chunk_counter = total_chunks;
      chunk_state_.flags = flags_;
    }

    const size_t chunk_want = kChunkLen - chunk_state_.Len();
    const size_t take = std::min(chunk_want, data.size() - offset);
    size_t consumed = 0;
    while (consumed < take) {
      if (chunk_state_.block_len == kBlockLen) {
        const std::array<uint32_t, 16> block_words = WordsFromLeBytes64(chunk_state_.block);
        chunk_state_.chaining_value = First8Words(Compress(
            chunk_state_.chaining_value, block_words, chunk_state_.chunk_counter,
            static_cast<uint32_t>(kBlockLen), chunk_state_.flags | chunk_state_.StartFlag()));
        ++chunk_state_.blocks_compressed;
        chunk_state_.block.fill(0u);
        chunk_state_.block_len = 0u;
      }
      const size_t block_want = kBlockLen - static_cast<size_t>(chunk_state_.block_len);
      const size_t block_take = std::min(block_want, take - consumed);
      std::memcpy(chunk_state_.block.data() + chunk_state_.block_len,
                  data.data() + offset + consumed, block_take);
      chunk_state_.block_len = static_cast<uint8_t>(chunk_state_.block_len + block_take);
      consumed += block_take;
    }
    offset += take;
  }
}

void Blake3Hasher::Update(std::string_view text) noexcept {
  if (text.empty()) {
    return;
  }
  Update(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}

void Blake3Hasher::UpdateU8(uint8_t value) noexcept {
  const std::array<uint8_t, 1> buf = {value};
  Update(buf);
}

void Blake3Hasher::UpdateU32(uint32_t value) noexcept {
  std::array<uint8_t, 4> buf{};
  StoreLe32(buf.data(), value);
  Update(buf);
}

void Blake3Hasher::UpdateU64(uint64_t value) noexcept {
  std::array<uint8_t, 8> buf{};
  for (size_t i = 0; i < 8u; ++i) {
    buf[i] = static_cast<uint8_t>((value >> (i * 8u)) & 0xffu);
  }
  Update(buf);
}

void Blake3Hasher::UpdateLengthPrefixed(std::string_view text) noexcept {
  UpdateU64(static_cast<uint64_t>(text.size()));
  Update(text);
}

Digest256 Blake3Hasher::Finalize256() const noexcept {
  OutputNode output{
      .input_chaining_value = chunk_state_.chaining_value,
      .block_words = WordsFromLeBytes64(chunk_state_.block),
      .counter = chunk_state_.chunk_counter,
      .block_len = static_cast<uint32_t>(chunk_state_.block_len),
      .flags = chunk_state_.flags | chunk_state_.StartFlag() | kFlagChunkEnd,
  };
  size_t parent_nodes_remaining = cv_stack_len_;
  while (parent_nodes_remaining > 0u) {
    --parent_nodes_remaining;
    output = MakeParentOutput(cv_stack_[parent_nodes_remaining], output.ChainingValue(), key_words_,
                              flags_);
  }
  return output.RootDigest256();
}

StableHash128 Blake3Hasher::Finalize128() const noexcept {
  return Finalize256().Truncate128();
}

Digest256 Blake3Hasher::Hash256(std::span<const uint8_t> data) noexcept {
  Blake3Hasher hasher;
  hasher.Update(data);
  return hasher.Finalize256();
}

Digest256 Blake3Hasher::Hash256(std::string_view text) noexcept {
  Blake3Hasher hasher;
  hasher.Update(text);
  return hasher.Finalize256();
}

StableHash128 Blake3Hasher::Hash128(std::span<const uint8_t> data) noexcept {
  return Hash256(data).Truncate128();
}

StableHash128 Blake3Hasher::Hash128(std::string_view text) noexcept {
  return Hash256(text).Truncate128();
}

}  // namespace sv
