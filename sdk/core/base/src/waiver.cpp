/// @file
/// @brief Layer 2 TOML Waiver Parser, Glob Matcher, Waiver Reports, and Layer 3 Inline Scanner.
///
/// Invariant: hard errors (`DiagnosticWaivability::kHardError`) can never be waived or demoted,
/// and `--strict-ieee` blocks waiving or demoting `DiagnosticWaivability::kRelaxableError`
/// and enforces `DiagnosticWaivability::kStrictIeeeWarning` as a non-waivable error.

#include "sv/base/waiver.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <limits>
#include <sstream>
#include <utility>

#include "sv/base/format.hpp"
#include "sv/base/json.hpp"

namespace sv {

namespace {

[[nodiscard]] bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] std::string_view TrimAscii(std::string_view s) noexcept {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1);
  }
  return s;
}

[[nodiscard]] std::string NormalizeSlashPath(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (char c : raw) {
    out.push_back(c == '\\' ? '/' : c);
  }
  while (out.size() > 2 && out.starts_with("./")) {
    out.erase(0, 2);
  }
  return out;
}

[[nodiscard]] std::string_view BasenameOf(std::string_view norm_path) noexcept {
  const size_t pos = norm_path.rfind('/');
  return pos == std::string_view::npos ? norm_path : norm_path.substr(pos + 1u);
}

[[nodiscard]] bool GlobMatchSegments(std::string_view pat, std::string_view str) noexcept {
  // Iterative DP / two-pointer-safe DP table (`(pat.size()+1) x (str.size()+1)` -> linear space).
  const size_t m = pat.size();
  const size_t n = str.size();
  if (n == std::numeric_limits<size_t>::max()) {
    return false;
  }
  // Use a compact two-row DP to guarantee O(M*N) worst-case time without backtracking blowup.
  std::vector<uint8_t> prev(n + 1u, 0u);
  std::vector<uint8_t> curr(n + 1u, 0u);
  if (prev.empty()) {
    return false;
  }
  prev[0] = 1u;

  size_t i = 0;
  while (i < m) {
    std::ranges::fill(curr, 0u);
    if (pat[i] == '*' && i + 1u < m && pat[i + 1u] == '*') {
      // Collapse consecutive `*` runs; treat `**/` as zero-or-more path prefixes.
      size_t next_i = i + 2u;
      while (next_i < m && pat[next_i] == '*') {
        ++next_i;
      }
      const bool has_trailing_slash = (next_i < m && pat[next_i] == '/');
      const bool at_segment_start = (i == 0u || pat[i - 1u] == '/');
      if (has_trailing_slash && at_segment_start) {
        ++next_i;
        // Any position `k` where `prev[k]` is true allows `**/` to match `str[k..j)` whenever
        // `j == k` (zero dirs) or `str[j - 1] == '/'` (one or more dirs ending at `/`).
        bool seen_prev = false;
        for (size_t j = 0; j <= n; ++j) {
          if (prev[j] != 0u) {
            seen_prev = true;
            curr[j] = 1u;
          }
          if (seen_prev && j > 0 && str[j - 1u] == '/') {
            curr[j] = 1u;
          }
        }
      } else {
        // Bare `**` (or mid-segment `a**/`) matches any sequence of 0+ characters including `/`;
        // any trailing `/` stays literal and is matched on the next iteration.
        bool seen_prev = false;
        for (size_t j = 0; j <= n; ++j) {
          if (prev[j] != 0u) {
            seen_prev = true;
          }
          if (seen_prev) {
            curr[j] = 1u;
          }
        }
      }
      i = next_i;
    } else if (pat[i] == '*') {
      // Single `*` matches 0+ non-`/` characters.
      for (size_t j = 0; j <= n; ++j) {
        if (prev[j] != 0u) {
          curr[j] = 1u;
        }
        if (j > 0 && curr[j - 1u] != 0u && str[j - 1u] != '/') {
          curr[j] = 1u;
        }
      }
      ++i;
    } else if (pat[i] == '?') {
      // `?` matches any single non-`/` character.
      for (size_t j = 1; j <= n; ++j) {
        if (prev[j - 1u] != 0u && str[j - 1u] != '/') {
          curr[j] = 1u;
        }
      }
      ++i;
    } else {
      const char pch = pat[i];
      for (size_t j = 1; j <= n; ++j) {
        if (prev[j - 1u] != 0u && str[j - 1u] == pch) {
          curr[j] = 1u;
        }
      }
      ++i;
    }
    prev.swap(curr);
  }
  return prev[n] != 0u;
}

