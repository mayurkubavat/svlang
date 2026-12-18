// =============================================================================
// sv/base/valsem_oracle.hpp — Independent Bit-Accurate Value-Semantics Oracle
// =============================================================================
//
// Provides a completely independent per-bit reference implementation of
// IEEE 1800-2023 §11 arbitrary-width 4-state arithmetic, shifts, bitwise ops,
// and comparisons (`BitVec4`), plus IEEE 754 `shortreal`/`real` exact
// bit-pattern helpers for cross-tier value-semantics parity testing under
// `-ffp-contract=off`.
// =============================================================================

#pragma once

#include <bit>
#include <cstdint>
#include <vector>

#include "sv/base/logic4.hpp"

namespace sv::valsem {

/// Independent bit-by-bit 4-state vector (`bits[0]` = LSB).
struct BitVec4 {
  std::vector<Bit4> bits;
  bool is_signed = false;

  [[nodiscard]] static BitVec4 FromLogic4(const Logic4& v);
  [[nodiscard]] Logic4 ToLogic4() const;

  [[nodiscard]] uint32_t Width() const noexcept { return static_cast<uint32_t>(bits.size()); }
  [[nodiscard]] bool IsKnown() const noexcept;
  [[nodiscard]] BitVec4 Resize(uint32_t new_width, bool target_signed) const;
};

// Bitwise & unary operations
[[nodiscard]] BitVec4 RefBitNot(const BitVec4& a);
[[nodiscard]] BitVec4 RefBitAnd(const BitVec4& a, const BitVec4& b);
[[nodiscard]] BitVec4 RefBitOr(const BitVec4& a, const BitVec4& b);
[[nodiscard]] BitVec4 RefBitXor(const BitVec4& a, const BitVec4& b);

// Arithmetic operations (`+`, `-`, `*`, `/`, `%`, `**`)
[[nodiscard]] BitVec4 RefAdd(const BitVec4& a, const BitVec4& b);
[[nodiscard]] BitVec4 RefSub(const BitVec4& a, const BitVec4& b);
[[nodiscard]] BitVec4 RefMul(const BitVec4& a, const BitVec4& b);
[[nodiscard]] BitVec4 RefDiv(const BitVec4& a, const BitVec4& b);
[[nodiscard]] BitVec4 RefMod(const BitVec4& a, const BitVec4& b);
[[nodiscard]] BitVec4 RefPow(const BitVec4& a, const BitVec4& b);

// Shifts (`<<`, `>>`, `<<<`, `>>>`)
[[nodiscard]] BitVec4 RefShl(const BitVec4& a, const BitVec4& shift);
[[nodiscard]] BitVec4 RefShr(const BitVec4& a, const BitVec4& shift);
[[nodiscard]] BitVec4 RefAShr(const BitVec4& a, const BitVec4& shift);

// Comparisons (`==`, `!=`, `===`, `!==`, `==?`, `!=?`, `<`, `<=`, `>`, `>=`)
[[nodiscard]] BitVec4 RefEq(const BitVec4& a, const BitVec4& b);
[[nodiscard]] BitVec4 RefNeq(const BitVec4& a, const BitVec4& b);
[[nodiscard]] BitVec4 RefCaseEq(const BitVec4& a, const BitVec4& b);
[[nodiscard]] BitVec4 RefCaseNeq(const BitVec4& a, const BitVec4& b);
[[nodiscard]] BitVec4 RefWildEq(const BitVec4& a, const BitVec4& b);
[[nodiscard]] BitVec4 RefWildNeq(const BitVec4& a, const BitVec4& b);
[[nodiscard]] BitVec4 RefLt(const BitVec4& a, const BitVec4& b);
[[nodiscard]] BitVec4 RefLe(const BitVec4& a, const BitVec4& b);
[[nodiscard]] BitVec4 RefGt(const BitVec4& a, const BitVec4& b);
[[nodiscard]] BitVec4 RefGe(const BitVec4& a, const BitVec4& b);

// IEEE 754 exact bit-pattern helpers (compiled under `-ffp-contract=off` / `/fp:precise`).
[[nodiscard]] uint64_t RealToBits(double v) noexcept;
[[nodiscard]] double BitsToReal(uint64_t bits) noexcept;
[[nodiscard]] uint32_t ShortRealToBits(float v) noexcept;
[[nodiscard]] float BitsToShortReal(uint32_t bits) noexcept;
/// Evaluates `a * b + c` as two separate IEEE 754 roundings (must NOT contract to FMA).
[[nodiscard]] double UncontractedMulAddReal(double a, double b, double c) noexcept;
[[nodiscard]] float UncontractedMulAddShortReal(float a, float b, float c) noexcept;

}  // namespace sv::valsem
