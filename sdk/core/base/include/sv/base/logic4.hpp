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
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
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

  Logic4() noexcept = default;
  /// Constructs a `Logic4` instance.
  explicit Logic4(uint32_t width, bool is_signed = false);
  /// Default constructor for `Logic4`.
  Logic4(const Logic4& other) = default;
  /// Overloaded `=` operator.
  Logic4& operator=(const Logic4& other) = default;
  /// Constructs a `Logic4` instance.
  Logic4(Logic4&& other) noexcept;
  /// Overloaded `=` operator.
  Logic4& operator=(Logic4&& other) noexcept;
  ~Logic4() = default;

  /// Zero.
  [[nodiscard]] static Logic4 Zero(uint32_t width, bool is_signed = false);
  /// All x.
  [[nodiscard]] static Logic4 AllX(uint32_t width, bool is_signed = false);
  /// All z.
  [[nodiscard]] static Logic4 AllZ(uint32_t width, bool is_signed = false);
  /// From u64.
  [[nodiscard]] static Logic4 FromU64(uint32_t width, uint64_t value, bool is_signed = false);
  /// From i64.
  [[nodiscard]] static Logic4 FromI64(uint32_t width, int64_t value, bool is_signed = true);
  /// From word pair.
  [[nodiscard]] static Logic4 FromWordPair(uint32_t width, bool is_signed, uint32_t val_word,
                                           uint32_t xz_word) noexcept;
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
  [[nodiscard]] bool IsKnown() const noexcept;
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

  /// Returns `u64` value if fully known and `width <= 64`, otherwise `std::nullopt`.
  [[nodiscard]] std::optional<uint64_t> ToU64() const noexcept;
  /// IEEE 1800-2023 §6.11 2-state coercion (`X`/`Z` -> `0`).
  [[nodiscard]] Logic4 ToTwoState() const;
  /// Resizes to `new_width` bits (sign-extending if both source and target are signed).
  [[nodiscard]] Logic4 Resize(uint32_t new_width, bool target_signed) const;
  /// IEEE 1800-2023 truthiness: true iff any bit is a known `1`.
  [[nodiscard]] bool IsTrue() const noexcept;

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