[[nodiscard]] bool PathMatchesInlineEntry(std::string_view entry_norm,
                                          std::string_view diag_norm) noexcept {
  if (entry_norm.empty() || diag_norm.empty()) {
    return false;
  }
  if (entry_norm == diag_norm) {
    return true;
  }
  if (diag_norm.size() > entry_norm.size() && diag_norm.ends_with(entry_norm) &&
      diag_norm[diag_norm.size() - entry_norm.size() - 1u] == '/') {
    return true;
  }
  if (entry_norm.size() > diag_norm.size() && entry_norm.ends_with(diag_norm) &&
      entry_norm[entry_norm.size() - diag_norm.size() - 1u] == '/') {
    return true;
  }
  return false;
}

[[nodiscard]] bool ParseUint32Strict(std::string_view s, uint32_t& out) noexcept {
  if (s.empty()) {
    return false;
  }
  uint32_t val = 0;
  const char* const begin = s.data();
  const char* const end = s.data() + s.size();
  const auto [ptr, ec] = std::from_chars(begin, end, val);
  if (ec != std::errc{} || ptr != end) {
    return false;
  }
  out = val;
  return true;
}

[[nodiscard]] Result<std::string> ParseTomlStringValue(std::string_view raw,
                                                       std::string_view source_path,
                                                       uint32_t line_no) {
  const std::string_view v = TrimAscii(raw);
  if (v.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    sv::Format("{}:{}: missing value in waiver rule", source_path, line_no)));
  }
  if (v.front() == '"') {
    std::string out;
    bool closed = false;
    size_t i = 1;
    while (i < v.size()) {
      const char ch = v[i];
      if (ch == '\\') {
        if (i + 1u >= v.size()) {
          return std::unexpected(Error::Make(
              ErrorCode::kInvalidOption,
              sv::Format("{}:{}: unterminated escape sequence in string", source_path, line_no)));
        }
        const char next = v[i + 1u];
        switch (next) {
          case '"':
            out.push_back('"');
            break;
          case '\\':
            out.push_back('\\');
            break;
          case 'n':
            out.push_back('\n');
            break;
          case 't':
            out.push_back('\t');
            break;
          case 'r':
            out.push_back('\r');
            break;
          default:
            return std::unexpected(Error::Make(
                ErrorCode::kInvalidOption, sv::Format("{}:{}: unsupported escape '\\{}' in string",
                                                      source_path, line_no, next)));
        }
        i += 2u;
        continue;
      }
      if (ch == '"') {
        closed = true;
        ++i;
        break;
      }
      out.push_back(ch);
      ++i;
    }
    if (!closed) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption,
                      sv::Format("{}:{}: unterminated string literal", source_path, line_no)));
    }
    const std::string_view tail = TrimAscii(v.substr(i));
    if (!tail.empty() && tail.front() != '#') {
      return std::unexpected(Error::Make(
          ErrorCode::kInvalidOption,
          sv::Format("{}:{}: unexpected trailing tokens after string", source_path, line_no)));
    }
    return out;
  }
  if (v.front() == '\'') {
    const size_t close = v.find('\'', 1u);
    if (close == std::string_view::npos) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption,
                      sv::Format("{}:{}: unterminated literal string", source_path, line_no)));
    }
    const std::string_view tail = TrimAscii(v.substr(close + 1u));
    if (!tail.empty() && tail.front() != '#') {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption,
                      sv::Format("{}:{}: unexpected trailing tokens after literal string",
                                 source_path, line_no)));
    }
    return std::string(v.substr(1u, close - 1u));
  }
  return std::unexpected(
      Error::Make(ErrorCode::kInvalidOption,
                  sv::Format("{}:{}: expected quoted string value", source_path, line_no)));
}

