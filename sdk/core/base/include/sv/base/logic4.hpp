/// @file
/// @brief Planar IEEE 1800-2023 4-State Logic Vectors (`Logic4`)
///
///
/// IEEE 1800-2023 §6.3.1 defines 4-state logic values `{0, 1, X, Z}` stored in
/// two contiguous `uint32_t` planes:
///
///     Bit4  | val | xz | IEEE meaning
///     ------+-----+----+------------------------
///     Zero  |  0  |  0 | Known logic 0
///     One   |  1  |  0 | Known logic 1
///     X     |  0  |  1 | Unknown / contention
///     Z     |  1  |  1 | High-impedance undriven

#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sv {

/// Single IEEE 1800-2023 4-state logic value.
enum class Bit4 : uint8_t {
  kZero = 0,  ///< (val=0, xz=0)
  kOne = 1,   ///< (val=1, xz=0)
  kX = 2,     ///< (val=0, xz=1)
  kZ = 3,     ///< (val=1, xz=1)
};

/// Net resolution kind for multi-driver IEEE 1800-2023 §6.6 nets.
enum class NetKind : uint8_t {
  kVar,      ///< Procedural variable (`logic`/`reg`/`bit`) — last writer wins.
  kWire,     ///< Standard resolved net (`wire`/`tri`) — undriven resolves to `Z`.
  kTri0,     ///< Resistive pulldown net (`tri0`) — undriven resolves to `0`.
  kTri1,     ///< Resistive pullup net (`tri1`) — undriven resolves to `1`.
  kWand,     ///< Wired-AND net (`wand`) — any `0` dominates `1` and `X`.
  kWor,      ///< Wired-OR net (`wor`) — any `1` dominates `0` and `X`.
  kTriand,   ///< Wired-AND tri-state net (`triand`).
  kTrior,    ///< Wired-OR tri-state net (`trior`).
  kSupply0,  ///< Constant supply-0 rail (`supply0`).
  kSupply1,  ///< Constant supply-1 rail (`supply1`).
  kTrireg,   ///< Capacitive charge-storage net (`trireg`).
};

/// Sensitivity edge polarity for IEEE 1800-2023 §9.4.2 event controls.
enum class EdgeKind : uint8_t {
  kLevel = 0,
  kPosedge,
  kNegedge,
  kEdge,
};

/// Evaluates IEEE 1800-2023 §9.4.2 Table 9-2 edge transition semantics on LSB bits.
///
/// - `kPosedge`: `0 -> {1, X, Z}` or `{X, Z} -> 1`.
/// - `kNegedge`: `1 -> {0, X, Z}` or `{X, Z} -> 0`.
/// - `kEdge`: `kPosedge || kNegedge` (`X -> Z` and `Z -> X` do NOT fire).
/// - `kLevel`: any value change (`old_lsb != new_lsb`).
[[nodiscard]] constexpr bool MatchesEdge(EdgeKind edge, Bit4 old_lsb, Bit4 new_lsb) noexcept {
  const bool is_posedge = (old_lsb == Bit4::kZero && new_lsb != Bit4::kZero) ||
                          ((old_lsb == Bit4::kX || old_lsb == Bit4::kZ) && new_lsb == Bit4::kOne);
  const bool is_negedge = (old_lsb == Bit4::kOne && new_lsb != Bit4::kOne) ||
                          ((old_lsb == Bit4::kX || old_lsb == Bit4::kZ) && new_lsb == Bit4::kZero);
  switch (edge) {
    case EdgeKind::kLevel:
      return old_lsb != new_lsb;
    case EdgeKind::kPosedge:
      return is_posedge;
    case EdgeKind::kNegedge:
      return is_negedge;
    case EdgeKind::kEdge:
      return is_posedge || is_negedge;
  }
  return false;
}

