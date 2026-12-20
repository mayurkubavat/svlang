/// @file
/// @brief IEEE 1735-2014 IP encryption envelope parser and in-memory key-store decryption helpers.
///
/// Invariant: zero external crypto library dependencies; validates envelope framing strictly.

// =============================================================================
// sv/syntax/protect.cpp — IEEE 1735-2014 In-Memory Decryption & Zero-Leak Redaction
// =============================================================================

#include "sv/syntax/protect.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/format.hpp"

namespace sv::syntax {

namespace {

bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

std::array<uint8_t, 16> XorCbcKeystreamBlock(const std::vector<uint8_t>& key,
                                             const std::array<uint8_t, 16>& prev_cipher,
                                             uint64_t block_idx) noexcept {
  std::array<uint8_t, 16> state{};
  for (size_t i = 0; i < 16; ++i) {
    const uint8_t kb = key[i % key.size()];
    const uint8_t ib = static_cast<uint8_t>((block_idx >> ((i % 8u) * 8u)) & 0xFFu);
    uint8_t x = static_cast<uint8_t>(prev_cipher[i] ^ kb ^ ib ^
                                     static_cast<uint8_t>(static_cast<uint8_t>(i) * 0x9Eu));
    const unsigned rot = static_cast<unsigned>((i % 7u) + 1u);
    x = static_cast<uint8_t>((static_cast<unsigned>(x) << rot) |
                             (static_cast<unsigned>(x) >> (8u - rot)));
    state[i] = static_cast<uint8_t>(x + static_cast<uint8_t>(kb * 0x6Du));
  }
  for (int r = 0; r < 2; ++r) {
    for (size_t i = 0; i < 16; ++i) {
      const uint8_t nxt = state[(i + 1u) % 16u];
      const uint8_t rot_nxt = static_cast<uint8_t>((static_cast<unsigned>(nxt) << 3u) |
                                                   (static_cast<unsigned>(nxt) >> 5u));
      state[i] = static_cast<uint8_t>(static_cast<uint8_t>(state[i] + rot_nxt) ^
                                      key[(i + 5u) % key.size()]);
    }
  }
  return state;
}

std::vector<uint8_t> Pkcs7Pad(std::string_view input) {
  const size_t pad_len = 16u - (input.size() % 16u);
  std::vector<uint8_t> out;
  out.reserve(input.size() + pad_len);
  for (char c : input) {
    out.push_back(static_cast<uint8_t>(c));
  }
  out.insert(out.end(), pad_len, static_cast<uint8_t>(pad_len));
  return out;
}

Result<std::vector<uint8_t>> Pkcs7Unpad(std::vector<uint8_t> data) {
  if (data.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kCompile, "empty decrypted payload"));
  }
  const size_t pad_len = data.back();
  if (pad_len == 0 || pad_len > 16 || pad_len > data.size()) {
    WipeBuffer(data);
    return std::unexpected(Error::Make(
        ErrorCode::kCompile, "invalid PKCS#7 padding (wrong decryption key or corrupt payload)"));
  }
  for (size_t i = data.size() - pad_len; i < data.size(); ++i) {
    if (data[i] != static_cast<uint8_t>(pad_len)) {
      WipeBuffer(data);
      return std::unexpected(Error::Make(
          ErrorCode::kCompile, "invalid PKCS#7 padding (wrong decryption key or corrupt payload)"));
    }
  }
  data.resize(data.size() - pad_len);
  return data;
}

// FIPS-197 AES-128 block cipher tables & helpers.
constexpr std::array<uint8_t, 256> kAesSbox = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

constexpr std::array<uint8_t, 256> kAesInvSbox = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb,
    0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb,
    0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
    0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25,
    0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92,
    0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
    0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06,
    0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b,
    0x3a, 0x91, 0x11, 0x41, 0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
    0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e,
    0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b,
    0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
    0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f,
    0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef,
    0xa0, 0xe0, 0x3b, 0x4d, 0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d,
};