[[nodiscard]] Status ParseLinesSpec(std::string_view raw, uint32_t& start_out, uint32_t& end_out,
                                    std::string_view source_path, uint32_t line_no) {
  std::string spec_buf;
  const std::string_view trimmed = TrimAscii(raw);
  if (!trimmed.empty() && (trimmed.front() == '"' || trimmed.front() == '\'')) {
    SV_ASSIGN_OR_RETURN(spec_buf, ParseTomlStringValue(trimmed, source_path, line_no));
  } else {
    // Allow bare unsigned integer (with optional trailing `# comment`).
    size_t comment_pos = trimmed.find('#');
    spec_buf = std::string(TrimAscii(trimmed.substr(0, comment_pos)));
  }

  const std::string_view spec = TrimAscii(spec_buf);
  const size_t dash = spec.find('-');
  if (dash == std::string_view::npos) {
    uint32_t single = 0;
    if (!ParseUint32Strict(spec, single) || single == 0u) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption,
                      sv::Format("{}:{}: invalid lines specifier '{}' (expected \"N\" or \"A-B\")",
                                 source_path, line_no, spec)));
    }
    start_out = single;
    end_out = single;
    return OkStatus();
  }

  uint32_t lo = 0;
  uint32_t hi = 0;
  if (!ParseUint32Strict(TrimAscii(spec.substr(0, dash)), lo) ||
      !ParseUint32Strict(TrimAscii(spec.substr(dash + 1u)), hi) || lo == 0u || hi < lo) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        sv::Format("{}:{}: invalid line range '{}' (expected positive \"A-B\" with A <= B)",
                   source_path, line_no, spec)));
  }
  start_out = lo;
  end_out = hi;
  return OkStatus();
}

[[nodiscard]] Status ValidateWaiverRule(const WaiverRule& rule) {
  if (rule.target.empty()) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        sv::Format("{}:{}: [[waiver]] block requires one of 'code', 'slug', 'group', or 'target'",
                   rule.source_path, rule.source_line)));
  }
  if (!IsKnownDiagnosticTarget(rule.target)) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption, sv::Format("{}:{}: unknown diagnostic target '{}'",
                                              rule.source_path, rule.source_line, rule.target)));
  }
  if ((rule.action == WaiverAction::kWaive || rule.action == WaiverAction::kWarn) &&
      TargetMatchesOnlyHardError(rule.target)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    sv::Format("{}:{}: hard error target '{}' cannot be waived or demoted",
                               rule.source_path, rule.source_line, rule.target)));
  }
  return OkStatus();
}

void AppendJsonKey(std::string& out, std::string_view key, bool& first) {
  if (!first) {
    out.push_back(',');
  }
  first = false;
  sv::base::AppendEscapedJson(out, key);
  out.push_back(':');
}

void AppendJsonStr(std::string& out, std::string_view key, std::string_view val, bool& first) {
  AppendJsonKey(out, key, first);
  sv::base::AppendEscapedJson(out, val);
}

void AppendJsonUint(std::string& out, std::string_view key, uint64_t val, bool& first) {
  AppendJsonKey(out, key, first);
  out.append(std::to_string(val));
}

struct OpenOffRange {
  uint32_t start_line = 0;
  std::vector<std::string> targets;
  std::string message_contains;
};

void ParsePragmaTargetsAndMessage(std::string_view rest, std::vector<std::string>& targets_out,
                                  std::string& msg_out) {
  size_t i = 0;
  const size_t n = rest.size();
  while (i < n) {
    while (i < n && (std::isspace(static_cast<unsigned char>(rest[i])) != 0 || rest[i] == ',')) {
      ++i;
    }
    if (i >= n) {
      break;
    }
    if (rest[i] == '"') {
      ++i;
      std::string msg;
      while (i < n) {
        if (rest[i] == '\\' && i + 1u < n && (rest[i + 1u] == '"' || rest[i + 1u] == '\\')) {
          msg.push_back(rest[i + 1u]);
          i += 2u;
          continue;
        }
        if (rest[i] == '"') {
          ++i;
          break;
        }
        msg.push_back(rest[i]);
        ++i;
      }
      msg_out = std::move(msg);
      break;
    }
    const size_t start = i;
    while (i < n && std::isspace(static_cast<unsigned char>(rest[i])) == 0 && rest[i] != ',' &&
           rest[i] != '"') {
      ++i;
    }
    if (i > start) {
      const std::string_view tok = rest.substr(start, i - start);
      if (!IsKnownDiagnosticTarget(tok)) {
        break;
      }
      targets_out.emplace_back(tok);
    }
  }
}