/// True iff `MatchesEdge(edge, old_lsb, new_lsb)` holds and either endpoint is `X` or `Z`.
[[nodiscard]] constexpr bool IsAmbiguousEdge(EdgeKind edge, Bit4 old_lsb, Bit4 new_lsb) noexcept {
  const bool has_xz =
      (old_lsb == Bit4::kX || old_lsb == Bit4::kZ || new_lsb == Bit4::kX || new_lsb == Bit4::kZ);
  return has_xz && MatchesEdge(edge, old_lsb, new_lsb);
}

/// Number of 32-bit planar words required to represent `width` bits (minimum 1).
[[nodiscard]] constexpr size_t WordCount(uint32_t width) noexcept {
  const uint64_t w = width == 0 ? 1ULL : static_cast<uint64_t>(width);
  return static_cast<size_t>((w + 31ULL) / 32ULL);
}

/// Bitmask clearing unused high bits in the top 32-bit word for `width`.
[[nodiscard]] constexpr uint32_t TopWordMask(uint32_t width) noexcept {
  if (width == 0) {
    return 1u;
  }
  const uint32_t rem = width % 32u;
  return rem == 0 ? 0xFFFF'FFFFu : ((1u << rem) - 1u);
}

/// Converts a single `Bit4` to lowercase SV/VCD character (`'0'`, `'1'`, `'x'`, `'z'`).
[[nodiscard]] constexpr char Bit4ToChar(Bit4 b) noexcept {
  switch (b) {
    case Bit4::kZero:
      return '0';
    case Bit4::kOne:
      return '1';
    case Bit4::kX:
      return 'x';
    case Bit4::kZ:
      return 'z';
  }
  return 'x';
}

/// Parses a VCD/FST/SV logic character into `Bit4`.
[[nodiscard]] constexpr std::optional<Bit4> Bit4FromChar(char ch) noexcept {
  switch (ch) {
    case '0':
    case 'l':
    case 'L':
      return Bit4::kZero;
    case '1':
    case 'h':
    case 'H':
      return Bit4::kOne;
    case 'x':
    case 'X':
    case 'u':
    case 'U':
    case 'w':
    case 'W':
      return Bit4::kX;
    case 'z':
    case 'Z':
    case '?':
      return Bit4::kZ;
    default:
      return std::nullopt;
  }
}

/// Owned arbitrary-width planar 4-state logic vector with 128-bit inline SBO.
class Logic4 {
 public:
  static constexpr size_t kInlineWords = 4u;  ///< 128 bits inline with zero heap allocation.
  static constexpr uint32_t kInlineBits =
      static_cast<uint32_t>(kInlineWords * 32u);  ///< Inline bit capacity (`128`).

  Logic4() noexcept = default;
  /// Constructs a zero-initialized `Logic4` instance of `width` bits.
  explicit Logic4(uint32_t width, bool is_signed = false)
      : width_(width == 0u ? 1u : width),
        word_count_(static_cast<uint32_t>(WordCount(width_))),
        signed_(is_signed) {
    if (word_count_ > kInlineWords) [[unlikely]] {
      AllocZeroHeap();
    }
  }
  /// Default copy constructor for `Logic4`.
  Logic4(const Logic4& other) = default;
  /// Default copy assignment operator.
  Logic4& operator=(const Logic4& other) = default;
  /// Move-constructs a `Logic4` instance, leaving `other` as 1-bit unsigned zero.
  Logic4(Logic4&& other) noexcept
      : width_(other.width_),
        word_count_(other.word_count_),
        signed_(other.signed_),
        inline_val_(other.inline_val_),
        inline_xz_(other.inline_xz_) {
    if (word_count_ > kInlineWords) [[unlikely]] {
      heap_words_.swap(other.heap_words_);
    }
    other.width_ = 1u;
    other.word_count_ = 1u;
    other.signed_ = false;
    other.inline_val_[0] = 0u;
    other.inline_xz_[0] = 0u;
  }
  /// Move-assigns a `Logic4` instance, leaving `other` as 1-bit unsigned zero.
  Logic4& operator=(Logic4&& other) noexcept {
    if (this == &other) [[unlikely]] {
      return *this;
    }
    const uint32_t wc = other.word_count_;
    width_ = other.width_;
    word_count_ = wc;
    signed_ = other.signed_;
    if (wc <= kInlineWords) [[likely]] {
      inline_val_ = other.inline_val_;
      inline_xz_ = other.inline_xz_;
      if (!heap_words_.empty()) [[unlikely]] {
        heap_words_.clear();
      }
    } else [[unlikely]] {
      heap_words_ = std::exchange(other.heap_words_, {});
    }
    other.width_ = 1u;
    other.word_count_ = 1u;
    other.signed_ = false;
    other.inline_val_[0] = 0u;
    other.inline_xz_[0] = 0u;
    return *this;
  }
  ~Logic4() = default;