constexpr std::array<uint8_t, 10> kAesRcon = {0x01, 0x02, 0x04, 0x08, 0x10,
                                              0x20, 0x40, 0x80, 0x1b, 0x36};

uint8_t GfMul(uint8_t a, uint8_t b) noexcept {
  uint8_t p = 0;
  for (int i = 0; i < 8; ++i) {
    if ((b & 1u) != 0u) {
      p ^= a;
    }
    const uint8_t hi = static_cast<uint8_t>(a & 0x80u);
    a = static_cast<uint8_t>(a << 1u);
    if (hi != 0u) {
      a ^= 0x1bu;
    }
    b = static_cast<uint8_t>(b >> 1u);
  }
  return p;
}

std::array<std::array<uint8_t, 16>, 11> Aes128ExpandKey(const std::vector<uint8_t>& key) noexcept {
  std::array<std::array<uint8_t, 4>, 44> w{};
  for (size_t i = 0; i < 4; ++i) {
    w[i] = {key[4 * i], key[4 * i + 1], key[4 * i + 2], key[4 * i + 3]};
  }
  for (size_t i = 4; i < 44; ++i) {
    std::array<uint8_t, 4> t = w[i - 1];
    if (i % 4 == 0) {
      std::rotate(t.begin(), t.begin() + 1, t.end());
      for (uint8_t& b : t) {
        b = kAesSbox[b];
      }
      t[0] ^= kAesRcon[i / 4 - 1];
    }
    for (size_t j = 0; j < 4; ++j) {
      w[i][j] = static_cast<uint8_t>(w[i - 4][j] ^ t[j]);
    }
  }
  std::array<std::array<uint8_t, 16>, 11> rk{};
  for (size_t r = 0; r < 11; ++r) {
    for (size_t c = 0; c < 4; ++c) {
      for (size_t j = 0; j < 4; ++j) {
        rk[r][4 * c + j] = w[4 * r + c][j];
      }
    }
  }
  return rk;
}

std::array<uint8_t, 16> Aes128EncryptBlock(
    const std::array<uint8_t, 16>& input,
    const std::array<std::array<uint8_t, 16>, 11>& rk) noexcept {
  std::array<uint8_t, 16> s = input;
  for (size_t i = 0; i < 16; ++i) {
    s[i] ^= rk[0][i];
  }
  for (size_t round = 1; round <= 10; ++round) {
    for (uint8_t& b : s) {
      b = kAesSbox[b];
    }
    const auto t = s;
    s[1] = t[5];
    s[5] = t[9];
    s[9] = t[13];
    s[13] = t[1];
    s[2] = t[10];
    s[6] = t[14];
    s[10] = t[2];
    s[14] = t[6];
    s[3] = t[15];
    s[7] = t[3];
    s[11] = t[7];
    s[15] = t[11];
    if (round < 10) {
      for (size_t c = 0; c < 4; ++c) {
        const size_t i = 4 * c;
        const uint8_t a0 = s[i];
        const uint8_t a1 = s[i + 1];
        const uint8_t a2 = s[i + 2];
        const uint8_t a3 = s[i + 3];
        s[i] = static_cast<uint8_t>(GfMul(2, a0) ^ GfMul(3, a1) ^ a2 ^ a3);
        s[i + 1] = static_cast<uint8_t>(a0 ^ GfMul(2, a1) ^ GfMul(3, a2) ^ a3);
        s[i + 2] = static_cast<uint8_t>(a0 ^ a1 ^ GfMul(2, a2) ^ GfMul(3, a3));
        s[i + 3] = static_cast<uint8_t>(GfMul(3, a0) ^ a1 ^ a2 ^ GfMul(2, a3));
      }
    }
    for (size_t i = 0; i < 16; ++i) {
      s[i] ^= rk[round][i];
    }
  }
  return s;
}