[[nodiscard]] bool OnTargetClosesOffTarget(std::string_view off_target,
                                           std::string_view on_target) noexcept {
  if (EqualsIgnoreCase(on_target, "all") || EqualsIgnoreCase(off_target, on_target)) {
    return true;
  }
  bool off_matched_any = false;
  for (DiagnosticCode code : AllDiagnosticCodes()) {
    if (DiagnosticMatchesTarget(code, off_target)) {
      off_matched_any = true;
      if (!DiagnosticMatchesTarget(code, on_target)) {
        return false;
      }
    }
  }
  return off_matched_any;
}

void ProcessPragmaComment(std::string_view comment_body, uint32_t line_no,
                          const std::string& norm_file, std::vector<OpenOffRange>& open_ranges,
                          InlineWaiverTable& out) {
  const std::string_view trimmed = TrimAscii(comment_body);
  constexpr std::string_view kPrefix = "svlang:";
  if (!trimmed.starts_with(kPrefix)) {
    return;
  }
  const std::string_view after_prefix = trimmed.substr(kPrefix.size());
  size_t verb_end = 0;
  while (verb_end < after_prefix.size() &&
         std::isspace(static_cast<unsigned char>(after_prefix[verb_end])) == 0) {
    ++verb_end;
  }
  const std::string_view verb = after_prefix.substr(0, verb_end);
  const std::string_view rest = after_prefix.substr(verb_end);

  std::vector<std::string> targets;
  std::string msg_substr;
  ParsePragmaTargetsAndMessage(rest, targets, msg_substr);

  if (verb == "waive") {
    if (!targets.empty()) {
      out.AddEntry(InlineWaiverEntry{
          .file_path = norm_file,
          .start_line = line_no,
          .end_line = line_no,
          .targets = std::move(targets),
          .message_contains = std::move(msg_substr),
      });
    }
  } else if (verb == "waive-next-line") {
    if (!targets.empty()) {
      out.AddEntry(InlineWaiverEntry{
          .file_path = norm_file,
          .start_line = line_no + 1u,
          .end_line = line_no + 1u,
          .targets = std::move(targets),
          .message_contains = std::move(msg_substr),
      });
    }
  } else if (verb == "off") {
    if (!targets.empty()) {
      open_ranges.push_back(OpenOffRange{
          .start_line = line_no,
          .targets = std::move(targets),
          .message_contains = std::move(msg_substr),
      });
    }
  } else if (verb == "on") {
    if (targets.empty()) {
      for (OpenOffRange& r : open_ranges) {
        out.AddEntry(InlineWaiverEntry{
            .file_path = norm_file,
            .start_line = r.start_line,
            .end_line = line_no,
            .targets = std::move(r.targets),
            .message_contains = std::move(r.message_contains),
        });
      }
      open_ranges.clear();
    } else {
      std::vector<OpenOffRange> remaining;
      for (OpenOffRange& r : open_ranges) {
        std::vector<std::string> closed_targets;
        std::vector<std::string> still_open;
        for (const std::string& rt : r.targets) {
          bool matched = false;
          for (const std::string& on_t : targets) {
            if (OnTargetClosesOffTarget(rt, on_t)) {
              matched = true;
              break;
            }
          }
          if (matched) {
            closed_targets.push_back(rt);
          } else {
            still_open.push_back(rt);
          }
        }
        if (!closed_targets.empty()) {
          out.AddEntry(InlineWaiverEntry{
              .file_path = norm_file,
              .start_line = r.start_line,
              .end_line = line_no,
              .targets = std::move(closed_targets),
              .message_contains = r.message_contains,
          });
        }
        if (!still_open.empty()) {
          r.targets = std::move(still_open);
          remaining.push_back(std::move(r));
        }
      }
      open_ranges = std::move(remaining);
    }
  }
}

}  // namespace

std::string_view WaiverActionName(WaiverAction action) noexcept {
  switch (action) {
    case WaiverAction::kWaive:
      return "waive";
    case WaiverAction::kWarn:
      return "warn";
    case WaiverAction::kError:
      return "error";
  }
  return "waive";
}

void WaiverSet::AddRule(WaiverRule rule) {
  rules_.push_back(std::move(rule));
}