  /// Constructs an all-zero `Logic4` vector of `width` bits.
  [[nodiscard]] static Logic4 Zero(uint32_t width, bool is_signed = false) {
    return Logic4(width, is_signed);
  }
  /// All x.
  [[nodiscard]] static Logic4 AllX(uint32_t width, bool is_signed = false);
  /// All z.
  [[nodiscard]] static Logic4 AllZ(uint32_t width, bool is_signed = false);
  /// Constructs a known 4-state vector from an unsigned 64-bit integer.
  [[nodiscard]] static Logic4 FromU64(uint32_t width, uint64_t value, bool is_signed = false) {
    const uint32_t w = width == 0u ? 1u : width;
    if (w <= kInlineBits) [[likely]] {
      Logic4 out;
      out.width_ = w;
      out.word_count_ = static_cast<uint32_t>(WordCount(w));
      out.signed_ = is_signed;
      out.inline_val_[0] = static_cast<uint32_t>(value);
      if (w <= 32u) {
        out.inline_val_[0] &= TopWordMask(w);
      } else {
        out.inline_val_[1] = static_cast<uint32_t>(value >> 32u);
        if (w < 64u) {
          out.inline_val_[1] &= TopWordMask(w);
        }
      }
      return out;
    }
    return FromU64Heap(w, value, is_signed);
  }
  /// From i64.
  [[nodiscard]] static Logic4 FromI64(uint32_t width, int64_t value, bool is_signed = true);
  /// Constructs a `<= 32`-bit 4-state vector from a single 32-bit value/xz word pair.
  template <std::same_as<bool> SignedT>
  [[nodiscard]] static Logic4 FromWordPair(uint32_t width, SignedT is_signed, uint32_t val_word,
                                           uint32_t xz_word) noexcept {
    Logic4 out;
    const uint32_t w = width == 0u ? 1u : (width > 32u ? 32u : width);
    const uint32_t mask = TopWordMask(w);
    out.width_ = w;
    out.word_count_ = 1u;
    out.signed_ = is_signed;
    out.inline_val_[0] = val_word & mask;
    out.inline_xz_[0] = xz_word & mask;
    return out;
  }
  /// Constructs a 4-state vector from 64-bit value and X/Z planes (zero-extended if `width > 64`).
  [[nodiscard]] static Logic4 FromWordPair64(uint32_t width, uint64_t val, uint64_t xz,
                                             bool is_signed = false) {
    const uint32_t w = width == 0u ? 1u : width;
    if (w <= kInlineBits) [[likely]] {
      Logic4 out;
      out.width_ = w;
      out.word_count_ = static_cast<uint32_t>(WordCount(w));
      out.signed_ = is_signed;
      out.inline_val_[0] = static_cast<uint32_t>(val);
      out.inline_xz_[0] = static_cast<uint32_t>(xz);
      if (w <= 32u) {
        const uint32_t mask = TopWordMask(w);
        out.inline_val_[0] &= mask;
        out.inline_xz_[0] &= mask;
      } else {
        out.inline_val_[1] = static_cast<uint32_t>(val >> 32u);
        out.inline_xz_[1] = static_cast<uint32_t>(xz >> 32u);
        if (w < 64u) {
          const uint32_t mask = TopWordMask(w);
          out.inline_val_[1] &= mask;
          out.inline_xz_[1] &= mask;
        }
      }
      return out;
    }
    return FromWordPairHeap(w, val, xz, is_signed);
  }
  /// Constructs a 4-state vector from 64-bit value and X/Z planes (zero-extended if `width > 64`).
  template <typename ValT, typename XzT, std::same_as<bool> SignedT = bool>
    requires(std::integral<ValT> && !std::same_as<ValT, bool> && std::integral<XzT> &&
             !std::same_as<XzT, bool>)
  [[nodiscard]] static Logic4 FromWordPair(uint32_t width, ValT val, XzT xz,
                                           SignedT is_signed = false) {
    return FromWordPair64(width, static_cast<uint64_t>(val), static_cast<uint64_t>(xz), is_signed);
  }
  /// From planes span.
  [[nodiscard]] static Logic4 FromPlanesSpan(uint32_t width, bool is_signed,
                                             std::span<const uint32_t> val_words,
                                             std::span<const uint32_t> xz_words);
  /// From planes.
  [[nodiscard]] static Logic4 FromPlanes(uint32_t width, bool is_signed,
                                         std::vector<uint32_t> val_words,
                                         std::vector<uint32_t> xz_words);

