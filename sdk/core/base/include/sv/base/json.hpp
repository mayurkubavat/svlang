/// @file
/// @brief Zero-dependency, `-fno-exceptions`-safe RFC 8259 JSON DOM, parser, and string escaping.
///
/// Shared Layer-0 JSON utility used across `sv::base`, `sv::spine`, `sv::ir`,
/// `sv::tools` (LSP, MCP, DAP/WCP, linter), and `sv::c_api`.

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/error.hpp"

namespace sv::base {

/// Default maximum container nesting depth accepted by `ParseJson`.
inline constexpr uint32_t kDefaultMaxJsonDepth = 64u;

/// Appends `text` as a double-quoted, RFC 8259-escaped JSON string literal to `out`.
///
/// Escapes `"`, `\`, `\b`, `\f`, `\n`, `\r`, `\t`, and all remaining control
/// characters `< 0x20` as lowercase `\u00XX`.
///
/// @param out Destination string buffer to append to.
/// @param text Unescaped UTF-8 input string.
void AppendEscapedJson(std::string& out, std::string_view text);

/// Returns `text` encoded as a double-quoted, RFC 8259-escaped JSON string literal.
///
/// @param text Unescaped UTF-8 input string.
/// @return Quoted and escaped JSON string (e.g. `"hello\n"`).
[[nodiscard]] std::string EscapeJson(std::string_view text);

/// Tagged DOM node representing any RFC 8259 JSON value.
struct JsonValue {
  /// Discriminant for the active JSON value type.
  enum class Kind : uint8_t {
    kNull = 0,    ///< JSON `null`.
    kBool = 1,    ///< JSON `true` or `false`.
    kInt = 2,     ///< Signed 64-bit integer (negative or explicitly signed).
    kUint = 3,    ///< Unsigned 64-bit integer (non-negative).
    kDouble = 4,  ///< IEEE-754 double-precision floating-point number.
    kString = 5,  ///< Unescaped UTF-8 string value.
    kArray = 6,   ///< Ordered JSON array of `JsonValue` elements.
    kObject = 7,  ///< Ordered map from UTF-8 keys to `JsonValue` members.
  };

  Kind kind = Kind::kNull;                                ///< Active discriminant.
  bool bool_val = false;                                  ///< Payload when `kind == Kind::kBool`.
  int64_t int_val = 0;                                    ///< Payload when `kind == Kind::kInt`.
  uint64_t uint_val = 0;                                  ///< Payload when `kind == Kind::kUint`.
  double double_val = 0.0;                                ///< Payload when `kind == Kind::kDouble`.
  std::string str_val;                                    ///< Payload when `kind == Kind::kString`.
  std::vector<JsonValue> arr_val;                         ///< Payload when `kind == Kind::kArray`.
  std::map<std::string, JsonValue, std::less<>> obj_val;  ///< Payload when `kind == Kind::kObject`.

  /// Returns `true` if this value is `null`.
  [[nodiscard]] bool IsNull() const noexcept { return kind == Kind::kNull; }
  /// Returns `true` if this value is a boolean.
  [[nodiscard]] bool IsBool() const noexcept { return kind == Kind::kBool; }
  /// Returns `true` if this value is a signed or unsigned integer.
  [[nodiscard]] bool IsIntLike() const noexcept {
    return kind == Kind::kInt || kind == Kind::kUint;
  }
  /// Returns `true` if this value is any JSON number (int, uint, or double).
  [[nodiscard]] bool IsNumber() const noexcept {
    return kind == Kind::kInt || kind == Kind::kUint || kind == Kind::kDouble;
  }
  /// Returns `true` if this value is a string.
  [[nodiscard]] bool IsString() const noexcept { return kind == Kind::kString; }
  /// Returns `true` if this value is an array.
  [[nodiscard]] bool IsArray() const noexcept { return kind == Kind::kArray; }
  /// Returns `true` if this value is an object.
  [[nodiscard]] bool IsObject() const noexcept { return kind == Kind::kObject; }