void WaiverSet::AppendFrom(const WaiverSet& other) {
  rules_.reserve(rules_.size() + other.rules_.size());
  for (const WaiverRule& r : other.rules_) {
    rules_.push_back(r);
  }
}

bool GlobMatchPath(std::string_view pattern, std::string_view path) noexcept {
  if (pattern.empty()) {
    return true;
  }
  if (path.empty()) {
    return false;
  }
  const std::string norm_pat = NormalizeSlashPath(pattern);
  const std::string norm_path = NormalizeSlashPath(path);

  if (norm_pat.find('/') == std::string::npos) {
    return GlobMatchSegments(norm_pat, norm_path) ||
           GlobMatchSegments(norm_pat, BasenameOf(norm_path));
  }
  if (GlobMatchSegments(norm_pat, norm_path)) {
    return true;
  }
  // If pattern is relative, allow matching at any directory suffix boundary of `norm_path`.
  if (!norm_pat.starts_with('/')) {
    size_t pos = norm_path.find('/');
    while (pos != std::string::npos) {
      if (GlobMatchSegments(norm_pat, std::string_view(norm_path).substr(pos + 1u))) {
        return true;
      }
      pos = norm_path.find('/', pos + 1u);
    }
  }
  return false;
}

std::optional<WaiverAction> WaiverSet::Match(const Diagnostic& diag, bool strict_ieee,
                                             size_t* matched_rule_idx) const noexcept {
  return Match(diag, diag.span.file_path, strict_ieee, matched_rule_idx);
}

std::optional<WaiverAction> WaiverSet::Match(const Diagnostic& diag,
                                             std::string_view resolved_file_path, bool strict_ieee,
                                             size_t* matched_rule_idx) const noexcept {
  if (rules_.empty() || diag.severity == DiagnosticSeverity::kNote) {
    return std::nullopt;
  }
  const DiagnosticWaivability waiv = DiagnosticCodeWaivability(diag.code);
  if (diag.severity == DiagnosticSeverity::kError && !diag.promoted_from_warning &&
      waiv == DiagnosticWaivability::kHardError) {
    return std::nullopt;
  }
  if ((waiv == DiagnosticWaivability::kRelaxableError ||
       waiv == DiagnosticWaivability::kStrictIeeeWarning) &&
      strict_ieee) {
    return std::nullopt;
  }

  std::optional<WaiverAction> best_action;
  size_t best_idx = 0;

  for (size_t i = 0; i < rules_.size(); ++i) {
    const WaiverRule& rule = rules_[i];
    if (!DiagnosticMatchesTarget(diag.code, rule.target)) {
      continue;
    }
    if (!rule.file_glob.empty() && !GlobMatchPath(rule.file_glob, resolved_file_path)) {
      continue;
    }
    if (rule.start_line > 0u) {
      if (diag.span.line < rule.start_line || diag.span.line > rule.end_line) {
        continue;
      }
    }
    if (!rule.message_contains.empty() &&
        diag.message.find(rule.message_contains) == std::string::npos) {
      continue;
    }
    best_action = rule.action;
    best_idx = i;
  }

  if (best_action.has_value() && matched_rule_idx != nullptr) {
    *matched_rule_idx = best_idx;
  }
  return best_action;
}