  /// Parses SystemVerilog literals (`"4'b101x"`, `"8'ha5"`, `"'x"`, `"42"`, `"0xff"`).
  [[nodiscard]] static std::optional<Logic4> ParseSvLiteral(std::string_view raw);

  /// Width.
  [[nodiscard]] uint32_t Width() const noexcept { return width_; }
  /// Returns `true` when is signed.
  [[nodiscard]] bool IsSigned() const noexcept { return signed_; }
  /// Returns `true` when stored inline (`<= 128` bits, no heap allocation).
  [[nodiscard]] bool IsInline() const noexcept { return heap_words_.empty(); }
  /// Returns word `index` of the value plane (or `0` if out of range).
  [[nodiscard]] uint32_t ValWord(uint32_t index) const noexcept {
    return index < word_count_ ? ValData()[index] : 0u;
  }
  /// Returns word `index` of the X/Z plane (or `0` if out of range).
  [[nodiscard]] uint32_t XzWord(uint32_t index) const noexcept {
    return index < word_count_ ? XzData()[index] : 0u;
  }
  /// Val words.
  [[nodiscard]] std::span<const uint32_t> ValWords() const noexcept {
    return {ValData(), word_count_};
  }
  /// Xz words.
  [[nodiscard]] std::span<const uint32_t> XzWords() const noexcept {
    return {XzData(), word_count_};
  }

  /// Bit.
  [[nodiscard]] Bit4 Bit(uint32_t index) const noexcept;
  /// Set bit.
  void SetBit(uint32_t index, Bit4 bit) noexcept;

  /// True when every bit is known (`0` or `1`, i.e. all `xz_words == 0`).
  [[nodiscard]] bool IsKnown() const noexcept {
    if (word_count_ == 1u) [[likely]] {
      return inline_xz_[0] == 0u;
    }
    if (word_count_ <= kInlineWords) [[likely]] {
      uint32_t acc = inline_xz_[0] | inline_xz_[1];
      if (word_count_ > 2u) {
        acc |= inline_xz_[2];
        if (word_count_ > 3u) {
          acc |= inline_xz_[3];
        }
      }
      return acc == 0u;
    }
    return IsKnownHeap();
  }
  /// True when any bit is `X` (`(~val & xz) != 0`).
  [[nodiscard]] bool HasX() const noexcept;
  /// True when any bit is `Z` (`(val & xz) != 0`).
  [[nodiscard]] bool HasZ() const noexcept;
  /// True when any bit is `X` or `Z`.
  [[nodiscard]] bool HasUnknown() const noexcept { return !IsKnown(); }
  /// Number of unknown (`X` or `Z`) bits where the `xz` plane bit is `1`.
  [[nodiscard]] uint32_t UnknownBitCount() const noexcept;
  /// True iff every known (`xz == 0`) bit equals the corresponding bit of `val`
  /// (sign-extended if `IsSigned()`, zero-extended otherwise, matching `Width()`).
  [[nodiscard]] bool MatchesKnownBits(int64_t val) const noexcept;

