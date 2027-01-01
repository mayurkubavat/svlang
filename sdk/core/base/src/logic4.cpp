/// @file
/// @brief Arbitrary-width 4-state IEEE 1800-2023 `Logic4` arithmetic, bitwise, and literal parser.
///
/// Invariant: small values (`<= 128` bits) stay inline; `ParseSvLiteral` caps bit width and
/// validates all digits.

#include "sv/base/logic4.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstring>
#include <limits>
#include <optional>

namespace sv {

void Logic4::AllocZeroHeap() {
  heap_words_.assign(static_cast<size_t>(word_count_) * 2u, 0u);
}

void Logic4::MaskTop() noexcept {
  if (word_count_ > 0u) {
    const uint32_t mask = TopWordMask(width_);
    ValDataMut()[word_count_ - 1u] &= mask;
    XzDataMut()[word_count_ - 1u] &= mask;
  }
}

Logic4 Logic4::AllX(uint32_t width, bool is_signed) {
  Logic4 out(width, is_signed);
  uint32_t* xz = out.XzDataMut();
  std::fill(xz, xz + out.word_count_, 0xFFFF'FFFFu);
  out.MaskTop();
  return out;
}

Logic4 Logic4::AllZ(uint32_t width, bool is_signed) {
  Logic4 out(width, is_signed);
  uint32_t* val = out.ValDataMut();
  uint32_t* xz = out.XzDataMut();
  std::fill(val, val + out.word_count_, 0xFFFF'FFFFu);
  std::fill(xz, xz + out.word_count_, 0xFFFF'FFFFu);
  out.MaskTop();
  return out;
}

Logic4 Logic4::FromU64Heap(uint32_t width, uint64_t value, bool is_signed) {
  Logic4 out(width, is_signed);
  uint32_t* val = out.ValDataMut();
  val[0] = static_cast<uint32_t>(value & 0xFFFF'FFFFu);
  val[1] = static_cast<uint32_t>(value >> 32u);
  return out;
}

Logic4 Logic4::FromWordPairHeap(uint32_t width, uint64_t val, uint64_t xz, bool is_signed) {
  Logic4 out(width, is_signed);
  uint32_t* dst_v = out.ValDataMut();
  uint32_t* dst_x = out.XzDataMut();
  dst_v[0] = static_cast<uint32_t>(val & 0xFFFF'FFFFu);
  dst_v[1] = static_cast<uint32_t>(val >> 32u);
  dst_x[0] = static_cast<uint32_t>(xz & 0xFFFF'FFFFu);
  dst_x[1] = static_cast<uint32_t>(xz >> 32u);
  return out;
}

Logic4 Logic4::FromI64(uint32_t width, int64_t value, bool is_signed) {
  Logic4 out(width, is_signed);
  uint32_t* val = out.ValDataMut();
  const uint32_t fill = value < 0 ? 0xFFFF'FFFFu : 0u;
  if (fill != 0u) {
    std::fill(val, val + out.word_count_, fill);
  }
  const auto bits = static_cast<uint64_t>(value);
  val[0] = static_cast<uint32_t>(bits & 0xFFFF'FFFFu);
  if (out.word_count_ > 1u) {
    val[1] = static_cast<uint32_t>(bits >> 32u);
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::FromPlanesSpan(uint32_t width, bool is_signed, std::span<const uint32_t> val_words,
                              std::span<const uint32_t> xz_words) {
  Logic4 out(width, is_signed);
  const size_t wc = out.word_count_;
  uint32_t* dst_v = out.ValDataMut();
  uint32_t* dst_x = out.XzDataMut();
  const size_t copy_v = std::min(wc, val_words.size());
  const size_t copy_x = std::min(wc, xz_words.size());
  if (copy_v > 0u) {
    std::memcpy(dst_v, val_words.data(), copy_v * sizeof(uint32_t));
  }
  if (copy_x > 0u) {
    std::memcpy(dst_x, xz_words.data(), copy_x * sizeof(uint32_t));
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::FromPlanes(uint32_t width, bool is_signed, std::vector<uint32_t> val_words,
                          std::vector<uint32_t> xz_words) {
  return FromPlanesSpan(width, is_signed, val_words, xz_words);
}

Bit4 Logic4::Bit(uint32_t index) const noexcept {
  if (index >= width_) {
    return Bit4::kZero;
  }
  const size_t wi = index / 32u;
  const uint32_t bi = index % 32u;
  const bool v = ((ValData()[wi] >> bi) & 1u) != 0u;
  const bool x = ((XzData()[wi] >> bi) & 1u) != 0u;
  if (!x) {
    return v ? Bit4::kOne : Bit4::kZero;
  }
  return v ? Bit4::kZ : Bit4::kX;
}

void Logic4::SetBit(uint32_t index, Bit4 bit) noexcept {
  if (index >= width_) {
    return;
  }
  const size_t wi = index / 32u;
  const uint32_t mask = 1u << (index % 32u);
  const bool v = (bit == Bit4::kOne || bit == Bit4::kZ);
  const bool x = (bit == Bit4::kX || bit == Bit4::kZ);
  uint32_t* val = ValDataMut();
  uint32_t* xz = XzDataMut();
  if (v) {
    val[wi] |= mask;
  } else {
    val[wi] &= ~mask;
  }
  if (x) {
    xz[wi] |= mask;
  } else {
    xz[wi] &= ~mask;
  }
}

bool Logic4::IsKnownHeap() const noexcept {
  const uint32_t* xz = XzData();
  for (uint32_t i = 0; i < word_count_; ++i) {
    if (xz[i] != 0u) {
      return false;
    }
  }
  return true;
}

bool Logic4::HasX() const noexcept {
  const uint32_t* val = ValData();
  const uint32_t* xz = XzData();
  for (uint32_t i = 0; i < word_count_; ++i) {
    if ((~val[i] & xz[i]) != 0u) {
      return true;
    }
  }
  return false;
}

bool Logic4::HasZ() const noexcept {
  const uint32_t* val = ValData();
  const uint32_t* xz = XzData();
  for (uint32_t i = 0; i < word_count_; ++i) {
    if ((val[i] & xz[i]) != 0u) {
      return true;
    }
  }
  return false;
}

uint32_t Logic4::UnknownBitCount() const noexcept {
  const uint32_t* xz = XzData();
  uint32_t count = 0u;
  for (uint32_t i = 0; i < word_count_; ++i) {
    const uint32_t mask = (i + 1u == word_count_) ? TopWordMask(width_) : 0xFFFF'FFFFu;
    count += static_cast<uint32_t>(std::popcount(xz[i] & mask));
  }
  return count;
}

bool Logic4::MatchesKnownBits(int64_t val) const noexcept {
  const auto uval = static_cast<uint64_t>(val);
  const uint32_t hi_fill = (signed_ && val < 0) ? 0xFFFF'FFFFu : 0u;
  const uint32_t* v = ValData();
  const uint32_t* x = XzData();
  for (uint32_t i = 0; i < word_count_; ++i) {
    uint32_t expected = hi_fill;
    if (i == 0u) {
      expected = static_cast<uint32_t>(uval & 0xFFFF'FFFFu);
    } else if (i == 1u) {
      expected = static_cast<uint32_t>(uval >> 32u);
    }
    const uint32_t mask = (i + 1u == word_count_) ? TopWordMask(width_) : 0xFFFF'FFFFu;
    const uint32_t known = (~x[i]) & mask;
    if (((v[i] ^ expected) & known) != 0u) {
      return false;
    }
  }
  return true;
}

std::optional<uint64_t> Logic4::ToU64Heap() const noexcept {
  const uint32_t* val = ValData();
  const uint32_t* xz = XzData();
  for (uint32_t i = 0u; i < word_count_; ++i) {
    if (xz[i] != 0u) {
      return std::nullopt;
    }
  }
  for (uint32_t i = 2u; i < word_count_; ++i) {
    if (val[i] != 0u) {
      return std::nullopt;
    }
  }
  return static_cast<uint64_t>(val[0]) | (static_cast<uint64_t>(val[1]) << 32u);
}

Logic4 Logic4::ToTwoState() const {
  Logic4 out(width_, signed_);
  const uint32_t* src_v = ValData();
  const uint32_t* src_x = XzData();
  uint32_t* dst_v = out.ValDataMut();
  for (uint32_t i = 0; i < word_count_; ++i) {
    dst_v[i] = src_v[i] & ~src_x[i];
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::Resize(uint32_t new_width, bool target_signed) const {
  const uint32_t w = new_width == 0 ? 1u : new_width;
  if (w == width_ && target_signed == signed_) {
    return *this;
  }
  Logic4 out(w, target_signed);
  const uint32_t copy_wc = std::min(word_count_, out.word_count_);
  const uint32_t* src_v = ValData();
  const uint32_t* src_x = XzData();
  uint32_t* dst_v = out.ValDataMut();
  uint32_t* dst_x = out.XzDataMut();
  std::memcpy(dst_v, src_v, static_cast<size_t>(copy_wc) * sizeof(uint32_t));
  std::memcpy(dst_x, src_x, static_cast<size_t>(copy_wc) * sizeof(uint32_t));

  if (w > width_ && signed_ && target_signed) {
    const Bit4 msb = Bit(width_ - 1u);
    if (msb != Bit4::kZero) {
      const uint32_t fill_v = (msb == Bit4::kOne || msb == Bit4::kZ) ? 0xFFFF'FFFFu : 0u;
      const uint32_t fill_x = (msb == Bit4::kX || msb == Bit4::kZ) ? 0xFFFF'FFFFu : 0u;
      const uint32_t rem = width_ % 32u;
      if (rem != 0u) {
        const uint32_t hi_mask = ~((1u << rem) - 1u);
        const uint32_t top_idx = word_count_ - 1u;
        dst_v[top_idx] |= (fill_v & hi_mask);
        dst_x[top_idx] |= (fill_x & hi_mask);
      }
      for (uint32_t i = word_count_; i < out.word_count_; ++i) {
        dst_v[i] = fill_v;
        dst_x[i] = fill_x;
      }
    }
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::ResizeForAssignSlow(uint32_t w, bool target_signed) const {
  Logic4 out(w, target_signed);
  const uint32_t copy_wc = std::min(word_count_, out.word_count_);
  const uint32_t* src_v = ValData();
  const uint32_t* src_x = XzData();
  uint32_t* dst_v = out.ValDataMut();
  uint32_t* dst_x = out.XzDataMut();
  std::memcpy(dst_v, src_v, static_cast<size_t>(copy_wc) * sizeof(uint32_t));
  std::memcpy(dst_x, src_x, static_cast<size_t>(copy_wc) * sizeof(uint32_t));

  if (w > width_ && signed_) {
    const Bit4 msb = Bit(width_ - 1u);
    if (msb != Bit4::kZero) {
      const uint32_t fill_v = (msb == Bit4::kOne || msb == Bit4::kZ) ? 0xFFFF'FFFFu : 0u;
      const uint32_t fill_x = (msb == Bit4::kX || msb == Bit4::kZ) ? 0xFFFF'FFFFu : 0u;
      const uint32_t rem = width_ % 32u;
      if (rem != 0u) {
        const uint32_t hi_mask = ~((1u << rem) - 1u);
        const uint32_t top_idx = word_count_ - 1u;
        dst_v[top_idx] |= (fill_v & hi_mask);
        dst_x[top_idx] |= (fill_x & hi_mask);
      }
      for (uint32_t i = word_count_; i < out.word_count_; ++i) {
        dst_v[i] = fill_v;
        dst_x[i] = fill_x;
      }
    }
  }
  out.MaskTop();
  return out;
}

bool Logic4::IsTrueHeap() const noexcept {
  const uint32_t* val = ValData();
  const uint32_t* xz = XzData();
  for (uint32_t i = 0; i < word_count_; ++i) {
    if ((val[i] & ~xz[i]) != 0u) {
      return true;
    }
  }
  return false;
}

Logic4 Logic4::BitNot() const {
  Logic4 out(width_, signed_);
  const uint32_t* src_v = ValData();
  const uint32_t* src_x = XzData();
  uint32_t* dst_v = out.ValDataMut();
  uint32_t* dst_x = out.XzDataMut();
  for (uint32_t i = 0; i < word_count_; ++i) {
    const uint32_t x = src_x[i];
    dst_v[i] = (~src_v[i]) & ~x;
    dst_x[i] = x;
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::BitAnd(const Logic4& rhs) const {
  const uint32_t w = std::max(width_, rhs.width_);
  const bool s = signed_ && rhs.signed_;
  Logic4 out(w, s);
  const uint32_t wc = out.word_count_;
  uint32_t* dst_v = out.ValDataMut();
  uint32_t* dst_x = out.XzDataMut();

  auto run_loop = [&](const uint32_t* av, const uint32_t* ax, const uint32_t* bv,
                      const uint32_t* bx) {
    for (uint32_t i = 0; i < wc; ++i) {
      const uint32_t a0 = ~av[i] & ~ax[i];
      const uint32_t b0 = ~bv[i] & ~bx[i];
      const uint32_t a1 = av[i] & ~ax[i];
      const uint32_t b1 = bv[i] & ~bx[i];
      const uint32_t known_zero = a0 | b0;
      const uint32_t known_one = a1 & b1;
      dst_v[i] = known_one;
      dst_x[i] = ~(known_zero | known_one);
    }
  };

  if (width_ == rhs.width_) {
    run_loop(ValData(), XzData(), rhs.ValData(), rhs.XzData());
  } else {
    const Logic4 a = (width_ == w) ? *this : Resize(w, s);
    const Logic4 b = (rhs.width_ == w) ? rhs : rhs.Resize(w, s);
    run_loop(a.ValData(), a.XzData(), b.ValData(), b.XzData());
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::BitOr(const Logic4& rhs) const {
  const uint32_t w = std::max(width_, rhs.width_);
  const bool s = signed_ && rhs.signed_;
  Logic4 out(w, s);
  const uint32_t wc = out.word_count_;
  uint32_t* dst_v = out.ValDataMut();
  uint32_t* dst_x = out.XzDataMut();

  auto run_loop = [&](const uint32_t* av, const uint32_t* ax, const uint32_t* bv,
                      const uint32_t* bx) {
    for (uint32_t i = 0; i < wc; ++i) {
      const uint32_t a0 = ~av[i] & ~ax[i];
      const uint32_t b0 = ~bv[i] & ~bx[i];
      const uint32_t a1 = av[i] & ~ax[i];
      const uint32_t b1 = bv[i] & ~bx[i];
      const uint32_t known_one = a1 | b1;
      const uint32_t known_zero = a0 & b0;
      dst_v[i] = known_one;
      dst_x[i] = ~(known_one | known_zero);
    }
  };

  if (width_ == rhs.width_) {
    run_loop(ValData(), XzData(), rhs.ValData(), rhs.XzData());
  } else {
    const Logic4 a = (width_ == w) ? *this : Resize(w, s);
    const Logic4 b = (rhs.width_ == w) ? rhs : rhs.Resize(w, s);
    run_loop(a.ValData(), a.XzData(), b.ValData(), b.XzData());
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::BitXor(const Logic4& rhs) const {
  const uint32_t w = std::max(width_, rhs.width_);
  const bool s = signed_ && rhs.signed_;
  Logic4 out(w, s);
  const uint32_t wc = out.word_count_;
  uint32_t* dst_v = out.ValDataMut();
  uint32_t* dst_x = out.XzDataMut();

  auto run_loop = [&](const uint32_t* av, const uint32_t* ax, const uint32_t* bv,
                      const uint32_t* bx) {
    for (uint32_t i = 0; i < wc; ++i) {
      const uint32_t x = ax[i] | bx[i];
      dst_v[i] = (av[i] ^ bv[i]) & ~x;
      dst_x[i] = x;
    }
  };

  if (width_ == rhs.width_) {
    run_loop(ValData(), XzData(), rhs.ValData(), rhs.XzData());
  } else {
    const Logic4 a = (width_ == w) ? *this : Resize(w, s);
    const Logic4 b = (rhs.width_ == w) ? rhs : rhs.Resize(w, s);
    run_loop(a.ValData(), a.XzData(), b.ValData(), b.XzData());
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::Add(const Logic4& rhs) const {
  const uint32_t w = std::max(width_, rhs.width_);
  const bool s = signed_ && rhs.signed_;
  if (!IsKnown() || !rhs.IsKnown()) {
    return AllX(w, s);
  }
  Logic4 out(w, s);
  const uint32_t wc = out.word_count_;
  uint32_t* dst_v = out.ValDataMut();

  auto run_loop = [&](const uint32_t* av, const uint32_t* bv) {
    uint64_t carry = 0;
    for (uint32_t i = 0; i < wc; ++i) {
      const uint64_t sum = static_cast<uint64_t>(av[i]) + static_cast<uint64_t>(bv[i]) + carry;
      dst_v[i] = static_cast<uint32_t>(sum & 0xFFFF'FFFFu);
      carry = sum >> 32u;
    }
  };

  if (width_ == rhs.width_) {
    run_loop(ValData(), rhs.ValData());
  } else {
    const Logic4 a = Resize(w, s);
    const Logic4 b = rhs.Resize(w, s);
    run_loop(a.ValData(), b.ValData());
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::Sub(const Logic4& rhs) const {
  const uint32_t w = std::max(width_, rhs.width_);
  const bool s = signed_ && rhs.signed_;
  if (!IsKnown() || !rhs.IsKnown()) {
    return AllX(w, s);
  }
  Logic4 out(w, s);
  const uint32_t wc = out.word_count_;
  uint32_t* dst_v = out.ValDataMut();

  auto run_loop = [&](const uint32_t* av, const uint32_t* bv) {
    uint64_t borrow = 0;
    for (uint32_t i = 0; i < wc; ++i) {
      const uint64_t a_val = av[i];
      const uint64_t b_val = static_cast<uint64_t>(bv[i]) + borrow;
      if (a_val >= b_val) {
        dst_v[i] = static_cast<uint32_t>(a_val - b_val);
        borrow = 0;
      } else {
        dst_v[i] = static_cast<uint32_t>((1ull << 32u) + a_val - b_val);
        borrow = 1;
      }
    }
  };

  if (width_ == rhs.width_) {
    run_loop(ValData(), rhs.ValData());
  } else {
    const Logic4 a = Resize(w, s);
    const Logic4 b = rhs.Resize(w, s);
    run_loop(a.ValData(), b.ValData());
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::Shl(uint32_t shift) const {
  if (shift >= width_) {
    return Zero(width_, signed_);
  }
  if (shift == 0u) {
    return *this;
  }
  Logic4 out(width_, signed_);
  const uint32_t word_shift = shift / 32u;
  const uint32_t bit_shift = shift % 32u;
  const uint32_t* src_v = ValData();
  const uint32_t* src_x = XzData();
  uint32_t* dst_v = out.ValDataMut();
  uint32_t* dst_x = out.XzDataMut();
  if (bit_shift == 0u) {
    for (uint32_t i = word_shift; i < word_count_; ++i) {
      dst_v[i] = src_v[i - word_shift];
      dst_x[i] = src_x[i - word_shift];
    }
  } else {
    const uint32_t rshift = 32u - bit_shift;
    for (uint32_t i = word_shift; i < word_count_; ++i) {
      const uint32_t src_i = i - word_shift;
      uint32_t vv = src_v[src_i] << bit_shift;
      uint32_t xx = src_x[src_i] << bit_shift;
      if (src_i > 0u) {
        vv |= (src_v[src_i - 1u] >> rshift);
        xx |= (src_x[src_i - 1u] >> rshift);
      }
      dst_v[i] = vv;
      dst_x[i] = xx;
    }
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::Shr(uint32_t shift) const {
  if (shift >= width_) {
    return Zero(width_, signed_);
  }
  if (shift == 0u) {
    return *this;
  }
  Logic4 out(width_, signed_);
  const uint32_t word_shift = shift / 32u;
  const uint32_t bit_shift = shift % 32u;
  const uint32_t* src_v = ValData();
  const uint32_t* src_x = XzData();
  uint32_t* dst_v = out.ValDataMut();
  uint32_t* dst_x = out.XzDataMut();
  if (bit_shift == 0u) {
    for (uint32_t i = 0; i + word_shift < word_count_; ++i) {
      dst_v[i] = src_v[i + word_shift];
      dst_x[i] = src_x[i + word_shift];
    }
  } else {
    const uint32_t lshift = 32u - bit_shift;
    for (uint32_t i = 0; i + word_shift < word_count_; ++i) {
      const uint32_t src_i = i + word_shift;
      uint32_t vv = src_v[src_i] >> bit_shift;
      uint32_t xx = src_x[src_i] >> bit_shift;
      if (src_i + 1u < word_count_) {
        vv |= (src_v[src_i + 1u] << lshift);
        xx |= (src_x[src_i + 1u] << lshift);
      }
      dst_v[i] = vv;
      dst_x[i] = xx;
    }
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::AShr(uint32_t shift) const {
  if (!signed_) {
    return Shr(shift);
  }
  const Bit4 sign = Bit(width_ - 1u);
  if (shift >= width_) {
    if (sign == Bit4::kZero) {
      return Zero(width_, true);
    }
    if (sign == Bit4::kX) {
      return AllX(width_, true);
    }
    if (sign == Bit4::kZ) {
      return AllZ(width_, true);
    }
    Logic4 ones(width_, true);
    for (uint32_t i = 0; i < width_; ++i) {
      ones.SetBit(i, Bit4::kOne);
    }
    return ones;
  }
  if (shift == 0u) {
    return *this;
  }
  Logic4 out = Shr(shift);
  for (uint32_t i = width_ - shift; i < width_; ++i) {
    out.SetBit(i, sign);
  }
  return out;
}

namespace {

bool IsAllZeroKnown(const Logic4& v) noexcept {
  const auto vals = v.ValWords();
  for (uint32_t w : vals) {
    if (w != 0u) {
      return false;
    }
  }
  return true;
}

bool IsOneKnown(const Logic4& v) noexcept {
  const auto vals = v.ValWords();
  if (vals.empty() || vals[0] != 1u) {
    return false;
  }
  for (size_t i = 1; i < vals.size(); ++i) {
    if (vals[i] != 0u) {
      return false;
    }
  }
  return true;
}

bool IsAllOnesKnown(const Logic4& v) noexcept {
  for (uint32_t i = 0; i < v.Width(); ++i) {
    if (v.Bit(i) != Bit4::kOne) {
      return false;
    }
  }
  return true;
}

int CompareUnsignedKnown(const Logic4& a, const Logic4& b) noexcept {
  const uint32_t w = std::max(a.Width(), b.Width());
  for (uint32_t i = w; i-- > 0;) {
    const bool ba = (i < a.Width()) && (a.Bit(i) == Bit4::kOne);
    const bool bb = (i < b.Width()) && (b.Bit(i) == Bit4::kOne);
    if (ba != bb) {
      return ba ? 1 : -1;
    }
  }
  return 0;
}

Logic4 NegateKnown(const Logic4& v) {
  return Logic4::Zero(v.Width(), v.IsSigned()).Sub(v);
}

std::pair<Logic4, Logic4> DivModUnsignedKnown(const Logic4& num, const Logic4& den) {
  const uint32_t w = num.Width();
  Logic4 quot = Logic4::Zero(w, false);
  Logic4 rem = Logic4::Zero(w, false);
  uint32_t top = w;
  while (top > 0u && num.Bit(top - 1u) != Bit4::kOne) {
    --top;
  }
  for (uint32_t i = top; i-- > 0;) {
    rem = rem.Shl(1u);
    if (num.Bit(i) == Bit4::kOne) {
      rem.SetBit(0u, Bit4::kOne);
    }
    if (CompareUnsignedKnown(rem, den) >= 0) {
      rem = rem.Sub(den);
      quot.SetBit(i, Bit4::kOne);
    }
  }
  return {std::move(quot), std::move(rem)};
}

}  // namespace

Logic4 Logic4::Mul(const Logic4& rhs) const {
  const uint32_t w = std::max(width_, rhs.width_);
  const bool sg = signed_ && rhs.signed_;
  if (!IsKnown() || !rhs.IsKnown()) {
    return AllX(w, sg);
  }
  const Logic4 sa = (width_ == w && signed_ == sg) ? *this : Resize(w, sg);
  const Logic4 sb = (rhs.width_ == w && rhs.signed_ == sg) ? rhs : rhs.Resize(w, sg);
  if (w <= 64u) {
    return FromU64(w, sa.ToU64().value_or(0u) * sb.ToU64().value_or(0u), sg);
  }
  Logic4 out(w, sg);
  const uint32_t wc = out.word_count_;
  const uint32_t* av = sa.ValData();
  const uint32_t* bv = sb.ValData();
  uint32_t* dv = out.ValDataMut();
  for (uint32_t i = 0; i < wc; ++i) {
    if (av[i] == 0u) {
      continue;
    }
    uint64_t carry = 0;
    for (uint32_t j = 0; i + j < wc; ++j) {
      const uint64_t cur = static_cast<uint64_t>(dv[i + j]) +
                           static_cast<uint64_t>(av[i]) * static_cast<uint64_t>(bv[j]) + carry;
      dv[i + j] = static_cast<uint32_t>(cur & 0xFFFF'FFFFu);
      carry = cur >> 32u;
    }
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::Div(const Logic4& rhs) const {
  const uint32_t w = std::max(width_, rhs.width_);
  const bool sg = signed_ && rhs.signed_;
  if (!IsKnown() || !rhs.IsKnown()) {
    return AllX(w, sg);
  }
  const Logic4 sa = (width_ == w && signed_ == sg) ? *this : Resize(w, sg);
  const Logic4 sb = (rhs.width_ == w && rhs.signed_ == sg) ? rhs : rhs.Resize(w, sg);
  if (IsAllZeroKnown(sb)) {
    return AllX(w, sg);
  }
  if (!sg) {
    return DivModUnsignedKnown(sa, sb).first;
  }
  const bool neg_a = sa.Bit(w - 1u) == Bit4::kOne;
  const bool neg_b = sb.Bit(w - 1u) == Bit4::kOne;
  const Logic4 ua = neg_a ? NegateKnown(sa).Resize(w, false) : sa.Resize(w, false);
  const Logic4 ub = neg_b ? NegateKnown(sb).Resize(w, false) : sb.Resize(w, false);
  Logic4 q = DivModUnsignedKnown(ua, ub).first.Resize(w, true);
  if (neg_a != neg_b) {
    q = NegateKnown(q);
  }
  return q;
}

Logic4 Logic4::Mod(const Logic4& rhs) const {
  const uint32_t w = std::max(width_, rhs.width_);
  const bool sg = signed_ && rhs.signed_;
  if (!IsKnown() || !rhs.IsKnown()) {
    return AllX(w, sg);
  }
  const Logic4 sa = (width_ == w && signed_ == sg) ? *this : Resize(w, sg);
  const Logic4 sb = (rhs.width_ == w && rhs.signed_ == sg) ? rhs : rhs.Resize(w, sg);
  if (IsAllZeroKnown(sb)) {
    return AllX(w, sg);
  }
  if (!sg) {
    return DivModUnsignedKnown(sa, sb).second;
  }
  const bool neg_a = sa.Bit(w - 1u) == Bit4::kOne;
  const bool neg_b = sb.Bit(w - 1u) == Bit4::kOne;
  const Logic4 ua = neg_a ? NegateKnown(sa).Resize(w, false) : sa.Resize(w, false);
  const Logic4 ub = neg_b ? NegateKnown(sb).Resize(w, false) : sb.Resize(w, false);
  Logic4 r = DivModUnsignedKnown(ua, ub).second.Resize(w, true);
  if (neg_a) {
    r = NegateKnown(r);
  }
  return r;
}

Logic4 Logic4::Pow(const Logic4& rhs) const {
  const uint32_t w = width_;
  const bool sg = signed_ && rhs.signed_;
  if (!IsKnown() || !rhs.IsKnown()) {
    return AllX(w, sg);
  }
  if (rhs.signed_ && rhs.Bit(rhs.width_ - 1u) == Bit4::kOne) {
    if (IsAllZeroKnown(*this)) {
      return AllX(w, sg);
    }
    if (IsOneKnown(*this)) {
      return FromU64(w, 1u, sg);
    }
    if (signed_ && IsAllOnesKnown(*this)) {
      return FromI64(w, (rhs.Bit(0u) == Bit4::kOne) ? -1 : 1, sg);
    }
    return Zero(w, sg);
  }
  if (IsAllZeroKnown(rhs)) {
    return FromU64(w, 1u, sg);
  }
  if (IsAllZeroKnown(*this)) {
    return Zero(w, sg);
  }
  if (IsOneKnown(*this)) {
    return FromU64(w, 1u, sg);
  }
  if (signed_ && IsAllOnesKnown(*this)) {
    return FromI64(w, (rhs.Bit(0u) == Bit4::kOne) ? -1 : 1, sg);
  }
  Logic4 result = FromU64(w, 1u, sg);
  Logic4 base = (signed_ == sg) ? *this : Resize(w, sg);
  uint32_t top_exp_bit = rhs.width_;
  while (top_exp_bit > 0u && rhs.Bit(top_exp_bit - 1u) != Bit4::kOne) {
    --top_exp_bit;
  }
  if (base.Bit(0u) == Bit4::kZero) {
    const auto exp_u64 = rhs.ToU64();
    if (!exp_u64.has_value() || *exp_u64 >= static_cast<uint64_t>(w)) {
      return Zero(w, sg);
    }
  }
  for (uint32_t bit = 0; bit < top_exp_bit; ++bit) {
    if (rhs.Bit(bit) == Bit4::kOne) {
      result = result.Mul(base);
    }
    if (bit + 1u < top_exp_bit) {
      base = base.Mul(base);
    }
  }
  return result;
}

Logic4 Logic4::ResolveTri(std::span<const Logic4> drivers, uint32_t width, NetKind net_kind) {
  const uint32_t w = width == 0 ? 1u : width;
  const size_t wc = WordCount(w);
  std::array<uint32_t, kInlineWords> s0_buf{};
  std::array<uint32_t, kInlineWords> s1_buf{};
  std::array<uint32_t, kInlineWords> sx_buf{};
  std::vector<uint32_t> s0_heap;
  std::vector<uint32_t> s1_heap;
  std::vector<uint32_t> sx_heap;
  uint32_t* seen_zero = s0_buf.data();
  uint32_t* seen_one = s1_buf.data();
  uint32_t* seen_x = sx_buf.data();
  if (wc > kInlineWords) {
    s0_heap.assign(wc, 0u);
    s1_heap.assign(wc, 0u);
    sx_heap.assign(wc, 0u);
    seen_zero = s0_heap.data();
    seen_one = s1_heap.data();
    seen_x = sx_heap.data();
  }

  for (const Logic4& drv : drivers) {
    if (drv.Width() == w) {
      const uint32_t* dv = drv.ValData();
      const uint32_t* dx = drv.XzData();
      for (size_t i = 0; i < wc; ++i) {
        const uint32_t v = dv[i];
        const uint32_t x = dx[i];
        seen_zero[i] |= (~v & ~x);
        seen_one[i] |= (v & ~x);
        seen_x[i] |= (~v & x);
      }
    } else {
      const Logic4 sized = drv.Resize(w, false);
      const uint32_t* dv = sized.ValData();
      const uint32_t* dx = sized.XzData();
      for (size_t i = 0; i < wc; ++i) {
        const uint32_t v = dv[i];
        const uint32_t x = dx[i];
        seen_zero[i] |= (~v & ~x);
        seen_one[i] |= (v & ~x);
        seen_x[i] |= (~v & x);
      }
    }
  }

  Logic4 out(w, false);
  uint32_t* out_val = out.ValDataMut();
  uint32_t* out_xz = out.XzDataMut();
  for (size_t i = 0; i < wc; ++i) {
    const uint32_t s0 = seen_zero[i];
    const uint32_t s1 = seen_one[i];
    const uint32_t sx = seen_x[i];
    const uint32_t driven = s0 | s1 | sx;
    const uint32_t undriven = ~driven;

    switch (net_kind) {
      case NetKind::kSupply0:
        out_val[i] = 0u;
        out_xz[i] = 0u;
        break;
      case NetKind::kSupply1:
        out_val[i] = 0xFFFF'FFFFu;
        out_xz[i] = 0u;
        break;
      case NetKind::kWand:
      case NetKind::kTriand: {
        const uint32_t res_zero = s0;
        const uint32_t res_x = sx & ~res_zero;
        const uint32_t res_one = s1 & ~res_zero & ~res_x;
        const uint32_t res_z = undriven;
        out_val[i] = res_one | res_z;
        out_xz[i] = res_x | res_z;
        break;
      }
      case NetKind::kWor:
      case NetKind::kTrior: {
        const uint32_t res_one = s1;
        const uint32_t res_x = sx & ~res_one;
        const uint32_t res_z = undriven;
        out_val[i] = res_one | res_z;
        out_xz[i] = res_x | res_z;
        break;
      }
      case NetKind::kTri0: {
        const uint32_t conflict = (s0 & s1) | sx;
        const uint32_t pure_one = s1 & ~conflict;
        out_val[i] = pure_one;
        out_xz[i] = conflict;
        break;
      }
      case NetKind::kTri1: {
        const uint32_t conflict = (s0 & s1) | sx;
        const uint32_t pure_one = s1 & ~conflict;
        out_val[i] = pure_one | undriven;
        out_xz[i] = conflict;
        break;
      }
      case NetKind::kWire:
      case NetKind::kVar:
      case NetKind::kTrireg: {
        const uint32_t conflict = (s0 & s1) | sx;
        const uint32_t pure_one = s1 & ~conflict;
        out_val[i] = pure_one | undriven;
        out_xz[i] = conflict | undriven;
        break;
      }
    }
  }
  out.MaskTop();
  return out;
}

Logic4 Logic4::TMerge(const Logic4& lhs, const Logic4& rhs) {
  const uint32_t w = std::max(lhs.width_, rhs.width_);
  const bool s = lhs.signed_ && rhs.signed_;
  Logic4 out(w, s);
  const uint32_t wc = out.word_count_;
  uint32_t* dst_v = out.ValDataMut();
  uint32_t* dst_x = out.XzDataMut();

  auto run_loop = [&](const uint32_t* av, const uint32_t* ax, const uint32_t* bv,
                      const uint32_t* bx) {
    for (uint32_t i = 0; i < wc; ++i) {
      const uint32_t unk = ax[i] | bx[i] | (av[i] ^ bv[i]);
      dst_v[i] = av[i] & bv[i] & ~unk;
      dst_x[i] = unk;
    }
  };

  if (lhs.width_ == rhs.width_) {
    run_loop(lhs.ValData(), lhs.XzData(), rhs.ValData(), rhs.XzData());
  } else {
    std::optional<Logic4> a_owned;
    std::optional<Logic4> b_owned;
    const Logic4* a = &lhs;
    const Logic4* b = &rhs;
    if (lhs.width_ != w) {
      a_owned = lhs.Resize(w, s);
      a = &*a_owned;
    }
    if (rhs.width_ != w) {
      b_owned = rhs.Resize(w, s);
      b = &*b_owned;
    }
    run_loop(a->ValData(), a->XzData(), b->ValData(), b->XzData());
  }
  out.MaskTop();
  return out;
}

std::optional<Logic4> Logic4::ParseSvLiteral(std::string_view raw) {
  std::string s;
  s.reserve(raw.size());
  for (char ch : raw) {
    if (ch != '_' && !std::isspace(static_cast<unsigned char>(ch))) {
      s.push_back(ch);
    }
  }
  if (s.empty()) {
    return std::nullopt;
  }

  if (s[0] == '\'' && s.size() == 2) {
    const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(s[1])));
    if (c == '0') {
      return Zero(1, false);
    }
    if (c == '1') {
      return FromU64(1, 1, false);
    }
    if (c == 'x') {
      return AllX(1, false);
    }
    if (c == 'z' || c == '?') {
      return AllZ(1, false);
    }
    return std::nullopt;
  }

  constexpr uint32_t kMaxLiteralWidth = 1u << 20u;

  if (const size_t tick = s.find('\''); tick != std::string::npos) {
    const bool has_explicit_width = (tick > 0);
    uint32_t width = 32;
    if (has_explicit_width) {
      uint32_t parsed_w = 0;
      const auto res = std::from_chars(s.data(), s.data() + tick, parsed_w);
      if (res.ec != std::errc{} || res.ptr != s.data() + tick || parsed_w == 0 ||
          parsed_w > kMaxLiteralWidth) {
        return std::nullopt;
      }
      width = parsed_w;
    }
    size_t pos = tick + 1;
    if (pos >= s.size()) {
      return std::nullopt;
    }
    bool is_signed = false;
    if (s[pos] == 's' || s[pos] == 'S') {
      is_signed = true;
      ++pos;
    }
    if (pos >= s.size()) {
      return std::nullopt;
    }
    const char base = static_cast<char>(std::tolower(static_cast<unsigned char>(s[pos])));
    ++pos;
    const std::string_view digits = std::string_view(s).substr(pos);
    if (digits.empty()) {
      return std::nullopt;
    }

    if (base == 'b') {
      // Validate all digits upfront (including any bits beyond explicit `width`).
      size_t first_nz = 0;
      while (first_nz + 1u < digits.size() && digits[first_nz] == '0') {
        ++first_nz;
      }
      for (const char ch : digits) {
        if (!Bit4FromChar(ch).has_value()) {
          return std::nullopt;
        }
      }
      if (!has_explicit_width) {
        const size_t sig_bits = digits.size() - first_nz;
        if (sig_bits > kMaxLiteralWidth) {
          return std::nullopt;
        }
        width = std::max<uint32_t>(32u, static_cast<uint32_t>(sig_bits));
      }
      Logic4 out(width, is_signed);
      uint32_t bit_idx = 0;
      for (auto it = digits.rbegin(); it != digits.rend() && bit_idx < width; ++it, ++bit_idx) {
        out.SetBit(bit_idx, *Bit4FromChar(*it));
      }
      if (bit_idx < width) {
        const auto msb = Bit4FromChar(digits.front()).value_or(Bit4::kZero);
        if (msb == Bit4::kX || msb == Bit4::kZ) {
          for (uint32_t i = bit_idx; i < width; ++i) {
            out.SetBit(i, msb);
          }
        }
      }
      out.MaskTop();
      return out;
    }

    if (base == 'o') {
      for (const char raw_ch : digits) {
        const char ch = static_cast<char>(std::tolower(static_cast<unsigned char>(raw_ch)));
        if (!((ch >= '0' && ch <= '7') || ch == 'x' || ch == 'z' || ch == '?')) {
          return std::nullopt;
        }
      }
      if (!has_explicit_width) {
        size_t first_nz = 0;
        while (first_nz + 1u < digits.size() && digits[first_nz] == '0') {
          ++first_nz;
        }
        const size_t sig_digits = digits.size() - first_nz;
        if (sig_digits > static_cast<size_t>(kMaxLiteralWidth) / 3u) {
          return std::nullopt;
        }
        const char lead =
            static_cast<char>(std::tolower(static_cast<unsigned char>(digits[first_nz])));
        uint32_t top_bits = 3u;
        if (lead >= '0' && lead <= '7') {
          const auto v = static_cast<uint32_t>(lead - '0');
          top_bits = (v == 0u) ? 1u : static_cast<uint32_t>(std::bit_width(v));
        }
        const uint32_t needed = static_cast<uint32_t>((sig_digits - 1u) * 3u) + top_bits;
        width = std::max<uint32_t>(32u, needed);
      }
      Logic4 out(width, is_signed);
      uint32_t bit_idx = 0;
      for (auto it = digits.rbegin(); it != digits.rend() && bit_idx < width; ++it) {
        const char ch = static_cast<char>(std::tolower(static_cast<unsigned char>(*it)));
        if (ch == 'x' || ch == 'z' || ch == '?') {
          const Bit4 fill = (ch == 'x') ? Bit4::kX : Bit4::kZ;
          for (uint32_t k = 0; k < 3 && bit_idx < width; ++k, ++bit_idx) {
            out.SetBit(bit_idx, fill);
          }
        } else {
          const auto oct = static_cast<uint32_t>(ch - '0');
          for (uint32_t k = 0; k < 3 && bit_idx < width; ++k, ++bit_idx) {
            out.SetBit(bit_idx, ((oct >> k) & 1u) != 0u ? Bit4::kOne : Bit4::kZero);
          }
        }
      }
      if (bit_idx < width) {
        const char top =
            static_cast<char>(std::tolower(static_cast<unsigned char>(digits.front())));
        if (top == 'x' || top == 'z' || top == '?') {
          const Bit4 fill = (top == 'x') ? Bit4::kX : Bit4::kZ;
          for (uint32_t i = bit_idx; i < width; ++i) {
            out.SetBit(i, fill);
          }
        }
      }
      out.MaskTop();
      return out;
    }

    if (base == 'h') {
      for (const char raw_ch : digits) {
        const char ch = static_cast<char>(std::tolower(static_cast<unsigned char>(raw_ch)));
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || ch == 'x' || ch == 'z' ||
              ch == '?')) {
          return std::nullopt;
        }
      }
      if (!has_explicit_width) {
        size_t first_nz = 0;
        while (first_nz + 1u < digits.size() && digits[first_nz] == '0') {
          ++first_nz;
        }
        const size_t sig_digits = digits.size() - first_nz;
        if (sig_digits > static_cast<size_t>(kMaxLiteralWidth) / 4u) {
          return std::nullopt;
        }
        const char lead =
            static_cast<char>(std::tolower(static_cast<unsigned char>(digits[first_nz])));
        uint32_t top_bits = 4u;
        if (lead >= '0' && lead <= '9') {
          const auto v = static_cast<uint32_t>(lead - '0');
          top_bits = (v == 0u) ? 1u : static_cast<uint32_t>(std::bit_width(v));
        } else if (lead >= 'a' && lead <= 'f') {
          top_bits = 4u;
        }
        const uint32_t needed = static_cast<uint32_t>((sig_digits - 1u) * 4u) + top_bits;
        width = std::max<uint32_t>(32u, needed);
      }
      Logic4 out(width, is_signed);
      uint32_t bit_idx = 0;
      for (auto it = digits.rbegin(); it != digits.rend() && bit_idx < width; ++it) {
        const char ch = static_cast<char>(std::tolower(static_cast<unsigned char>(*it)));
        if (ch == 'x' || ch == 'z' || ch == '?') {
          const Bit4 fill = (ch == 'x') ? Bit4::kX : Bit4::kZ;
          for (uint32_t k = 0; k < 4 && bit_idx < width; ++k, ++bit_idx) {
            out.SetBit(bit_idx, fill);
          }
        } else {
          const uint32_t nib = (ch >= '0' && ch <= '9') ? static_cast<uint32_t>(ch - '0')
                                                        : (10u + static_cast<uint32_t>(ch - 'a'));
          for (uint32_t k = 0; k < 4 && bit_idx < width; ++k, ++bit_idx) {
            out.SetBit(bit_idx, ((nib >> k) & 1u) != 0u ? Bit4::kOne : Bit4::kZero);
          }
        }
      }
      if (bit_idx < width) {
        const char top =
            static_cast<char>(std::tolower(static_cast<unsigned char>(digits.front())));
        if (top == 'x' || top == 'z' || top == '?') {
          const Bit4 fill = (top == 'x') ? Bit4::kX : Bit4::kZ;
          for (uint32_t i = bit_idx; i < width; ++i) {
            out.SetBit(i, fill);
          }
        }
      }
      out.MaskTop();
      return out;
    }

    if (base == 'd') {
      if (digits.size() == 1) {
        const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(digits[0])));
        if (c == 'x') {
          return AllX(width, is_signed);
        }
        if (c == 'z' || c == '?') {
          return AllZ(width, is_signed);
        }
      }
      for (const char ch : digits) {
        if (ch < '0' || ch > '9') {
          return std::nullopt;
        }
      }
      uint64_t val = 0;
      const auto res = std::from_chars(digits.data(), digits.data() + digits.size(), val, 10);
      if (res.ec == std::errc{} && res.ptr == digits.data() + digits.size()) {
        if (!has_explicit_width && val > std::numeric_limits<uint32_t>::max()) {
          width = std::max<uint32_t>(32u, static_cast<uint32_t>(std::bit_width(val)));
        }
        return FromU64(width, val, is_signed);
      }
      if (!has_explicit_width) {
        size_t first_nz = 0;
        while (first_nz + 1u < digits.size() && digits[first_nz] == '0') {
          ++first_nz;
        }
        const size_t sig_dec = digits.size() - first_nz;
        // Upper bound: ceil(sig_dec * log2(10)) <= sig_dec * 4 bits.
        const size_t est_bits = sig_dec * 4u;
        if (est_bits > kMaxLiteralWidth) {
          return std::nullopt;
        }
        width = std::max<uint32_t>(32u, static_cast<uint32_t>(est_bits));
      }
      Logic4 acc = Zero(width, is_signed);
      const Logic4 ten = FromU64(width, 10u, is_signed);
      for (char ch : digits) {
        acc = acc.Mul(ten).Add(FromU64(width, static_cast<uint64_t>(ch - '0'), is_signed));
      }
      if (!has_explicit_width) {
        uint32_t msb = 0;
        for (uint32_t i = acc.Width(); i > 0u; --i) {
          if (acc.Bit(i - 1u) != Bit4::kZero) {
            msb = i;
            break;
          }
        }
        const uint32_t exact_w = std::max<uint32_t>(32u, msb);
        if (exact_w < acc.Width()) {
          acc = acc.Resize(exact_w, is_signed);
        }
      }
      return acc;
    }
    return std::nullopt;
  }

  if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
    uint64_t val = 0;
    const auto res = std::from_chars(s.data() + 2, s.data() + s.size(), val, 16);
    if (res.ec != std::errc{} || res.ptr != s.data() + s.size()) {
      return std::nullopt;
    }
    return FromU64(64, val, false);
  }
  int64_t sval = 0;
  const auto res = std::from_chars(s.data(), s.data() + s.size(), sval, 10);
  if (res.ec == std::errc{} && res.ptr == s.data() + s.size()) {
    if (sval < std::numeric_limits<int32_t>::min() || sval > std::numeric_limits<int32_t>::max()) {
      return FromI64(64, sval, true);
    }
    return FromI64(32, sval, true);
  }
  // Support unsigned 64-bit plain decimal literals (> INT64_MAX).
  uint64_t uval = 0;
  const auto ures = std::from_chars(s.data(), s.data() + s.size(), uval, 10);
  if (ures.ec == std::errc{} && ures.ptr == s.data() + s.size()) {
    return FromU64(64, uval, false);
  }
  return std::nullopt;
}

std::string Logic4::FormatCompactSv() const {
  if (width_ == 1) {
    std::string out = "1'b";
    out.push_back(Bit4ToChar(Bit(0)));
    return out;
  }
  if (IsKnown()) {
    const uint32_t nibbles = (width_ + 3u) / 4u;
    std::string out = std::to_string(width_);
    out.append("'h");
    out.reserve(out.size() + nibbles);
    for (uint32_t n = nibbles; n > 0; --n) {
      const uint32_t base = (n - 1u) * 4u;
      uint32_t v = 0;
      for (uint32_t k = 0; k < 4 && base + k < width_; ++k) {
        if (Bit(base + k) == Bit4::kOne) {
          v |= (1u << k);
        }
      }
      out.push_back(static_cast<char>(v < 10 ? ('0' + v) : ('a' + (v - 10))));
    }
    return out;
  }
  std::string out = std::to_string(width_);
  out.append("'b");
  out.reserve(out.size() + width_);
  for (uint32_t i = width_; i > 0; --i) {
    out.push_back(Bit4ToChar(Bit(i - 1)));
  }
  return out;
}

std::string Logic4::ToVcdBits() const {
  std::string full;
  full.reserve(width_);
  for (uint32_t i = width_; i > 0; --i) {
    full.push_back(Bit4ToChar(Bit(i - 1)));
  }
  size_t pos = 0;
  while (pos + 1 < full.size()) {
    const char c0 = full[pos];
    const char c1 = full[pos + 1];
    if (c0 == '0' && (c1 == '0' || c1 == '1')) {
      ++pos;
    } else if ((c0 == 'x' && c1 == 'x') || (c0 == 'z' && c1 == 'z')) {
      ++pos;
    } else {
      break;
    }
  }
  return full.substr(pos);
}

bool Logic4::operator==(const Logic4& rhs) const noexcept {
  if (width_ != rhs.width_) {
    return false;
  }
  const size_t bytes = static_cast<size_t>(word_count_) * sizeof(uint32_t);
  return std::memcmp(ValData(), rhs.ValData(), bytes) == 0 &&
         std::memcmp(XzData(), rhs.XzData(), bytes) == 0;
}

}  // namespace sv