Result<WaiverSet> ParseWaiverToml(std::string_view toml_text, std::string_view source_path) {
  WaiverSet out;
  std::optional<WaiverRule> current;
  struct SeenKeys {
    bool action = false;
    bool file = false;
    bool lines = false;
    bool message = false;
    bool reason = false;
    bool owner = false;
  };
  SeenKeys seen;

  auto flush_current = [&]() -> Status {
    if (!current.has_value()) {
      return OkStatus();
    }
    SV_RETURN_IF_ERROR(ValidateWaiverRule(*current));
    out.AddRule(std::move(*current));
    current.reset();
    seen = SeenKeys{};
    return OkStatus();
  };

  size_t pos = 0;
  uint32_t line_no = 0;
  while (pos <= toml_text.size()) {
    ++line_no;
    const size_t nl = toml_text.find('\n', pos);
    const std::string_view raw_line =
        (nl == std::string_view::npos) ? toml_text.substr(pos) : toml_text.substr(pos, nl - pos);
    const std::string_view line = TrimAscii(raw_line);

    if (!line.empty() && line.front() != '#') {
      if (line.front() == '[') {
        // Table header: only `[[waiver]]` is supported.
        const size_t comment_pos = line.find('#');
        const std::string_view header = TrimAscii(line.substr(0, comment_pos));
        if (header != "[[waiver]]") {
          return std::unexpected(
              Error::Make(ErrorCode::kInvalidOption,
                          sv::Format("{}:{}: unsupported TOML header '{}' (expected [[waiver]])",
                                     source_path, line_no, header)));
        }
        SV_RETURN_IF_ERROR(flush_current());
        current = WaiverRule{
            .source_line = line_no,
            .source_path = std::string(source_path),
        };
      } else {
        if (!current.has_value()) {
          return std::unexpected(
              Error::Make(ErrorCode::kInvalidOption,
                          sv::Format("{}:{}: key-value pair outside [[waiver]] section",
                                     source_path, line_no)));
        }
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
          return std::unexpected(
              Error::Make(ErrorCode::kInvalidOption,
                          sv::Format("{}:{}: expected 'key = value' in [[waiver]] section",
                                     source_path, line_no)));
        }
        const std::string_view key = TrimAscii(line.substr(0, eq));
        const std::string_view val_raw = TrimAscii(line.substr(eq + 1u));

        auto reject_duplicate = [&](bool& flag) -> Status {
          if (flag) {
            return std::unexpected(
                Error::Make(ErrorCode::kInvalidOption,
                            sv::Format("{}:{}: duplicate key '{}' in [[waiver]] block", source_path,
                                       line_no, key)));
          }
          flag = true;
          return OkStatus();
        };

        if (key == "code" || key == "slug" || key == "group" || key == "target") {
          SV_ASSIGN_OR_RETURN(std::string target_val,
                              ParseTomlStringValue(val_raw, source_path, line_no));
          if (!current->target.empty()) {
            return std::unexpected(
                Error::Make(ErrorCode::kInvalidOption,
                            sv::Format("{}:{}: duplicate target specifier '{}' in [[waiver]] block",
                                       source_path, line_no, key)));
          }
          current->target = std::move(target_val);
        } else if (key == "action") {
          SV_RETURN_IF_ERROR(reject_duplicate(seen.action));
          SV_ASSIGN_OR_RETURN(std::string act_val,
                              ParseTomlStringValue(val_raw, source_path, line_no));
          if (EqualsIgnoreCase(act_val, "waive")) {
            current->action = WaiverAction::kWaive;
          } else if (EqualsIgnoreCase(act_val, "warn")) {
            current->action = WaiverAction::kWarn;
          } else if (EqualsIgnoreCase(act_val, "error")) {
            current->action = WaiverAction::kError;
          } else {
            return std::unexpected(Error::Make(
                ErrorCode::kInvalidOption,
                sv::Format("{}:{}: unknown waiver action '{}' (expected waive|warn|error)",
                           source_path, line_no, act_val)));
          }
        } else if (key == "file") {
          SV_RETURN_IF_ERROR(reject_duplicate(seen.file));
          SV_ASSIGN_OR_RETURN(current->file_glob,
                              ParseTomlStringValue(val_raw, source_path, line_no));
        } else if (key == "lines") {
          SV_RETURN_IF_ERROR(reject_duplicate(seen.lines));
          SV_RETURN_IF_ERROR(ParseLinesSpec(val_raw, current->start_line, current->end_line,
                                            source_path, line_no));
        } else if (key == "message") {
          SV_RETURN_IF_ERROR(reject_duplicate(seen.message));
          SV_ASSIGN_OR_RETURN(current->message_contains,
                              ParseTomlStringValue(val_raw, source_path, line_no));
        } else if (key == "reason") {
          SV_RETURN_IF_ERROR(reject_duplicate(seen.reason));
          SV_ASSIGN_OR_RETURN(current->reason, ParseTomlStringValue(val_raw, source_path, line_no));
        } else if (key == "owner") {
          SV_RETURN_IF_ERROR(reject_duplicate(seen.owner));
          SV_ASSIGN_OR_RETURN(current->owner, ParseTomlStringValue(val_raw, source_path, line_no));
        } else {
          return std::unexpected(Error::Make(
              ErrorCode::kInvalidOption, sv::Format("{}:{}: unknown key '{}' in [[waiver]] block",
                                                    source_path, line_no, key)));
        }
      }
    }

    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1u;
  }

  SV_RETURN_IF_ERROR(flush_current());
  return out;
}