  /// Returns `u64` value if fully known and all bits `>= 64` are `0`, otherwise `std::nullopt`.
  [[nodiscard]] std::optional<uint64_t> ToU64() const noexcept {
    if (word_count_ == 1u) [[likely]] {
      if (inline_xz_[0] != 0u) {
        return std::nullopt;
      }
      return static_cast<uint64_t>(inline_val_[0]);
    }
    if (word_count_ <= kInlineWords) [[likely]] {
      uint32_t xz_acc = inline_xz_[0] | inline_xz_[1];
      uint32_t hi_val = 0u;
      if (word_count_ > 2u) {
        xz_acc |= inline_xz_[2];
        hi_val |= inline_val_[2];
        if (word_count_ > 3u) {
          xz_acc |= inline_xz_[3];
          hi_val |= inline_val_[3];
        }
      }
      if ((xz_acc | hi_val) != 0u) {
        return std::nullopt;
      }
      return static_cast<uint64_t>(inline_val_[0]) | (static_cast<uint64_t>(inline_val_[1]) << 32u);
    }
    return ToU64Heap();
  }
  /// IEEE 1800-2023 §6.11 2-state coercion (`X`/`Z` -> `0`).
  [[nodiscard]] Logic4 ToTwoState() const;
  /// Resizes to `new_width` bits (sign-extending if both source and target are signed).
  [[nodiscard]] Logic4 Resize(uint32_t new_width, bool target_signed) const;
  /// Resizes for IEEE 1800-2023 assignment: extends/truncates using source signedness,
  /// then sets `target_signed` in a single pass.
  [[nodiscard]] Logic4 ResizeForAssign(uint32_t target_width, bool target_signed) const& {
    const uint32_t w = target_width == 0u ? 1u : target_width;
    if (w == width_) [[likely]] {
      Logic4 out(*this);
      out.signed_ = target_signed;
      return out;
    }
    return ResizeForAssignSlow(w, target_signed);
  }
  /// Rvalue overload of `ResizeForAssign`: avoids copying when `target_width == Width()`.
  [[nodiscard]] Logic4 ResizeForAssign(uint32_t target_width, bool target_signed) && {
    const uint32_t w = target_width == 0u ? 1u : target_width;
    if (w == width_) [[likely]] {
      signed_ = target_signed;
      return std::move(*this);
    }
    return ResizeForAssignSlow(w, target_signed);
  }
  /// IEEE 1800-2023 truthiness: true iff any bit is a known `1`.
  [[nodiscard]] bool IsTrue() const noexcept {
    if (word_count_ == 1u) [[likely]] {
      return (inline_val_[0] & ~inline_xz_[0]) != 0u;
    }
    if (word_count_ <= kInlineWords) [[likely]] {
      uint32_t acc = (inline_val_[0] & ~inline_xz_[0]) | (inline_val_[1] & ~inline_xz_[1]);
      if (word_count_ > 2u) {
        acc |= (inline_val_[2] & ~inline_xz_[2]);
        if (word_count_ > 3u) {
          acc |= (inline_val_[3] & ~inline_xz_[3]);
        }
      }
      return acc != 0u;
    }
    return IsTrueHeap();
  }

