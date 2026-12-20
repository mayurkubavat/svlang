/// @file
/// @brief Overflow-safe signed range-span computation for packed/unpacked dimensions.
///
/// Computes `|hi - lo| + 1` in unsigned 64-bit arithmetic so extreme bounds such
/// as `[INT64_MAX:INT64_MIN]` never trigger signed subtraction UB or
/// `std::abs(INT64_MIN)` UB.

#pragma once

#include <cstdint>
#include <optional>

namespace sv::base {

/// Default upper bound on a single packed or unpacked range span (64 Mi elements/bits).
inline constexpr uint32_t kDefaultMaxRangeSpan = 1u << 26u;

/// Computes `|hi - lo| + 1` without signed overflow UB.
///
/// @param hi First bound of the range (MSB or left bound).
/// @param lo Second bound of the range (LSB or right bound).
/// @param max_width Inclusive upper cap on the returned span.
/// @return The positive span if `|hi - lo| + 1 <= max_width`, or `std::nullopt` if it exceeds
///         `max_width`.
[[nodiscard]] constexpr std::optional<uint32_t> CheckedRangeSpan(
    int64_t hi, int64_t lo, uint32_t max_width = kDefaultMaxRangeSpan) noexcept {
  const uint64_t u_hi = static_cast<uint64_t>(hi);
  const uint64_t u_lo = static_cast<uint64_t>(lo);
  const uint64_t diff = (hi >= lo) ? (u_hi - u_lo) : (u_lo - u_hi);
  if (diff >= static_cast<uint64_t>(max_width)) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(diff + 1u);
}

/// Computes `|hi - lo| + 1`, saturating to `max_width` if the span exceeds it.
///
/// @param hi First bound of the range (MSB or left bound).
/// @param lo Second bound of the range (LSB or right bound).
/// @param max_width Inclusive upper cap on the returned span.
/// @return `min(|hi - lo| + 1, max_width)` computed in unsigned arithmetic without UB.
[[nodiscard]] constexpr uint32_t ClampedRangeSpan(
    int64_t hi, int64_t lo, uint32_t max_width = kDefaultMaxRangeSpan) noexcept {
  const auto span = CheckedRangeSpan(hi, lo, max_width);
  return span.value_or(max_width);
}

}  // namespace sv::base