Result<WaiverSet> LoadWaiverFile(const std::filesystem::path& path) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("failed to open waiver file '{}'", path.string())));
  }
  std::ostringstream ss;
  ss << ifs.rdbuf();
  return ParseWaiverToml(ss.str(), path.string());
}

std::string FormatWaiverReportHuman(const WaiverSet& waivers, std::span<const size_t> hit_counts) {
  const auto& rules = waivers.Rules();
  size_t matched_rules = 0;
  size_t total_hits = 0;
  for (size_t i = 0; i < rules.size(); ++i) {
    const size_t hits = (i < hit_counts.size()) ? hit_counts[i] : 0u;
    if (hits > 0u) {
      ++matched_rules;
      total_hits += hits;
    }
  }
  const size_t unused_rules = rules.size() - matched_rules;

  std::string out;
  out.append(sv::Format("Waiver report: {} rules ({} matched, {} unused, {} total hits)\n",
                        rules.size(), matched_rules, unused_rules, total_hits));
  for (size_t i = 0; i < rules.size(); ++i) {
    const WaiverRule& r = rules[i];
    const size_t hits = (i < hit_counts.size()) ? hit_counts[i] : 0u;
    out.append(sv::Format("  [{}:{}] {} target={} action={} hits={}", r.source_path, r.source_line,
                          hits == 0u ? "UNUSED" : "MATCHED", r.target, WaiverActionName(r.action),
                          hits));
    if (!r.owner.empty()) {
      out.append(sv::Format(" owner={}", r.owner));
    }
    if (!r.reason.empty()) {
      out.append(sv::Format(" reason=\"{}\"", r.reason));
    }
    out.push_back('\n');
  }
  return out;
}

std::string FormatWaiverReportJson(const WaiverSet& waivers, std::span<const size_t> hit_counts) {
  const auto& rules = waivers.Rules();
  size_t matched_rules = 0;
  size_t total_hits = 0;
  for (size_t i = 0; i < rules.size(); ++i) {
    const size_t hits = (i < hit_counts.size()) ? hit_counts[i] : 0u;
    if (hits > 0u) {
      ++matched_rules;
      total_hits += hits;
    }
  }
  const size_t unused_rules = rules.size() - matched_rules;

  std::string out;
  out.reserve(256u + rules.size() * 160u);
  out.push_back('{');
  bool root_first = true;
  AppendJsonStr(out, "schema", "sv.waiver_report/1", root_first);
  AppendJsonUint(out, "total_rules", rules.size(), root_first);
  AppendJsonUint(out, "matched_rules", matched_rules, root_first);
  AppendJsonUint(out, "unused_rules", unused_rules, root_first);
  AppendJsonUint(out, "total_hits", total_hits, root_first);

  AppendJsonKey(out, "rules", root_first);
  out.push_back('[');
  for (size_t i = 0; i < rules.size(); ++i) {
    if (i > 0u) {
      out.push_back(',');
    }
    const WaiverRule& r = rules[i];
    const size_t hits = (i < hit_counts.size()) ? hit_counts[i] : 0u;
    out.push_back('{');
    bool rf = true;
    AppendJsonStr(out, "source_path", r.source_path, rf);
    AppendJsonUint(out, "source_line", r.source_line, rf);
    AppendJsonStr(out, "target", r.target, rf);
    AppendJsonStr(out, "action", WaiverActionName(r.action), rf);
    AppendJsonUint(out, "hits", hits, rf);
    AppendJsonKey(out, "unused", rf);
    out.append(hits == 0u ? "true" : "false");
    if (!r.file_glob.empty()) {
      AppendJsonStr(out, "file", r.file_glob, rf);
    }
    if (!r.reason.empty()) {
      AppendJsonStr(out, "reason", r.reason, rf);
    }
    if (!r.owner.empty()) {
      AppendJsonStr(out, "owner", r.owner, rf);
    }
    out.push_back('}');
  }
  out.append("]}");
  return out;
}

void InlineWaiverTable::AddEntry(InlineWaiverEntry entry) {
  entry.file_path = NormalizeSlashPath(entry.file_path);
  entries_.push_back(std::move(entry));
}