  // IEEE 1800-2023 §11 bitwise & arithmetic operators.
  /// Bit not.
  [[nodiscard]] Logic4 BitNot() const;
  /// Bit and.
  [[nodiscard]] Logic4 BitAnd(const Logic4& rhs) const;
  /// Bit or.
  [[nodiscard]] Logic4 BitOr(const Logic4& rhs) const;
  /// Bit xor.
  [[nodiscard]] Logic4 BitXor(const Logic4& rhs) const;
  /// Add.
  [[nodiscard]] Logic4 Add(const Logic4& rhs) const;
  /// Sub.
  [[nodiscard]] Logic4 Sub(const Logic4& rhs) const;
  /// Mul.
  [[nodiscard]] Logic4 Mul(const Logic4& rhs) const;
  /// Div.
  [[nodiscard]] Logic4 Div(const Logic4& rhs) const;
  /// Mod.
  [[nodiscard]] Logic4 Mod(const Logic4& rhs) const;
  /// Pow.
  [[nodiscard]] Logic4 Pow(const Logic4& rhs) const;
  /// Shl.
  [[nodiscard]] Logic4 Shl(uint32_t shift) const;
  /// Shr.
  [[nodiscard]] Logic4 Shr(uint32_t shift) const;
  /// Ashr.
  [[nodiscard]] Logic4 AShr(uint32_t shift) const;

  /// IEEE 1800-2023 §6.6 word-parallel multi-driver net resolution.
  [[nodiscard]] static Logic4 ResolveTri(std::span<const Logic4> drivers, uint32_t width,
                                         NetKind net_kind);
  /// Word-parallel bitwise 4-state T-merge: `0/0 -> 0`, `1/1 -> 1`, all other pairs
  /// (including `Z/Z`, `0/1`, `X/*`) -> `X`. Resizes to `max(lhs.Width(), rhs.Width())`
  /// with `is_signed = lhs.IsSigned() && rhs.IsSigned()`.
  [[nodiscard]] static Logic4 TMerge(const Logic4& lhs, const Logic4& rhs);

  /// Formats compact SV notation (e.g. `"8'ha5"`, `"4'b101x"`, `"1'bz"`).
  [[nodiscard]] std::string FormatCompactSv() const;
  /// Formats minimal MSB-first VCD bit string per IEEE 1364-2005 §18.2.1.
  [[nodiscard]] std::string ToVcdBits() const;

  /// Equality comparison operator.
  bool operator==(const Logic4& rhs) const noexcept;

 private:
  void AllocZeroHeap();
  [[nodiscard]] static Logic4 FromU64Heap(uint32_t width, uint64_t value, bool is_signed);
  [[nodiscard]] static Logic4 FromWordPairHeap(uint32_t width, uint64_t val, uint64_t xz,
                                               bool is_signed);
  [[nodiscard]] bool IsKnownHeap() const noexcept;
  [[nodiscard]] bool IsTrueHeap() const noexcept;
  [[nodiscard]] std::optional<uint64_t> ToU64Heap() const noexcept;
  [[nodiscard]] Logic4 ResizeForAssignSlow(uint32_t w, bool target_signed) const;
  void MaskTop() noexcept;
  [[nodiscard]] const uint32_t* ValData() const noexcept {
    return heap_words_.empty() ? inline_val_.data() : heap_words_.data();
  }
  [[nodiscard]] const uint32_t* XzData() const noexcept {
    return heap_words_.empty() ? inline_xz_.data() : (heap_words_.data() + word_count_);
  }
  [[nodiscard]] uint32_t* ValDataMut() noexcept {
    return heap_words_.empty() ? inline_val_.data() : heap_words_.data();
  }
  [[nodiscard]] uint32_t* XzDataMut() noexcept {
    return heap_words_.empty() ? inline_xz_.data() : (heap_words_.data() + word_count_);
  }

  uint32_t width_ = 1u;
  uint32_t word_count_ = 1u;
  bool signed_ = false;
  std::array<uint32_t, kInlineWords> inline_val_{};
  std::array<uint32_t, kInlineWords> inline_xz_{};
  std::vector<uint32_t> heap_words_;
};

}  // namespace sv