  /// Looks up `key` in a JSON object.
  ///
  /// @param key Member name to look up.
  /// @return Non-owning pointer to the member value, or `nullptr` if not an object or not found.
  [[nodiscard]] const JsonValue* Find(std::string_view key) const noexcept;

  /// Returns the string value of object member `key`, or `std::nullopt` if missing/wrong type.
  ///
  /// @param key Member name to look up.
  /// @return Non-owning `std::string_view` referencing `str_val` inside this `JsonValue`.
  [[nodiscard]] std::optional<std::string_view> GetString(std::string_view key) const noexcept;

  /// Returns an owned copy of object member `key`'s string value, or `std::nullopt`.
  ///
  /// @param key Member name to look up.
  /// @return Owned `std::string` copy if present and `Kind::kString`, else `std::nullopt`.
  [[nodiscard]] std::optional<std::string> GetStringCopy(std::string_view key) const;

  /// Returns the boolean value of object member `key`, or `std::nullopt` if missing/wrong type.
  ///
  /// @param key Member name to look up.
  /// @return Boolean value if present and `Kind::kBool`, else `std::nullopt`.
  [[nodiscard]] std::optional<bool> GetBool(std::string_view key) const noexcept;

  /// Returns the signed 64-bit integer value of object member `key`, or `std::nullopt`.
  ///
  /// Accepts both `Kind::kInt` and `Kind::kUint` values within `[INT64_MIN, INT64_MAX]`.
  ///
  /// @param key Member name to look up.
  /// @return Signed 64-bit integer if representable, else `std::nullopt`.
  [[nodiscard]] std::optional<int64_t> GetInt(std::string_view key) const noexcept;

  /// Returns the unsigned 64-bit integer value of object member `key`, or `std::nullopt`.
  ///
  /// Accepts both `Kind::kUint` and non-negative `Kind::kInt` values.
  ///
  /// @param key Member name to look up.
  /// @return Unsigned 64-bit integer if representable, else `std::nullopt`.
  [[nodiscard]] std::optional<uint64_t> GetUint(std::string_view key) const noexcept;

  /// Returns the floating-point value of object member `key`, or `std::nullopt`.
  ///
  /// Accepts `Kind::kDouble`, `Kind::kInt`, and `Kind::kUint`.
  ///
  /// @param key Member name to look up.
  /// @return Double value if present and numeric, else `std::nullopt`.
  [[nodiscard]] std::optional<double> GetDouble(std::string_view key) const noexcept;

  /// Returns an array of strings from object member `key`, or `std::nullopt`.
  ///
  /// Fails (returns `std::nullopt`) if `key` is absent, is not an array, or
  /// contains any non-string element.
  ///
  /// @param key Member name to look up.
  /// @return Vector of strings if all elements are strings, else `std::nullopt`.
  [[nodiscard]] std::optional<std::vector<std::string>> GetStringArray(std::string_view key) const;

  /// Serializes this value recursively into compact canonical RFC 8259 JSON.
  ///
  /// @return Compact JSON representation (keys sorted lexicographically).
  [[nodiscard]] std::string ToJson() const;
};

/// Parses a single strict RFC 8259 JSON document into a `JsonValue` DOM.
///
/// Rejects trailing non-whitespace tokens, unescaped control characters in
/// strings, leading zeros in numbers, malformed escape sequences, and nesting
/// deeper than `max_depth`.
///
/// @param text Input JSON document bytes (UTF-8).
/// @param max_depth Maximum permitted object/array nesting depth.
/// @return Parsed `JsonValue` on success, or `sv::Error` (`ErrorCode::kInvalidOption`) on failure.
[[nodiscard]] Result<JsonValue> ParseJson(std::string_view text,
                                          uint32_t max_depth = kDefaultMaxJsonDepth);

}  // namespace sv::base