bool InlineWaiverTable::IsWaived(const Diagnostic& diag, bool strict_ieee) const noexcept {
  return IsWaived(diag, diag.span.file_path, strict_ieee);
}

bool InlineWaiverTable::IsWaived(const Diagnostic& diag, std::string_view resolved_file_path,
                                 bool strict_ieee) const noexcept {
  if (entries_.empty() || diag.severity == DiagnosticSeverity::kNote || diag.span.line == 0u) {
    return false;
  }
  const DiagnosticWaivability waiv = DiagnosticCodeWaivability(diag.code);
  if (diag.severity == DiagnosticSeverity::kError && !diag.promoted_from_warning &&
      waiv == DiagnosticWaivability::kHardError) {
    return false;
  }
  if ((waiv == DiagnosticWaivability::kRelaxableError ||
       waiv == DiagnosticWaivability::kStrictIeeeWarning) &&
      strict_ieee) {
    return false;
  }

  const std::string diag_norm = NormalizeSlashPath(resolved_file_path);
  if (diag_norm.empty()) {
    return false;
  }

  for (const InlineWaiverEntry& e : entries_) {
    if (diag.span.line < e.start_line || diag.span.line > e.end_line) {
      continue;
    }
    if (!PathMatchesInlineEntry(e.file_path, diag_norm)) {
      continue;
    }
    if (!e.message_contains.empty() && diag.message.find(e.message_contains) == std::string::npos) {
      continue;
    }
    for (const std::string& target : e.targets) {
      if (DiagnosticMatchesTarget(diag.code, target)) {
        return true;
      }
    }
  }
  return false;
}

void ScanInlineWaivers(std::string_view file_path, std::string_view source_text,
                       InlineWaiverTable& out) {
  // Fast-path O(N) skip with zero allocations when no `svlang:` marker appears.
  if (source_text.find("svlang:") == std::string_view::npos) {
    return;
  }

  const std::string norm_file = NormalizeSlashPath(file_path);
  std::vector<OpenOffRange> open_ranges;

  uint32_t line = 1u;
  bool in_string = false;
  size_t i = 0;
  const size_t n = source_text.size();

  while (i < n) {
    const char ch = source_text[i];
    if (in_string) {
      if (ch == '\\' && i + 1u < n) {
        if (source_text[i + 1u] == '\n') {
          ++line;
        }
        i += 2u;
        continue;
      }
      if (ch == '"') {
        in_string = false;
      } else if (ch == '\n') {
        in_string = false;
        ++line;
      }
      ++i;
      continue;
    }

    if (ch == '"') {
      in_string = true;
      ++i;
      continue;
    }

    if (ch == '/' && i + 1u < n && source_text[i + 1u] == '/') {
      const size_t body_start = i + 2u;
      i += 2u;
      while (i < n && source_text[i] != '\n') {
        ++i;
      }
      size_t body_end = i;
      if (body_end > body_start && source_text[body_end - 1u] == '\r') {
        --body_end;
      }
      ProcessPragmaComment(source_text.substr(body_start, body_end - body_start), line, norm_file,
                           open_ranges, out);
      if (i < n && source_text[i] == '\n') {
        ++line;
        ++i;
      }
      continue;
    }

    if (ch == '/' && i + 1u < n && source_text[i + 1u] == '*') {
      const uint32_t start_line = line;
      const size_t body_start = i + 2u;
      i += 2u;
      size_t body_end = n;
      bool closed = false;
      while (i < n) {
        if (source_text[i] == '*' && i + 1u < n && source_text[i + 1u] == '/') {
          body_end = i;
          i += 2u;
          closed = true;
          break;
        }
        if (source_text[i] == '\n') {
          ++line;
        }
        ++i;
      }
      if (closed && line == start_line && body_end >= body_start) {
        ProcessPragmaComment(source_text.substr(body_start, body_end - body_start), start_line,
                             norm_file, open_ranges, out);
      }
      continue;
    }

    if (ch == '\n') {
      ++line;
    }
    ++i;
  }

  for (OpenOffRange& r : open_ranges) {
    out.AddEntry(InlineWaiverEntry{
        .file_path = norm_file,
        .start_line = r.start_line,
        .end_line = std::numeric_limits<uint32_t>::max(),
        .targets = std::move(r.targets),
        .message_contains = std::move(r.message_contains),
    });
  }
}

}  // namespace sv
