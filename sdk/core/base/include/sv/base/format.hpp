// =============================================================================
// sv/base/format.hpp — Zero-Dependency, -fno-exceptions String Formatting
// =============================================================================
//
// Lightweight positional `{}` formatter used across `svlang/c++` (`sv::base`,
// `sv::syntax`, `sv::sema`) so core libraries stay 100% pure C++23 STL with
// zero third-party runtime dependencies and full `-fno-exceptions` safety.
// =============================================================================

#pragma once

#include <array>
#include <charconv>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

namespace sv {

namespace detail {

inline void AppendFormatArg(std::string& out, std::string_view v) {
  out.append(v);
}
inline void AppendFormatArg(std::string& out, const std::string& v) {
  out.append(v);
}
inline void AppendFormatArg(std::string& out, const char* v) {
  if (v != nullptr) {
    out.append(v);
  }
}
inline void AppendFormatArg(std::string& out, char v) {
  out.push_back(v);
}
inline void AppendFormatArg(std::string& out, bool v) {
  out.append(v ? "true" : "false");
}

template <typename T>
  requires std::integral<T> && (!std::same_as<T, bool>) && (!std::same_as<T, char>)
inline void AppendFormatArg(std::string& out, T v) {
  std::array<char, 32> buf{};
  const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), v);
  if (res.ec == std::errc{}) {
    out.append(buf.data(), static_cast<size_t>(res.ptr - buf.data()));
  }
}

template <typename T>
  requires std::floating_point<T>
inline void AppendFormatArg(std::string& out, T v) {
  out.append(std::to_string(v));
}

inline void FormatInto(std::string& out, std::string_view pattern) {
  out.append(pattern);
}

template <typename First, typename... Rest>
inline void FormatInto(std::string& out, std::string_view pattern, const First& first,
                       const Rest&... rest) {
  const size_t pos = pattern.find("{}");
  if (pos == std::string_view::npos) {
    out.append(pattern);
    return;
  }
  out.append(pattern.substr(0, pos));
  AppendFormatArg(out, first);
  FormatInto(out, pattern.substr(pos + 2), rest...);
}

}  // namespace detail

/// Formats `pattern` by substituting each `{}` placeholder in order.
template <typename... Args>
[[nodiscard]] inline std::string Format(std::string_view pattern, const Args&... args) {
  std::string out;
  out.reserve(pattern.size() + sizeof...(Args) * 16);
  detail::FormatInto(out, pattern, args...);
  return out;
}

/// Formats a byte as two lowercase hexadecimal digits (e.g. `0x0a` -> `"0a"`).
[[nodiscard]] inline std::string FormatHex2(uint8_t byte_val) {
  static constexpr std::string_view kHex = "0123456789abcdef";
  std::string out(2, '0');
  out[0] = kHex[(static_cast<uint32_t>(byte_val) >> 4u) & 0x0Fu];
  out[1] = kHex[static_cast<uint32_t>(byte_val) & 0x0Fu];
  return out;
}

}  // namespace sv
