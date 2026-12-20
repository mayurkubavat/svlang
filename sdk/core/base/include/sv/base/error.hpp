/// @file
/// @brief Zero-Exception Error Handling (`std::expected`) & Spans
///
///
/// All `svlang/c++` core libraries compile with `-fno-exceptions -fno-rtti`:
///   1. Recoverable errors are returned by value via `sv::Result<T>`
///      (`std::expected<T, sv::Error>`).
///   2. Unrecoverable internal invariant bugs fail loudly via `SV_CHECK`.
///   3. Every `Error` maps deterministically to a semantic CLI exit code (`0..5`)
///      and structured machine code (`E_COMPILE`, `E_SIGNAL_NOT_FOUND`, etc.)
///      with fuzzy Levenshtein `DidYouMean` suggestions.

#pragma once

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sv {

/// Semantic CLI exit codes shared across `svlang/c++` and downstream EDA tools.
///
///   0 = pass
///   1 = compile / elaboration / lowering error
///   2 = runtime error, `$fatal`, or SVA assertion failure
///   3 = CLI usage error, bad option, unknown signal, or filesystem I/O error
///   4 = explicitly unsupported LRM construct
///   5 = watchdog / time-limit / resource-cap / internal error
enum class ExitCode : uint8_t {
  kOk = 0,
  kCompile = 1,
  kRuntime = 2,
  kUsage = 3,
  kUnsupported = 4,
  kWatchdog = 5,
  kRuntimeIo = kRuntime,
  kTimeLimit = kWatchdog,
};

/// Machine-readable error category emitted in structured diagnostics.
enum class ErrorCode : uint8_t {
  kIo,
  kInvalidOption,
  kCompile,
  kElaboration,
  kUnsupportedConstruct,
  kSignalNotFound,
  kScopeNotFound,
  kInvalidWidth,
  kMemoryBudgetExceeded,
  kRuntime,
  kTimeLimit,
  kWatchdogTimeout,
  kResourceLimit,
  kCancelled,
  kInternal,
};

/// Returns the stable machine string (e.g. `"E_COMPILE"`) for `code`.
[[nodiscard]] std::string_view ErrorCodeName(ErrorCode code) noexcept;

/// Maps an `ErrorCode` to its canonical CLI `ExitCode`.
[[nodiscard]] ExitCode ErrorCodeToExitCode(ErrorCode code) noexcept;

/// Compact source provenance preserved across lexing, parsing, IR, and downstream tools.
///
/// `file == 0` represents an unknown location. Valid files are 1-based indices.
struct SourceLoc {
  /// Source file path or identifier.
  uint32_t file = 0;
  /// 1-based source line number.
  uint32_t line = 0;
  /// 1-based source column number.
  uint32_t column = 0;
  uint32_t expansion_file = 0;  ///< Optional macro expansion origin file (`0` = none).
  uint32_t expansion_line = 0;  ///< Optional macro expansion origin line (`0` = none).

  /// Unknown.
  [[nodiscard]] static constexpr SourceLoc Unknown() noexcept { return SourceLoc{}; }
  /// Returns `true` when is known.
  [[nodiscard]] constexpr bool IsKnown() const noexcept { return file != 0 && line != 0; }
  /// Returns `true` when has expansion.
  [[nodiscard]] constexpr bool HasExpansion() const noexcept {
    return expansion_file != 0 && expansion_line != 0;
  }

  /// Equality comparison operator.
  constexpr bool operator==(const SourceLoc&) const noexcept = default;
};

/// Structured recoverable error returned inside `sv::Result<T>`.
struct Error {
  /// Structured machine-readable status or diagnostic code.
  ErrorCode code = ErrorCode::kInternal;
  /// Human-readable diagnostic or status message.
  std::string message;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  std::vector<std::string> suggestions;  ///< Optional `did_you_mean` candidates.

  /// Make.
  [[nodiscard]] static Error Make(ErrorCode code, std::string message,
                                  SourceLoc loc = SourceLoc::Unknown()) {
    return Error{.code = code, .message = std::move(message), .loc = loc, .suggestions = {}};
  }

  /// With suggestions.
  [[nodiscard]] Error WithSuggestions(std::vector<std::string> hints) && {
    suggestions = std::move(hints);
    return std::move(*this);
  }

  /// Cli exit code.
  [[nodiscard]] ExitCode CliExitCode() const noexcept { return ErrorCodeToExitCode(code); }
  /// Format.
  [[nodiscard]] std::string Format() const;
};

/// Value-or-Error return type for all fallible `sv` APIs.
template <typename T>
using Result = std::expected<T, Error>;

/// Unit status return type (`Result<void>`).
using Status = std::expected<void, Error>;

/// Returns a succeeded `Status`.
[[nodiscard]] inline Status OkStatus() noexcept {
  return {};
}

/// Computes edit distance and returns up to `max_results` closest matches to `needle`.
[[nodiscard]] std::vector<std::string> DidYouMean(std::string_view needle,
                                                  std::span<const std::string_view> candidates,
                                                  size_t max_results = 3);

namespace detail {
[[noreturn]] void ReportCheckFailure(const char* file, int line, const char* expr,
                                     const char* msg) noexcept;
}  // namespace detail

}  // namespace sv

// Internal macro helpers for unique variable names.
/// Preprocessor macro `SV_CONCAT_IMPL_`.
#define SV_CONCAT_IMPL_(a, b) a##b
/// Preprocessor macro `SV_CONCAT_`.
#define SV_CONCAT_(a, b) SV_CONCAT_IMPL_(a, b)

/// Evaluates `expr` (returning `sv::Result<T>`), early-returns the `Error` on
/// failure, or moves the unwrapped value into `lhs`.
#define SV_ASSIGN_OR_RETURN(lhs, expr)                                        \
  auto SV_CONCAT_(sv_res_, __LINE__) = (expr);                                \
  if (!SV_CONCAT_(sv_res_, __LINE__).has_value()) {                           \
    return std::unexpected(std::move(SV_CONCAT_(sv_res_, __LINE__)).error()); \
  }                                                                           \
  lhs = std::move(*SV_CONCAT_(sv_res_, __LINE__))  // NOLINT(bugprone-macro-parentheses)

/// Evaluates `expr` (returning `sv::Status` or `sv::Result<T>`), propagating any error.
#define SV_RETURN_IF_ERROR(expr)                                               \
  do {                                                                         \
    auto SV_CONCAT_(sv_st_, __LINE__) = (expr);                                \
    if (!SV_CONCAT_(sv_st_, __LINE__).has_value()) {                           \
      return std::unexpected(std::move(SV_CONCAT_(sv_st_, __LINE__)).error()); \
    }                                                                          \
  } while (false)

/// Concise alias for `SV_RETURN_IF_ERROR`.
#define SV_TRY(expr) SV_RETURN_IF_ERROR(expr)

/// Fatal invariant assertion for unrecoverable internal compiler bugs.
#define SV_CHECK(cond, msg)                                               \
  do {                                                                    \
    if (!(cond)) {                                                        \
      ::sv::detail::ReportCheckFailure(__FILE__, __LINE__, #cond, (msg)); \
    }                                                                     \
  } while (false)