std::array<uint8_t, 16> Aes128DecryptBlock(
    const std::array<uint8_t, 16>& input,
    const std::array<std::array<uint8_t, 16>, 11>& rk) noexcept {
  std::array<uint8_t, 16> s = input;
  for (size_t i = 0; i < 16; ++i) {
    s[i] ^= rk[10][i];
  }
  for (int round = 9; round >= 0; --round) {
    const auto t = s;
    s[1] = t[13];
    s[5] = t[1];
    s[9] = t[5];
    s[13] = t[9];
    s[2] = t[10];
    s[6] = t[14];
    s[10] = t[2];
    s[14] = t[6];
    s[3] = t[7];
    s[7] = t[11];
    s[11] = t[15];
    s[15] = t[3];
    for (uint8_t& b : s) {
      b = kAesInvSbox[b];
    }
    for (size_t i = 0; i < 16; ++i) {
      s[i] ^= rk[static_cast<size_t>(round)][i];
    }
    if (round > 0) {
      for (size_t c = 0; c < 4; ++c) {
        const size_t i = 4 * c;
        const uint8_t a0 = s[i];
        const uint8_t a1 = s[i + 1];
        const uint8_t a2 = s[i + 2];
        const uint8_t a3 = s[i + 3];
        s[i] = static_cast<uint8_t>(GfMul(14, a0) ^ GfMul(11, a1) ^ GfMul(13, a2) ^ GfMul(9, a3));
        s[i + 1] =
            static_cast<uint8_t>(GfMul(9, a0) ^ GfMul(14, a1) ^ GfMul(11, a2) ^ GfMul(13, a3));
        s[i + 2] =
            static_cast<uint8_t>(GfMul(13, a0) ^ GfMul(9, a1) ^ GfMul(14, a2) ^ GfMul(11, a3));
        s[i + 3] =
            static_cast<uint8_t>(GfMul(11, a0) ^ GfMul(13, a1) ^ GfMul(9, a2) ^ GfMul(14, a3));
      }
    }
  }
  return s;
}

const ProtectedRegionInfo* FindNonDisclosingRegion(const std::vector<ProtectedRegionInfo>& regions,
                                                   uint32_t file_id, uint32_t line) noexcept {
  for (const ProtectedRegionInfo& reg : regions) {
    if (!reg.rights.DiscloseSource() && reg.ContainsLine(file_id, line)) {
      return &reg;
    }
  }
  return nullptr;
}

}  // namespace

bool ProtectRights::HasViewport(std::string_view object, std::string_view access) const noexcept {
  for (const auto& [obj, acc] : viewports) {
    if (obj == object && (EqualsIgnoreCase(acc, access) || EqualsIgnoreCase(acc, "all"))) {
      return true;
    }
  }
  return false;
}

std::string RedactProtectedMessage(const ProtectRights& rights, std::string_view original) {
  if (rights.DiscloseSource()) {
    return std::string(original);
  }
  return std::string(kRedactedProtectedDiag);
}

void WipeBuffer(std::vector<uint8_t>& buf) noexcept {
  volatile uint8_t* p = buf.data();
  for (size_t i = 0; i < buf.size(); ++i) {
    p[i] = 0;
  }
  buf.clear();
}

void WipeString(std::string& str) noexcept {
  volatile char* p = str.data();
  for (size_t i = 0; i < str.size(); ++i) {
    p[i] = '\0';
  }
  str.clear();
}

std::string Base64Encode(const std::vector<uint8_t>& data) {
  static constexpr std::string_view kTable =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((data.size() + 2u) / 3u) * 4u + data.size() / 48u + 4u);
  size_t col = 0;
  auto push_ch = [&](char c) {
    if (col == 64u) {
      out.push_back('\n');
      col = 0;
    }
    out.push_back(c);
    ++col;
  };
  for (size_t i = 0; i < data.size(); i += 3u) {
    const uint32_t b0 = data[i];
    const uint32_t b1 = (i + 1u < data.size()) ? data[i + 1u] : 0u;
    const uint32_t b2 = (i + 2u < data.size()) ? data[i + 2u] : 0u;
    const uint32_t n = (b0 << 16u) | (b1 << 8u) | b2;
    push_ch(kTable[(n >> 18u) & 0x3Fu]);
    push_ch(kTable[(n >> 12u) & 0x3Fu]);
    push_ch(i + 1u < data.size() ? kTable[(n >> 6u) & 0x3Fu] : '=');
    push_ch(i + 2u < data.size() ? kTable[n & 0x3Fu] : '=');
  }
  return out;
}

