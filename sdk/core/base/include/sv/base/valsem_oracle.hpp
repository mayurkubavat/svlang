/// @file
/// @brief Independent Bit-Accurate Value-Semantics Oracle
///
///
/// Provides a completely independent per-bit reference implementation of
/// IEEE 1800-2023 §11 arbitrary-width 4-state arithmetic, shifts, bitwise ops,
/// and comparisons (`BitVec4`), plus IEEE 754 `shortreal`/`real` exact
/// bit-pattern helpers for cross-tier value-semantics parity testing under
/// `-ffp-contract=off`.

#pragma once

#include <bit>
#include <cstdint>
#include <vector>

#include "sv/base/logic4.hpp"

namespace sv::valsem {

/// Independent bit-by-bit 4-state vector (`bits[0]` = LSB).
struct BitVec4 {
  /// Bits.
  std::vector<Bit4> bits;
  /// True when interpreted as signed.
  bool is_signed = false;

  /// From logic4.
  [[nodiscard]] static BitVec4 FromLogic4(const Logic4& v);
  /// To logic4.
  [[nodiscard]] Logic4 ToLogic4() const;

  /// Width.
  [[nodiscard]] uint32_t Width() const noexcept { return static_cast<uint32_t>(bits.size()); }
  /// Returns `true` when is known.
  [[nodiscard]] bool IsKnown() const noexcept;
  /// Resize.
  [[nodiscard]] BitVec4 Resize(uint32_t new_width, bool target_signed) const;
};

// Bitwise & unary operations
/// Ref bit not.
[[nodiscard]] BitVec4 RefBitNot(const BitVec4& a);
/// Ref bit and.
[[nodiscard]] BitVec4 RefBitAnd(const BitVec4& a, const BitVec4& b);
/// Ref bit or.
[[nodiscard]] BitVec4 RefBitOr(const BitVec4& a, const BitVec4& b);
/// Ref bit xor.
[[nodiscard]] BitVec4 RefBitXor(const BitVec4& a, const BitVec4& b);

// Arithmetic operations (`+`, `-`, `*`, `/`, `%`, `**`)
/// Ref add.
[[nodiscard]] BitVec4 RefAdd(const BitVec4& a, const BitVec4& b);
/// Ref sub.
[[nodiscard]] BitVec4 RefSub(const BitVec4& a, const BitVec4& b);
/// Ref mul.
[[nodiscard]] BitVec4 RefMul(const BitVec4& a, const BitVec4& b);
/// Ref div.
[[nodiscard]] BitVec4 RefDiv(const BitVec4& a, const BitVec4& b);
/// Ref mod.
[[nodiscard]] BitVec4 RefMod(const BitVec4& a, const BitVec4& b);
/// Ref pow.
[[nodiscard]] BitVec4 RefPow(const BitVec4& a, const BitVec4& b);

// Shifts (`<<`, `>>`, `<<<`, `>>>`)
/// Ref shl.
[[nodiscard]] BitVec4 RefShl(const BitVec4& a, const BitVec4& shift);
/// Ref shr.
[[nodiscard]] BitVec4 RefShr(const BitVec4& a, const BitVec4& shift);
/// Ref ashr.
[[nodiscard]] BitVec4 RefAShr(const BitVec4& a, const BitVec4& shift);

// Comparisons (`==`, `!=`, `===`, `!==`, `==?`, `!=?`, `<`, `<=`, `>`, `>=`)
/// Ref eq.
[[nodiscard]] BitVec4 RefEq(const BitVec4& a, const BitVec4& b);
/// Ref neq.
[[nodiscard]] BitVec4 RefNeq(const BitVec4& a, const BitVec4& b);
/// Ref case eq.
[[nodiscard]] BitVec4 RefCaseEq(const BitVec4& a, const BitVec4& b);
/// Ref case neq.
[[nodiscard]] BitVec4 RefCaseNeq(const BitVec4& a, const BitVec4& b);
/// Ref wild eq.
[[nodiscard]] BitVec4 RefWildEq(const BitVec4& a, const BitVec4& b);
/// Ref wild neq.
[[nodiscard]] BitVec4 RefWildNeq(const BitVec4& a, const BitVec4& b);
/// Ref lt.
[[nodiscard]] BitVec4 RefLt(const BitVec4& a, const BitVec4& b);
/// Ref le.
[[nodiscard]] BitVec4 RefLe(const BitVec4& a, const BitVec4& b);
/// Ref gt.
[[nodiscard]] BitVec4 RefGt(const BitVec4& a, const BitVec4& b);
/// Ref ge.
[[nodiscard]] BitVec4 RefGe(const BitVec4& a, const BitVec4& b);

// IEEE 754 exact bit-pattern helpers (compiled under `-ffp-contract=off` / `/fp:precise`).
/// Real to bits.
[[nodiscard]] uint64_t RealToBits(double v) noexcept;
/// Bits to real.
[[nodiscard]] double BitsToReal(uint64_t bits) noexcept;
/// Short real to bits.
[[nodiscard]] uint32_t ShortRealToBits(float v) noexcept;
/// Bits to short real.
[[nodiscard]] float BitsToShortReal(uint32_t bits) noexcept;
/// Evaluates `a * b + c` as two separate IEEE 754 roundings (must NOT contract to FMA).
[[nodiscard]] double UncontractedMulAddReal(double a, double b, double c) noexcept;
/// Uncontracted mul add short real.
[[nodiscard]] float UncontractedMulAddShortReal(float a, float b, float c) noexcept;

}  // namespace sv::valsem
