/// @file
/// @brief Value-semantics oracle helpers for IEEE 1800-2023 4-state expression verification.
///
/// Invariant: pure deterministic evaluation with zero global mutable state.

#include "sv/base/valsem_oracle.hpp"

#include <algorithm>
#include <bit>

namespace sv::valsem {

namespace {

BitVec4 MakeAll(uint32_t w, Bit4 b, bool is_signed) {
  BitVec4 out;
  out.bits.assign(w == 0u ? 1u : w, b);
  out.is_signed = is_signed;
  return out;
}

BitVec4 MakeBit1(Bit4 b) {
  return MakeAll(1u, b, false);
}

BitVec4 MakeU64(uint32_t w, uint64_t v, bool is_signed) {
  BitVec4 out = MakeAll(w, Bit4::kZero, is_signed);
  for (uint32_t i = 0; i < out.Width() && i < 64u; ++i) {
    out.bits[i] = ((v >> i) & 1ull) != 0ull ? Bit4::kOne : Bit4::kZero;
  }
  return out;
}

bool IsZeroKnown(const BitVec4& v) noexcept {
  for (Bit4 b : v.bits) {
    if (b != Bit4::kZero) {
      return false;
    }
  }
  return true;
}

bool IsOneKnown(const BitVec4& v) noexcept {
  if (v.bits.empty() || v.bits[0] != Bit4::kOne) {
    return false;
  }
  for (size_t i = 1; i < v.bits.size(); ++i) {
    if (v.bits[i] != Bit4::kZero) {
      return false;
    }
  }
  return true;
}

bool IsAllOnesKnown(const BitVec4& v) noexcept {
  for (Bit4 b : v.bits) {
    if (b != Bit4::kOne) {
      return false;
    }
  }
  return true;
}

BitVec4 AddKnownBitwise(const BitVec4& a, const BitVec4& b, bool is_signed) {
  const uint32_t w = a.Width();
  BitVec4 out = MakeAll(w, Bit4::kZero, is_signed);
  uint32_t carry = 0u;
  for (uint32_t i = 0; i < w; ++i) {
    const uint32_t ba = (a.bits[i] == Bit4::kOne) ? 1u : 0u;
    const uint32_t bb = (b.bits[i] == Bit4::kOne) ? 1u : 0u;
    const uint32_t sum = ba + bb + carry;
    out.bits[i] = (sum & 1u) != 0u ? Bit4::kOne : Bit4::kZero;
    carry = sum >> 1u;
  }
  return out;
}

BitVec4 NegateKnownBitwise(const BitVec4& a) {
  BitVec4 inv = a;
  for (Bit4& b : inv.bits) {
    b = (b == Bit4::kOne) ? Bit4::kZero : Bit4::kOne;
  }
  return AddKnownBitwise(inv, MakeU64(a.Width(), 1u, a.is_signed), a.is_signed);
}

int CmpUnsignedKnownBitwise(const BitVec4& a, const BitVec4& b) noexcept {
  const uint32_t w = std::max(a.Width(), b.Width());
  for (uint32_t i = w; i-- > 0;) {
    const bool ba = (i < a.Width()) && (a.bits[i] == Bit4::kOne);
    const bool bb = (i < b.Width()) && (b.bits[i] == Bit4::kOne);
    if (ba != bb) {
      return ba ? 1 : -1;
    }
  }
  return 0;
}

BitVec4 SubKnownBitwise(const BitVec4& a, const BitVec4& b, bool is_signed) {
  const uint32_t w = a.Width();
  BitVec4 out = MakeAll(w, Bit4::kZero, is_signed);
  int borrow = 0;
  for (uint32_t i = 0; i < w; ++i) {
    const int ba = (a.bits[i] == Bit4::kOne) ? 1 : 0;
    const int bb = (b.bits[i] == Bit4::kOne) ? 1 : 0;
    int diff = ba - bb - borrow;
    if (diff < 0) {
      diff += 2;
      borrow = 1;
    } else {
      borrow = 0;
    }
    out.bits[i] = (diff != 0) ? Bit4::kOne : Bit4::kZero;
  }
  return out;
}

BitVec4 Shl1(const BitVec4& v) {
  BitVec4 out = MakeAll(v.Width(), Bit4::kZero, v.is_signed);
  for (uint32_t i = 1u; i < v.Width(); ++i) {
    out.bits[i] = v.bits[i - 1u];
  }
  return out;
}

std::pair<BitVec4, BitVec4> DivModUnsignedBitwise(const BitVec4& num, const BitVec4& den) {
  const uint32_t w = num.Width();
  BitVec4 q = MakeAll(w, Bit4::kZero, false);
  BitVec4 r = MakeAll(w, Bit4::kZero, false);
  for (uint32_t i = w; i-- > 0;) {
    r = Shl1(r);
    r.bits[0] = num.bits[i];
    if (CmpUnsignedKnownBitwise(r, den) >= 0) {
      r = SubKnownBitwise(r, den, false);
      q.bits[i] = Bit4::kOne;
    }
  }
  return {std::move(q), std::move(r)};
}

std::optional<uint64_t> ShiftToU64(const BitVec4& sh) noexcept {
  if (!sh.IsKnown()) {
    return std::nullopt;
  }
  for (uint32_t i = 64u; i < sh.Width(); ++i) {
    if (sh.bits[i] == Bit4::kOne) {
      return std::nullopt;
    }
  }
  uint64_t v = 0;
  for (uint32_t i = 0; i < sh.Width() && i < 64u; ++i) {
    if (sh.bits[i] == Bit4::kOne) {
      v |= (1ull << i);
    }
  }
  return v;
}

}  // namespace

BitVec4 BitVec4::FromLogic4(const Logic4& v) {
  BitVec4 out;
  out.bits.resize(v.Width());
  out.is_signed = v.IsSigned();
  for (uint32_t i = 0; i < v.Width(); ++i) {
    out.bits[i] = v.Bit(i);
  }
  return out;
}

Logic4 BitVec4::ToLogic4() const {
  Logic4 out(Width(), is_signed);
  for (uint32_t i = 0; i < Width(); ++i) {
    out.SetBit(i, bits[i]);
  }
  return out;
}

bool BitVec4::IsKnown() const noexcept {
  for (Bit4 b : bits) {
    if (b == Bit4::kX || b == Bit4::kZ) {
      return false;
    }
  }
  return true;
}

BitVec4 BitVec4::Resize(uint32_t new_width, bool target_signed) const {
  const uint32_t w = new_width == 0u ? 1u : new_width;
  BitVec4 out = MakeAll(w, Bit4::kZero, target_signed);
  const uint32_t copy_n = std::min(Width(), w);
  for (uint32_t i = 0; i < copy_n; ++i) {
    out.bits[i] = bits[i];
  }
  if (w > Width() && is_signed && target_signed) {
    const Bit4 msb = bits.back();
    for (uint32_t i = Width(); i < w; ++i) {
      out.bits[i] = msb;
    }
  }
  return out;
}

BitVec4 RefBitNot(const BitVec4& a) {
  BitVec4 out = a;
  for (Bit4& b : out.bits) {
    if (b == Bit4::kZero) {
      b = Bit4::kOne;
    } else if (b == Bit4::kOne) {
      b = Bit4::kZero;
    } else {
      b = Bit4::kX;
    }
  }
  return out;
}

BitVec4 RefBitAnd(const BitVec4& a, const BitVec4& b) {
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool sg = a.is_signed && b.is_signed;
  const BitVec4 sa = a.Resize(w, sg);
  const BitVec4 sb = b.Resize(w, sg);
  BitVec4 out = MakeAll(w, Bit4::kX, sg);
  for (uint32_t i = 0; i < w; ++i) {
    if (sa.bits[i] == Bit4::kZero || sb.bits[i] == Bit4::kZero) {
      out.bits[i] = Bit4::kZero;
    } else if (sa.bits[i] == Bit4::kOne && sb.bits[i] == Bit4::kOne) {
      out.bits[i] = Bit4::kOne;
    } else {
      out.bits[i] = Bit4::kX;
    }
  }
  return out;
}

BitVec4 RefBitOr(const BitVec4& a, const BitVec4& b) {
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool sg = a.is_signed && b.is_signed;
  const BitVec4 sa = a.Resize(w, sg);
  const BitVec4 sb = b.Resize(w, sg);
  BitVec4 out = MakeAll(w, Bit4::kX, sg);
  for (uint32_t i = 0; i < w; ++i) {
    if (sa.bits[i] == Bit4::kOne || sb.bits[i] == Bit4::kOne) {
      out.bits[i] = Bit4::kOne;
    } else if (sa.bits[i] == Bit4::kZero && sb.bits[i] == Bit4::kZero) {
      out.bits[i] = Bit4::kZero;
    } else {
      out.bits[i] = Bit4::kX;
    }
  }
  return out;
}

BitVec4 RefBitXor(const BitVec4& a, const BitVec4& b) {
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool sg = a.is_signed && b.is_signed;
  const BitVec4 sa = a.Resize(w, sg);
  const BitVec4 sb = b.Resize(w, sg);
  BitVec4 out = MakeAll(w, Bit4::kX, sg);
  for (uint32_t i = 0; i < w; ++i) {
    if ((sa.bits[i] == Bit4::kZero || sa.bits[i] == Bit4::kOne) &&
        (sb.bits[i] == Bit4::kZero || sb.bits[i] == Bit4::kOne)) {
      out.bits[i] = (sa.bits[i] != sb.bits[i]) ? Bit4::kOne : Bit4::kZero;
    } else {
      out.bits[i] = Bit4::kX;
    }
  }
  return out;
}

BitVec4 RefAdd(const BitVec4& a, const BitVec4& b) {
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool sg = a.is_signed && b.is_signed;
  if (!a.IsKnown() || !b.IsKnown()) {
    return MakeAll(w, Bit4::kX, sg);
  }
  return AddKnownBitwise(a.Resize(w, sg), b.Resize(w, sg), sg);
}

BitVec4 RefSub(const BitVec4& a, const BitVec4& b) {
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool sg = a.is_signed && b.is_signed;
  if (!a.IsKnown() || !b.IsKnown()) {
    return MakeAll(w, Bit4::kX, sg);
  }
  return SubKnownBitwise(a.Resize(w, sg), b.Resize(w, sg), sg);
}

BitVec4 RefMul(const BitVec4& a, const BitVec4& b) {
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool sg = a.is_signed && b.is_signed;
  if (!a.IsKnown() || !b.IsKnown()) {
    return MakeAll(w, Bit4::kX, sg);
  }
  BitVec4 sa = a.Resize(w, sg);
  const BitVec4 sb = b.Resize(w, sg);
  BitVec4 acc = MakeAll(w, Bit4::kZero, sg);
  for (uint32_t i = 0; i < w; ++i) {
    if (sb.bits[i] == Bit4::kOne) {
      acc = AddKnownBitwise(acc, sa, sg);
    }
    sa = Shl1(sa);
  }
  return acc;
}

BitVec4 RefDiv(const BitVec4& a, const BitVec4& b) {
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool sg = a.is_signed && b.is_signed;
  if (!a.IsKnown() || !b.IsKnown()) {
    return MakeAll(w, Bit4::kX, sg);
  }
  const BitVec4 sa = a.Resize(w, sg);
  const BitVec4 sb = b.Resize(w, sg);
  if (IsZeroKnown(sb)) {
    return MakeAll(w, Bit4::kX, sg);
  }
  if (!sg) {
    return DivModUnsignedBitwise(sa, sb).first;
  }
  const bool na = sa.bits[w - 1u] == Bit4::kOne;
  const bool nb = sb.bits[w - 1u] == Bit4::kOne;
  const BitVec4 ua = na ? NegateKnownBitwise(sa).Resize(w, false) : sa.Resize(w, false);
  const BitVec4 ub = nb ? NegateKnownBitwise(sb).Resize(w, false) : sb.Resize(w, false);
  BitVec4 q = DivModUnsignedBitwise(ua, ub).first.Resize(w, true);
  if (na != nb) {
    q = NegateKnownBitwise(q);
  }
  return q;
}

BitVec4 RefMod(const BitVec4& a, const BitVec4& b) {
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool sg = a.is_signed && b.is_signed;
  if (!a.IsKnown() || !b.IsKnown()) {
    return MakeAll(w, Bit4::kX, sg);
  }
  const BitVec4 sa = a.Resize(w, sg);
  const BitVec4 sb = b.Resize(w, sg);
  if (IsZeroKnown(sb)) {
    return MakeAll(w, Bit4::kX, sg);
  }
  if (!sg) {
    return DivModUnsignedBitwise(sa, sb).second;
  }
  const bool na = sa.bits[w - 1u] == Bit4::kOne;
  const bool nb = sb.bits[w - 1u] == Bit4::kOne;
  const BitVec4 ua = na ? NegateKnownBitwise(sa).Resize(w, false) : sa.Resize(w, false);
  const BitVec4 ub = nb ? NegateKnownBitwise(sb).Resize(w, false) : sb.Resize(w, false);
  BitVec4 r = DivModUnsignedBitwise(ua, ub).second.Resize(w, true);
  if (na) {
    r = NegateKnownBitwise(r);
  }
  return r;
}

BitVec4 RefPow(const BitVec4& a, const BitVec4& b) {
  const uint32_t w = a.Width();
  const bool sg = a.is_signed && b.is_signed;
  if (!a.IsKnown() || !b.IsKnown()) {
    return MakeAll(w, Bit4::kX, sg);
  }
  if (b.is_signed && b.bits.back() == Bit4::kOne) {
    if (IsZeroKnown(a)) {
      return MakeAll(w, Bit4::kX, sg);
    }
    if (IsOneKnown(a)) {
      return MakeU64(w, 1u, sg);
    }
    if (a.is_signed && IsAllOnesKnown(a)) {
      return b.bits[0] == Bit4::kOne ? MakeAll(w, Bit4::kOne, sg) : MakeU64(w, 1u, sg);
    }
    return MakeAll(w, Bit4::kZero, sg);
  }
  if (IsZeroKnown(b)) {
    return MakeU64(w, 1u, sg);
  }
  if (IsZeroKnown(a)) {
    return MakeAll(w, Bit4::kZero, sg);
  }
  if (IsOneKnown(a)) {
    return MakeU64(w, 1u, sg);
  }
  if (a.is_signed && IsAllOnesKnown(a)) {
    return b.bits[0] == Bit4::kOne ? MakeAll(w, Bit4::kOne, sg) : MakeU64(w, 1u, sg);
  }
  BitVec4 res = MakeU64(w, 1u, sg);
  BitVec4 base = a.Resize(w, sg);
  uint32_t top = b.Width();
  while (top > 0u && b.bits[top - 1u] != Bit4::kOne) {
    --top;
  }
  if (base.bits[0] == Bit4::kZero) {
    const auto eu = ShiftToU64(b);
    if (!eu.has_value() || *eu >= static_cast<uint64_t>(w)) {
      return MakeAll(w, Bit4::kZero, sg);
    }
  }
  for (uint32_t i = 0; i < top; ++i) {
    if (b.bits[i] == Bit4::kOne) {
      res = RefMul(res, base);
    }
    if (i + 1u < top) {
      base = RefMul(base, base);
    }
  }
  return res;
}

BitVec4 RefShl(const BitVec4& a, const BitVec4& shift) {
  if (!shift.IsKnown()) {
    return MakeAll(a.Width(), Bit4::kX, a.is_signed);
  }
  const auto su = ShiftToU64(shift);
  if (!su.has_value() || *su >= a.Width()) {
    return MakeAll(a.Width(), Bit4::kZero, a.is_signed);
  }
  const auto s = static_cast<uint32_t>(*su);
  BitVec4 out = MakeAll(a.Width(), Bit4::kZero, a.is_signed);
  for (uint32_t i = s; i < a.Width(); ++i) {
    out.bits[i] = a.bits[i - s];
  }
  return out;
}

BitVec4 RefShr(const BitVec4& a, const BitVec4& shift) {
  if (!shift.IsKnown()) {
    return MakeAll(a.Width(), Bit4::kX, a.is_signed);
  }
  const auto su = ShiftToU64(shift);
  if (!su.has_value() || *su >= a.Width()) {
    return MakeAll(a.Width(), Bit4::kZero, a.is_signed);
  }
  const auto s = static_cast<uint32_t>(*su);
  BitVec4 out = MakeAll(a.Width(), Bit4::kZero, a.is_signed);
  for (uint32_t i = 0; i + s < a.Width(); ++i) {
    out.bits[i] = a.bits[i + s];
  }
  return out;
}

BitVec4 RefAShr(const BitVec4& a, const BitVec4& shift) {
  if (!a.is_signed) {
    return RefShr(a, shift);
  }
  if (!shift.IsKnown()) {
    return MakeAll(a.Width(), Bit4::kX, true);
  }
  const Bit4 sign = a.bits.back();
  const auto su = ShiftToU64(shift);
  if (!su.has_value() || *su >= a.Width()) {
    return MakeAll(a.Width(), sign, true);
  }
  const auto s = static_cast<uint32_t>(*su);
  BitVec4 out = MakeAll(a.Width(), sign, true);
  for (uint32_t i = 0; i + s < a.Width(); ++i) {
    out.bits[i] = a.bits[i + s];
  }
  return out;
}

BitVec4 RefEq(const BitVec4& a, const BitVec4& b) {
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool sg = a.is_signed && b.is_signed;
  const BitVec4 sa = a.Resize(w, sg);
  const BitVec4 sb = b.Resize(w, sg);
  bool saw_unk = false;
  for (uint32_t i = 0; i < w; ++i) {
    if (sa.bits[i] == Bit4::kX || sa.bits[i] == Bit4::kZ || sb.bits[i] == Bit4::kX ||
        sb.bits[i] == Bit4::kZ) {
      saw_unk = true;
    } else if (sa.bits[i] != sb.bits[i]) {
      return MakeBit1(Bit4::kZero);
    }
  }
  return MakeBit1(saw_unk ? Bit4::kX : Bit4::kOne);
}

BitVec4 RefNeq(const BitVec4& a, const BitVec4& b) {
  const Bit4 eq = RefEq(a, b).bits[0];
  if (eq == Bit4::kOne) {
    return MakeBit1(Bit4::kZero);
  }
  if (eq == Bit4::kZero) {
    return MakeBit1(Bit4::kOne);
  }
  return MakeBit1(Bit4::kX);
}

BitVec4 RefCaseEq(const BitVec4& a, const BitVec4& b) {
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool sg = a.is_signed && b.is_signed;
  const BitVec4 sa = a.Resize(w, sg);
  const BitVec4 sb = b.Resize(w, sg);
  for (uint32_t i = 0; i < w; ++i) {
    if (sa.bits[i] != sb.bits[i]) {
      return MakeBit1(Bit4::kZero);
    }
  }
  return MakeBit1(Bit4::kOne);
}

BitVec4 RefCaseNeq(const BitVec4& a, const BitVec4& b) {
  return MakeBit1(RefCaseEq(a, b).bits[0] == Bit4::kOne ? Bit4::kZero : Bit4::kOne);
}

BitVec4 RefWildEq(const BitVec4& a, const BitVec4& b) {
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool sg = a.is_signed && b.is_signed;
  const BitVec4 sa = a.Resize(w, sg);
  const BitVec4 sb = b.Resize(w, sg);
  bool saw_unk = false;
  for (uint32_t i = 0; i < w; ++i) {
    if (sb.bits[i] == Bit4::kX || sb.bits[i] == Bit4::kZ) {
      continue;
    }
    if (sa.bits[i] == Bit4::kX || sa.bits[i] == Bit4::kZ) {
      saw_unk = true;
    } else if (sa.bits[i] != sb.bits[i]) {
      return MakeBit1(Bit4::kZero);
    }
  }
  return MakeBit1(saw_unk ? Bit4::kX : Bit4::kOne);
}

BitVec4 RefWildNeq(const BitVec4& a, const BitVec4& b) {
  const Bit4 eq = RefWildEq(a, b).bits[0];
  if (eq == Bit4::kOne) {
    return MakeBit1(Bit4::kZero);
  }
  if (eq == Bit4::kZero) {
    return MakeBit1(Bit4::kOne);
  }
  return MakeBit1(Bit4::kX);
}

namespace {

std::optional<int> RefCmp(const BitVec4& a, const BitVec4& b) noexcept {
  if (!a.IsKnown() || !b.IsKnown()) {
    return std::nullopt;
  }
  const uint32_t w = std::max(a.Width(), b.Width());
  const bool sg = a.is_signed && b.is_signed;
  const BitVec4 sa = a.Resize(w, sg);
  const BitVec4 sb = b.Resize(w, sg);
  if (sg) {
    const bool na = sa.bits[w - 1u] == Bit4::kOne;
    const bool nb = sb.bits[w - 1u] == Bit4::kOne;
    if (na != nb) {
      return na ? -1 : 1;
    }
  }
  return CmpUnsignedKnownBitwise(sa, sb);
}

}  // namespace

BitVec4 RefLt(const BitVec4& a, const BitVec4& b) {
  const auto c = RefCmp(a, b);
  return c.has_value() ? MakeBit1(*c < 0 ? Bit4::kOne : Bit4::kZero) : MakeBit1(Bit4::kX);
}

BitVec4 RefLe(const BitVec4& a, const BitVec4& b) {
  const auto c = RefCmp(a, b);
  return c.has_value() ? MakeBit1(*c <= 0 ? Bit4::kOne : Bit4::kZero) : MakeBit1(Bit4::kX);
}

BitVec4 RefGt(const BitVec4& a, const BitVec4& b) {
  const auto c = RefCmp(a, b);
  return c.has_value() ? MakeBit1(*c > 0 ? Bit4::kOne : Bit4::kZero) : MakeBit1(Bit4::kX);
}

BitVec4 RefGe(const BitVec4& a, const BitVec4& b) {
  const auto c = RefCmp(a, b);
  return c.has_value() ? MakeBit1(*c >= 0 ? Bit4::kOne : Bit4::kZero) : MakeBit1(Bit4::kX);
}

uint64_t RealToBits(double v) noexcept {
  return std::bit_cast<uint64_t>(v);
}

double BitsToReal(uint64_t bits) noexcept {
  return std::bit_cast<double>(bits);
}

uint32_t ShortRealToBits(float v) noexcept {
  return std::bit_cast<uint32_t>(v);
}

float BitsToShortReal(uint32_t bits) noexcept {
  return std::bit_cast<float>(bits);
}

double UncontractedMulAddReal(double a, double b, double c) noexcept {
  return (a * b) + c;
}

float UncontractedMulAddShortReal(float a, float b, float c) noexcept {
  return (a * b) + c;
}

}  // namespace sv::valsem