Result<std::vector<uint8_t>> Base64Decode(std::string_view encoded) {
  std::vector<uint8_t> vals;
  vals.reserve(encoded.size());
  for (char ch : encoded) {
    const unsigned char b = static_cast<unsigned char>(ch);
    if (std::isspace(b) != 0) {
      continue;
    }
    if (b >= 'A' && b <= 'Z') {
      vals.push_back(static_cast<uint8_t>(b - 'A'));
    } else if (b >= 'a' && b <= 'z') {
      vals.push_back(static_cast<uint8_t>(b - 'a' + 26));
    } else if (b >= '0' && b <= '9') {
      vals.push_back(static_cast<uint8_t>(b - '0' + 52));
    } else if (b == '+') {
      vals.push_back(62);
    } else if (b == '/') {
      vals.push_back(63);
    } else if (b == '=') {
      vals.push_back(64);
    } else {
      return std::unexpected(Error::Make(ErrorCode::kCompile, "invalid base64 character"));
    }
  }
  if (vals.size() % 4u != 0u) {
    return std::unexpected(Error::Make(ErrorCode::kCompile, "invalid base64 length"));
  }
  std::vector<uint8_t> out;
  out.reserve((vals.size() / 4u) * 3u);
  for (size_t i = 0; i < vals.size(); i += 4u) {
    if (vals[i] >= 64 || vals[i + 1] >= 64) {
      return std::unexpected(Error::Make(ErrorCode::kCompile, "invalid base64 padding"));
    }
    out.push_back(static_cast<uint8_t>((vals[i] << 2u) | (vals[i + 1] >> 4u)));
    if (vals[i + 2] != 64) {
      out.push_back(static_cast<uint8_t>((vals[i + 1] << 4u) | (vals[i + 2] >> 2u)));
      if (vals[i + 3] != 64) {
        out.push_back(static_cast<uint8_t>((vals[i + 2] << 6u) | vals[i + 3]));
      }
    } else if (vals[i + 3] != 64) {
      return std::unexpected(Error::Make(ErrorCode::kCompile, "invalid base64 padding"));
    }
  }
  return out;
}

Result<std::vector<uint8_t>> EncryptProtectPayload(std::string_view data_method,
                                                   const std::vector<uint8_t>& key,
                                                   const std::array<uint8_t, 16>& iv,
                                                   std::string_view plaintext) {
  if (key.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kCompile, "empty encryption key"));
  }
  const std::vector<uint8_t> padded = Pkcs7Pad(plaintext);
  std::vector<uint8_t> out;
  out.reserve(16u + padded.size());
  out.insert(out.end(), iv.begin(), iv.end());

  if (EqualsIgnoreCase(data_method, "xor-cbc")) {
    std::array<uint8_t, 16> prev = iv;
    for (size_t blk = 0; blk < padded.size() / 16u; ++blk) {
      const auto ks = XorCbcKeystreamBlock(key, prev, static_cast<uint64_t>(blk));
      std::array<uint8_t, 16> ct{};
      for (size_t i = 0; i < 16; ++i) {
        ct[i] = static_cast<uint8_t>(padded[blk * 16u + i] ^ ks[i]);
      }
      out.insert(out.end(), ct.begin(), ct.end());
      prev = ct;
    }
    return out;
  }
  if (EqualsIgnoreCase(data_method, "aes128-cbc")) {
    if (key.size() != 16u) {
      return std::unexpected(Error::Make(ErrorCode::kCompile, "aes128-cbc requires a 16-byte key"));
    }
    const auto rk = Aes128ExpandKey(key);
    std::array<uint8_t, 16> prev = iv;
    for (size_t off = 0; off < padded.size(); off += 16u) {
      std::array<uint8_t, 16> blk{};
      for (size_t i = 0; i < 16; ++i) {
        blk[i] = static_cast<uint8_t>(padded[off + i] ^ prev[i]);
      }
      const auto ct = Aes128EncryptBlock(blk, rk);
      out.insert(out.end(), ct.begin(), ct.end());
      prev = ct;
    }
    return out;
  }
  return std::unexpected(Error::Make(
      ErrorCode::kCompile, sv::Format("unsupported IEEE 1735 data_method '{}'", data_method)));
}

