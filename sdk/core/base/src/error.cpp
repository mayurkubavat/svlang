/// @file
/// @brief Zero-exception `sv::Error`, `ErrorCode` metadata, and Levenshtein `DidYouMean`
/// suggestions.
///
/// Invariant: every `ErrorCode` maps to a stable machine string and CLI exit code.

#include "sv/base/error.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace sv {

std::string_view ErrorCodeName(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::kIo:
      return "E_IO";
    case ErrorCode::kInvalidOption:
      return "E_INVALID_OPTION";
    case ErrorCode::kCompile:
      return "E_COMPILE";
    case ErrorCode::kElaboration:
      return "E_ELABORATION";
    case ErrorCode::kUnsupportedConstruct:
      return "E_UNSUPPORTED_CONSTRUCT";
    case ErrorCode::kSignalNotFound:
      return "E_SIGNAL_NOT_FOUND";
    case ErrorCode::kScopeNotFound:
      return "E_SCOPE_NOT_FOUND";
    case ErrorCode::kInvalidWidth:
      return "E_INVALID_WIDTH";
    case ErrorCode::kMemoryBudgetExceeded:
      return "E_MEMORY_BUDGET_EXCEEDED";
    case ErrorCode::kRuntime:
      return "E_RUNTIME";
    case ErrorCode::kTimeLimit:
      return "E_TIME_LIMIT";
    case ErrorCode::kWatchdogTimeout:
      return "E_WATCHDOG_TIMEOUT";
    case ErrorCode::kResourceLimit:
      return "E_RESOURCE_LIMIT";
    case ErrorCode::kCancelled:
      return "E_CANCELLED";
    case ErrorCode::kInternal:
      return "E_INTERNAL";
  }
  return "E_INTERNAL";
}

ExitCode ErrorCodeToExitCode(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::kCompile:
    case ErrorCode::kElaboration:
      return ExitCode::kCompile;
    case ErrorCode::kRuntime:
      return ExitCode::kRuntime;
    case ErrorCode::kIo:
    case ErrorCode::kInvalidOption:
    case ErrorCode::kSignalNotFound:
    case ErrorCode::kScopeNotFound:
    case ErrorCode::kInvalidWidth:
      return ExitCode::kUsage;
    case ErrorCode::kUnsupportedConstruct:
      return ExitCode::kUnsupported;
    case ErrorCode::kMemoryBudgetExceeded:
    case ErrorCode::kTimeLimit:
    case ErrorCode::kWatchdogTimeout:
    case ErrorCode::kResourceLimit:
    case ErrorCode::kCancelled:
    case ErrorCode::kInternal:
      return ExitCode::kWatchdog;
  }
  return ExitCode::kWatchdog;
}

std::string Error::Format() const {
  std::string out;
  const std::string_view name = ErrorCodeName(code);
  out.reserve(name.size() + message.size() + 32);
  out.push_back('[');
  out.append(name);
  out.append("] ");
  out.append(message);
  if (loc.IsKnown()) {
    out.append(" (file#");
    out.append(std::to_string(loc.file));
    out.push_back(':');
    out.append(std::to_string(loc.line));
    out.push_back(':');
    out.append(std::to_string(loc.column));
    out.push_back(')');
  }
  if (!suggestions.empty()) {
    out.append(" (did you mean: ");
    for (size_t i = 0; i < suggestions.size(); ++i) {
      if (i > 0) {
        out.append(", ");
      }
      out.append(suggestions[i]);
    }
    out.append("?)");
  }
  return out;
}

namespace {

size_t LevenshteinDistance(std::string_view a, std::string_view b) {
  const size_t n = a.size();
  const size_t m = b.size();
  if (n == 0) {
    return m;
  }
  if (m == 0) {
    return n;
  }
  std::vector<size_t> prev(m + 1);
  std::vector<size_t> curr(m + 1);
  for (size_t j = 0; j <= m; ++j) {
    prev[j] = j;
  }
  for (size_t i = 1; i <= n; ++i) {
    curr[0] = i;
    const auto ca = static_cast<unsigned char>(a[i - 1]);
    for (size_t j = 1; j <= m; ++j) {
      const auto cb = static_cast<unsigned char>(b[j - 1]);
      const size_t cost = (std::tolower(ca) == std::tolower(cb)) ? 0u : 1u;
      curr[j] = std::min({prev[j] + 1, curr[j - 1] + 1, prev[j - 1] + cost});
    }
    std::swap(prev, curr);
  }
  return prev[m];
}

}  // namespace

namespace detail {

[[noreturn]] void ReportCheckFailure(const char* file, int line, const char* expr,
                                     const char* msg) noexcept {
  std::fputs("SV_CHECK failed at ", stderr);
  std::fputs(file, stderr);
  std::fputc(':', stderr);
  const std::string line_str = std::to_string(line);
  std::fputs(line_str.c_str(), stderr);
  std::fputs(": ", stderr);
  std::fputs(expr, stderr);
  std::fputs(" (", stderr);
  std::fputs(msg, stderr);
  std::fputs(")\n", stderr);
  std::abort();
}

}  // namespace detail

std::vector<std::string> DidYouMean(std::string_view needle,
                                    std::span<const std::string_view> candidates,
                                    size_t max_results) {
  if (needle.empty() || max_results == 0 || candidates.empty()) {
    return {};
  }
  struct Scored {
    size_t dist;
    std::string_view text;
  };
  const size_t max_dist = std::max<size_t>(2, needle.size() / 2);
  std::vector<Scored> scored;
  scored.reserve(candidates.size());
  for (std::string_view cand : candidates) {
    if (cand.empty()) {
      continue;
    }
    const size_t dist = LevenshteinDistance(needle, cand);
    if (dist <= max_dist) {
      scored.push_back(Scored{.dist = dist, .text = cand});
    }
  }
  std::ranges::sort(scored, [](const Scored& lhs, const Scored& rhs) {
    if (lhs.dist != rhs.dist) {
      return lhs.dist < rhs.dist;
    }
    return lhs.text < rhs.text;
  });

  std::vector<std::string> out;
  const size_t take = std::min(max_results, scored.size());
  out.reserve(take);
  for (size_t i = 0; i < take; ++i) {
    out.emplace_back(scored[i].text);
  }
  return out;
}

}  // namespace sv