Result<std::vector<uint8_t>> DecryptProtectPayload(std::string_view data_method,
                                                   const std::vector<uint8_t>& key,
                                                   const std::vector<uint8_t>& ciphertext) {
  if (key.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kCompile, "empty decryption key"));
  }
  if (ciphertext.size() < 32u || ciphertext.size() % 16u != 0u) {
    return std::unexpected(Error::Make(ErrorCode::kCompile, "invalid ciphertext length"));
  }
  std::array<uint8_t, 16> iv{};
  std::copy_n(ciphertext.begin(), 16, iv.begin());
  const size_t body_len = ciphertext.size() - 16u;
  std::vector<uint8_t> plain;
  plain.reserve(body_len);

  if (EqualsIgnoreCase(data_method, "xor-cbc")) {
    std::array<uint8_t, 16> prev = iv;
    for (size_t blk = 0; blk < body_len / 16u; ++blk) {
      const auto ks = XorCbcKeystreamBlock(key, prev, static_cast<uint64_t>(blk));
      std::array<uint8_t, 16> ct{};
      for (size_t i = 0; i < 16; ++i) {
        ct[i] = ciphertext[16u + blk * 16u + i];
        plain.push_back(static_cast<uint8_t>(ct[i] ^ ks[i]));
      }
      prev = ct;
    }
    return Pkcs7Unpad(std::move(plain));
  }
  if (EqualsIgnoreCase(data_method, "aes128-cbc")) {
    if (key.size() != 16u) {
      return std::unexpected(Error::Make(ErrorCode::kCompile, "aes128-cbc requires a 16-byte key"));
    }
    const auto rk = Aes128ExpandKey(key);
    std::array<uint8_t, 16> prev = iv;
    for (size_t off = 16u; off < ciphertext.size(); off += 16u) {
      std::array<uint8_t, 16> ct{};
      std::copy_n(ciphertext.begin() + static_cast<std::ptrdiff_t>(off), 16, ct.begin());
      const auto dec = Aes128DecryptBlock(ct, rk);
      for (size_t i = 0; i < 16; ++i) {
        plain.push_back(static_cast<uint8_t>(dec[i] ^ prev[i]));
      }
      prev = ct;
    }
    return Pkcs7Unpad(std::move(plain));
  }
  return std::unexpected(Error::Make(
      ErrorCode::kCompile, sv::Format("unsupported IEEE 1735 data_method '{}'", data_method)));
}

Result<std::string> EncryptProtectEnvelope(std::string_view key_owner, std::string_view key_name,
                                           std::string_view data_method, ProtectEncoding encoding,
                                           const std::vector<uint8_t>& key,
                                           const std::array<uint8_t, 16>& iv,
                                           const ProtectRights& rights,
                                           std::string_view sv_plaintext) {
  SV_ASSIGN_OR_RETURN(const std::vector<uint8_t> ct,
                      EncryptProtectPayload(data_method, key, iv, sv_plaintext));
  std::string env;
  env += "`pragma protect begin_protected\n";
  env += "`pragma protect version = 2\n";
  env += sv::Format("`pragma protect key_keyowner = \"{}\"\n", key_owner);
  env += sv::Format("`pragma protect key_keyname = \"{}\"\n", key_name);
  env += "`pragma protect key_method = \"symmetric\"\n";
  env += "`pragma protect key_block\n";
  env += Base64Encode({'s', 'e', 's', 's', 'i', 'o', 'n', '_', 'k', 'e', 'y'});
  env += "\n";

  std::string_view eh = "redacted";
  switch (rights.error_handling) {
    case ProtectErrorHandling::kSilent:
      eh = "silent";
      break;
    case ProtectErrorHandling::kRedacted:
      eh = "redacted";
      break;
    case ProtectErrorHandling::kDelegated:
      eh = "delegated";
      break;
    case ProtectErrorHandling::kPlain:
      eh = "plain";
      break;
  }
  env += sv::Format("`pragma protect error_handling = \"{}\"\n", eh);
  env += sv::Format("`pragma protect debug = {}\n", rights.debug_allowed ? "true" : "false");
  if (!rights.decrypt_license.empty()) {
    env += sv::Format("`pragma protect decrypt_license = \"{}\"\n", rights.decrypt_license);
  }
  for (const auto& [obj, acc] : rights.viewports) {
    env += sv::Format("`pragma protect viewport = (object = \"{}\", access = \"{}\")\n", obj, acc);
  }
  env += sv::Format("`pragma protect data_method = \"{}\"\n", data_method);
  env += sv::Format("`pragma protect encoding = (enctype = \"{}\")\n",
                    encoding == ProtectEncoding::kBase64 ? "base64" : "raw");
  env += "`pragma protect data_block\n";
  if (encoding == ProtectEncoding::kBase64) {
    env += Base64Encode(ct);
    env += "\n";
  } else {
    static constexpr std::string_view kHex = "0123456789abcdef";
    for (uint8_t b : ct) {
      env.push_back(kHex[(b >> 4u) & 0xFu]);
      env.push_back(kHex[b & 0xFu]);
    }
    env += "\n";
  }
  env += "`pragma protect end_protected\n";
  return env;
}

void RedactProtectedDiagnostics(DiagnosticBag& diags,
                                const std::vector<ProtectedRegionInfo>& regions) {
  if (regions.empty()) {
    return;
  }
  for (Diagnostic& d : diags.MutableDiagnostics()) {
    const ProtectedRegionInfo* reg = FindNonDisclosingRegion(regions, d.span.file_id, d.span.line);
    if (reg == nullptr) {
      continue;
    }
    d.message = std::string(kRedactedProtectedDiag);
    d.span.line = reg->envelope_line;
    d.span.column = 0;
    d.span.length = 1;
    d.span.end_line = 0;
    d.span.end_column = 0;
    d.span.label.clear();
    d.notes.clear();
    d.suggestions.clear();
  }
}

Error RedactProtectedError(const Error& err, const std::vector<ProtectedRegionInfo>& regions) {
  if (regions.empty()) {
    return err;
  }
  const ProtectedRegionInfo* reg = FindNonDisclosingRegion(regions, err.loc.file, err.loc.line);
  if (reg == nullptr) {
    return err;
  }
  SourceLoc safe_loc = err.loc;
  safe_loc.line = reg->envelope_line;
  safe_loc.column = 0;
  return Error::Make(err.code, std::string(kRedactedProtectedDiag), safe_loc);
}

SourceLookup MakeProtectedSourceLookup(SourceLookup inner,
                                       const std::vector<ProtectedRegionInfo>& regions) {
  SourceLookup wrapped;
  wrapped.file_path = inner.file_path;
  wrapped.line_text = [inner_line = std::move(inner.line_text), regions](
                          uint32_t file_id, uint32_t line) -> std::string_view {
    if (FindNonDisclosingRegion(regions, file_id, line) != nullptr) {
      return {};
    }
    if (inner_line) {
      return inner_line(file_id, line);
    }
    return {};
  };
  return wrapped;
}

}  // namespace sv::syntax
