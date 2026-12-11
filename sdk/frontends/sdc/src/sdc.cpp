#include "sv/ir_sdc/sdc.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "sv/base/format.hpp"
#include "sv/spine/canonical_path.hpp"
#include "sv/spine/overlay.hpp"

namespace sv::ir_sdc {

namespace {

struct LogicalCommand {
  uint32_t line = 1;
  std::string text;
};

std::string_view TrimAscii(std::string_view s) noexcept {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1);
  }
  return s;
}

std::string EscapeJsonString(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  out.push_back('"');
  for (const char ch : s) {
    const auto u = static_cast<unsigned char>(ch);
    switch (ch) {
      case '"':
        out.append("\\\"");
        break;
      case '\\':
        out.append("\\\\");
        break;
      case '\b':
        out.append("\\b");
        break;
      case '\f':
        out.append("\\f");
        break;
      case '\n':
        out.append("\\n");
        break;
      case '\r':
        out.append("\\r");
        break;
      case '\t':
        out.append("\\t");
        break;
      default:
        if (u < 0x20u) {
          out.append("\\u00");
          out.append(sv::FormatHex2(u));
        } else {
          out.push_back(ch);
        }
        break;
    }
  }
  out.push_back('"');
  return out;
}

std::string FormatDoubleJson(double v) {
  if (!std::isfinite(v)) {
    return "null";
  }
  std::array<char, 64> buf{};
  const int written = std::snprintf(buf.data(), buf.size(), "%.17g", v);
  if (written > 0 && static_cast<size_t>(written) < buf.size()) {
    return {buf.data(), static_cast<size_t>(written)};
  }
  return "0";
}

std::optional<double> ParseDoubleExact(std::string_view sv_text) {
  const std::string_view trimmed = TrimAscii(sv_text);
  if (trimmed.empty()) {
    return std::nullopt;
  }
  const std::string owned(trimmed);
  char* end_ptr = nullptr;
  const double value = std::strtod(owned.c_str(), &end_ptr);
  if (end_ptr == owned.c_str() || end_ptr != owned.c_str() + owned.size()) {
    return std::nullopt;
  }
  if (!std::isfinite(value)) {
    return std::nullopt;
  }
  return value;
}

std::optional<uint32_t> ParseUint32Exact(std::string_view sv_text) {
  const std::string_view trimmed = TrimAscii(sv_text);
  if (trimmed.empty()) {
    return std::nullopt;
  }
  uint32_t val = 0;
  const char* begin = trimmed.data();
  const char* end = begin + trimmed.size();
  const auto res = std::from_chars(begin, end, val, 10);
  if (res.ec != std::errc{} || res.ptr != end) {
    return std::nullopt;
  }
  return val;
}

// Splits SDC source into logical commands, joining backslash-newline continuations,
// stripping `#` comments, and respecting `{...}`, `[...]`, and `"..."` nesting.
Result<std::vector<LogicalCommand>> SplitCommands(std::string_view source) {
  std::vector<LogicalCommand> commands;
  std::string current;
  uint32_t line = 1;
  uint32_t cmd_start_line = 1;
  int brace_depth = 0;
  int bracket_depth = 0;
  bool in_quotes = false;
  bool at_cmd_start = true;

  auto flush = [&]() {
    const std::string_view trimmed = TrimAscii(current);
    if (!trimmed.empty()) {
      commands.push_back(LogicalCommand{
          .line = cmd_start_line,
          .text = std::string(trimmed),
      });
    }
    current.clear();
    at_cmd_start = true;
  };

  size_t i = 0;
  while (i < source.size()) {
    const char c = source[i];

    // Backslash-newline line continuation (outside single-line comment).
    if (c == '\\') {
      if (i + 1 < source.size() && source[i + 1] == '\n') {
        current.push_back(' ');
        i += 2;
        ++line;
        continue;
      }
      if (i + 2 < source.size() && source[i + 1] == '\r' && source[i + 2] == '\n') {
        current.push_back(' ');
        i += 3;
        ++line;
        continue;
      }
      if (in_quotes && i + 1 < source.size()) {
        current.push_back(c);
        current.push_back(source[i + 1]);
        i += 2;
        continue;
      }
    }

    if (in_quotes) {
      if (c == '\n') {
        ++line;
      } else if (c == '"') {
        in_quotes = false;
      }
      current.push_back(c);
      ++i;
      continue;
    }

    if (brace_depth == 0 && bracket_depth == 0) {
      if (c == '#' && (at_cmd_start || current.empty() ||
                       std::isspace(static_cast<unsigned char>(current.back())) != 0)) {
        while (i < source.size() && source[i] != '\n') {
          ++i;
        }
        continue;
      }
      if (c == '\n') {
        flush();
        ++line;
        ++i;
        continue;
      }
      if (c == ';') {
        flush();
        ++i;
        continue;
      }
    }

    if (at_cmd_start && std::isspace(static_cast<unsigned char>(c)) == 0) {
      cmd_start_line = line;
      at_cmd_start = false;
    }

    if (c == '\n') {
      ++line;
      current.push_back(' ');
      ++i;
      continue;
    }
    if (c == '\r') {
      ++i;
      continue;
    }

    if (c == '"' && brace_depth == 0) {
      in_quotes = true;
    } else if (c == '{') {
      ++brace_depth;
    } else if (c == '}') {
      if (brace_depth == 0) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, sv::Format("SDC line {}: unmatched closing '}}'", line)));
      }
      --brace_depth;
    } else if (c == '[' && brace_depth == 0) {
      ++bracket_depth;
    } else if (c == ']' && brace_depth == 0) {
      if (bracket_depth == 0) {
        return std::unexpected(Error::Make(ErrorCode::kCompile,
                                           sv::Format("SDC line {}: unmatched closing ']'", line)));
      }
      --bracket_depth;
    }

    current.push_back(c);
    ++i;
  }

  if (in_quotes) {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile,
                    sv::Format("SDC line {}: unterminated string literal", cmd_start_line)));
  }
  if (brace_depth != 0) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile, sv::Format("SDC line {}: unterminated '{{' group", cmd_start_line)));
  }
  if (bracket_depth != 0) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        sv::Format("SDC line {}: unterminated '[' command substitution", cmd_start_line)));
  }

  flush();
  return commands;
}

// Tokenizes a single logical SDC command, keeping `[...]` command substitutions intact
// and stripping outer `{...}` / `"..."` delimiters while preserving inner text.
Result<std::vector<std::string>> TokenizeCommand(std::string_view cmd, uint32_t line) {
  std::vector<std::string> tokens;
  size_t i = 0;

  while (i < cmd.size()) {
    while (i < cmd.size() && std::isspace(static_cast<unsigned char>(cmd[i])) != 0) {
      ++i;
    }
    if (i >= cmd.size()) {
      break;
    }

    if (cmd[i] == '{') {
      ++i;
      int depth = 1;
      std::string buf;
      while (i < cmd.size() && depth > 0) {
        if (cmd[i] == '{') {
          ++depth;
          buf.push_back(cmd[i++]);
        } else if (cmd[i] == '}') {
          --depth;
          if (depth > 0) {
            buf.push_back(cmd[i]);
          }
          ++i;
        } else {
          buf.push_back(cmd[i++]);
        }
      }
      if (depth != 0) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile, sv::Format("SDC line {}: unterminated '{{'", line)));
      }
      tokens.push_back(std::move(buf));
    } else if (cmd[i] == '[') {
      int depth = 0;
      bool in_q = false;
      std::string buf;
      while (i < cmd.size()) {
        const char ch = cmd[i++];
        buf.push_back(ch);
        if (in_q) {
          if (ch == '\\' && i < cmd.size()) {
            buf.push_back(cmd[i++]);
          } else if (ch == '"') {
            in_q = false;
          }
          continue;
        }
        if (ch == '"') {
          in_q = true;
        } else if (ch == '[') {
          ++depth;
        } else if (ch == ']') {
          --depth;
          if (depth == 0) {
            break;
          }
        }
      }
      if (depth != 0) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile, sv::Format("SDC line {}: unterminated '['", line)));
      }
      tokens.push_back(std::move(buf));
    } else if (cmd[i] == '"') {
      ++i;
      std::string buf;
      bool closed = false;
      while (i < cmd.size()) {
        const char ch = cmd[i++];
        if (ch == '"') {
          closed = true;
          break;
        }
        if (ch == '\\' && i < cmd.size()) {
          buf.push_back(cmd[i++]);
        } else {
          buf.push_back(ch);
        }
      }
      if (!closed) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile, sv::Format("SDC line {}: unterminated '\"'", line)));
      }
      tokens.push_back(std::move(buf));
    } else {
      std::string buf;
      while (i < cmd.size() && std::isspace(static_cast<unsigned char>(cmd[i])) == 0) {
        if (cmd[i] == '[') {
          int depth = 0;
          while (i < cmd.size()) {
            const char ch = cmd[i++];
            buf.push_back(ch);
            if (ch == '[') {
              ++depth;
            } else if (ch == ']') {
              --depth;
              if (depth == 0) {
                break;
              }
            }
          }
        } else {
          buf.push_back(cmd[i++]);
        }
      }
      if (!buf.empty()) {
        tokens.push_back(std::move(buf));
      }
    }
  }
  return tokens;
}

void AppendUnique(std::vector<std::string>& out, std::string_view value) {
  if (value.empty()) {
    return;
  }
  if (std::ranges::find(out, value) == out.end()) {
    out.emplace_back(value);
  }
}

// Extracts target port/pin/net/clock identifiers from an SDC expression such as
// `[get_ports {clk_a clk_b}]`, `[get_pins u_pll/clk_out]`, `[get_nets rst_n]`,
// `{a b}`, or a bare target token.
void ExtractTargets(std::string_view expr, uint32_t line, std::vector<std::string>& out) {
  const std::string_view trimmed = TrimAscii(expr);
  if (trimmed.empty()) {
    return;
  }

  // Handle `[cmd args...]` Tcl command substitution.
  if (trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']') {
    const std::string_view inner = TrimAscii(trimmed.substr(1, trimmed.size() - 2));
    auto inner_toks = TokenizeCommand(inner, line);
    if (!inner_toks.has_value() || inner_toks->empty()) {
      return;
    }
    const std::string& head = (*inner_toks)[0];
    if (head == "all_inputs" || head == "all_outputs") {
      AppendUnique(out, "*");
      return;
    }
    if (head == "get_ports" || head == "get_pins" || head == "get_nets" || head == "get_clocks" ||
        head == "get_cells" || head == "get_registers" || head == "list") {
      for (size_t i = 1; i < inner_toks->size(); ++i) {
        const std::string& arg = (*inner_toks)[i];
        if (arg == "-quiet" || arg == "-hierarchical" || arg == "-hier" || arg == "-nocase" ||
            arg == "-regexp" || arg == "-leaf") {
          continue;
        }
        if (arg == "-filter" && i + 1 < inner_toks->size()) {
          ++i;
          continue;
        }
        if (arg == "-of_objects" && i + 1 < inner_toks->size()) {
          ++i;
          ExtractTargets((*inner_toks)[i], line, out);
          continue;
        }
        if (!arg.empty() && arg.front() == '-') {
          continue;
        }
        ExtractTargets(arg, line, out);
      }
      return;
    }
    // Unknown command substitution: extract targets from its arguments.
    for (size_t i = 1; i < inner_toks->size(); ++i) {
      ExtractTargets((*inner_toks)[i], line, out);
    }
    return;
  }

  // Handle brace-delimited or whitespace-separated lists (possibly containing `[...]`).
  auto items = TokenizeCommand(trimmed, line);
  if (!items.has_value()) {
    AppendUnique(out, trimmed);
    return;
  }
  if (items->size() == 1 && (*items)[0] == trimmed) {
    AppendUnique(out, trimmed);
    return;
  }
  for (const std::string& item : *items) {
    if (item.size() >= 2 && item.front() == '[' && item.back() == ']') {
      ExtractTargets(item, line, out);
    } else if (item.find(' ') != std::string::npos || item.find('\t') != std::string::npos) {
      ExtractTargets(item, line, out);
    } else {
      AppendUnique(out, item);
    }
  }
}

bool TargetPatternMatchesName(std::string_view pattern, std::string_view name) {
  if (pattern.empty() || name.empty()) {
    return false;
  }
  if (pattern == name) {
    return true;
  }
  const spine::CanonicalPath name_path = spine::CanonicalPath::Parse(name);
  if (name_path.MatchesGlob(pattern)) {
    return true;
  }
  if (pattern.front() != '/') {
    if (name_path.MatchesGlob("/" + std::string(pattern)) ||
        name_path.MatchesGlob("/**/" + std::string(pattern))) {
      return true;
    }
  }
  const size_t last_slash = pattern.rfind('/');
  if (last_slash != std::string_view::npos && name.find('/') == std::string_view::npos) {
    const std::string leaf_pat = "/" + std::string(pattern.substr(last_slash + 1));
    if (name_path.MatchesGlob(leaf_pat)) {
      return true;
    }
  }
  return false;
}

Status ParseCreateClock(const std::vector<std::string>& toks, uint32_t line, bool is_generated,
                        SdcConstraints& out) {
  SdcClock clk;
  clk.is_generated = is_generated;
  bool has_period = false;
  std::optional<double> divide_by;
  std::optional<double> multiply_by;
  std::string master_clock;

  for (size_t i = 1; i < toks.size(); ++i) {
    const std::string& arg = toks[i];
    if (arg == "-name") {
      if (i + 1 >= toks.size()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, sv::Format("SDC line {}: -name requires an argument", line)));
      }
      clk.name = toks[++i];
    } else if (arg == "-period") {
      if (i + 1 >= toks.size()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, sv::Format("SDC line {}: -period requires a value", line)));
      }
      const auto p = ParseDoubleExact(toks[++i]);
      if (!p.has_value() || *p <= 0.0) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile,
                        sv::Format("SDC line {}: invalid clock period '{}'", line, toks[i])));
      }
      clk.period_ns = *p;
      has_period = true;
    } else if (arg == "-waveform") {
      if (i + 1 >= toks.size()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, sv::Format("SDC line {}: -waveform requires a list", line)));
      }
      SV_ASSIGN_OR_RETURN(const std::vector<std::string> edges, TokenizeCommand(toks[++i], line));
      for (const std::string& edge_str : edges) {
        const auto edge_val = ParseDoubleExact(edge_str);
        if (!edge_val.has_value()) {
          return std::unexpected(
              Error::Make(ErrorCode::kCompile,
                          sv::Format("SDC line {}: invalid waveform edge '{}'", line, edge_str)));
        }
        clk.waveform.push_back(*edge_val);
      }
    } else if (arg == "-source") {
      if (i + 1 >= toks.size()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, sv::Format("SDC line {}: -source requires a target", line)));
      }
      std::vector<std::string> src_targets;
      ExtractTargets(toks[++i], line, src_targets);
      if (!src_targets.empty()) {
        clk.source_target = src_targets.front();
      }
    } else if (arg == "-master_clock") {
      if (i + 1 >= toks.size()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, sv::Format("SDC line {}: -master_clock requires a name", line)));
      }
      master_clock = toks[++i];
    } else if (arg == "-divide_by") {
      if (i + 1 >= toks.size()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, sv::Format("SDC line {}: -divide_by requires a number", line)));
      }
      const auto d = ParseDoubleExact(toks[++i]);
      if (!d.has_value() || *d <= 0.0) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile,
                        sv::Format("SDC line {}: invalid -divide_by value '{}'", line, toks[i])));
      }
      divide_by = d;
    } else if (arg == "-multiply_by") {
      if (i + 1 >= toks.size()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, sv::Format("SDC line {}: -multiply_by requires a number", line)));
      }
      const auto m = ParseDoubleExact(toks[++i]);
      if (!m.has_value() || *m <= 0.0) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile,
                        sv::Format("SDC line {}: invalid -multiply_by value '{}'", line, toks[i])));
      }
      multiply_by = m;
    } else if (arg == "-edges" || arg == "-edge_shift" || arg == "-duty_cycle" || arg == "-phase" ||
               arg == "-comment") {
      if (i + 1 < toks.size()) {
        ++i;
      }
    } else if (arg == "-add" || arg == "-invert" || arg == "-combinational") {
      continue;
    } else if (!arg.empty() && arg.front() == '-') {
      continue;
    } else {
      ExtractTargets(arg, line, clk.targets);
    }
  }

  if (!is_generated && !has_period) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile, sv::Format("SDC line {}: create_clock missing -period", line)));
  }

  // Derive generated clock period from master clock when `-period` is omitted.
  if (is_generated && !has_period && (divide_by.has_value() || multiply_by.has_value())) {
    const SdcClock* master = nullptr;
    for (const SdcClock& existing : out.clocks) {
      if (!master_clock.empty() && existing.name == master_clock) {
        master = &existing;
        break;
      }
      if (!clk.source_target.empty() &&
          std::ranges::any_of(existing.targets, [&](const std::string& t) {
            return TargetPatternMatchesName(t, clk.source_target);
          })) {
        master = &existing;
        break;
      }
    }
    if (master != nullptr && master->period_ns > 0.0) {
      double derived = master->period_ns;
      if (divide_by.has_value()) {
        derived *= *divide_by;
      }
      if (multiply_by.has_value()) {
        derived /= *multiply_by;
      }
      clk.period_ns = derived;
    }
  }

  if (clk.name.empty() && !clk.targets.empty()) {
    clk.name = clk.targets.front();
  }
  if (clk.name.empty()) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        sv::Format("SDC line {}: clock definition missing both -name and targets", line)));
  }

  out.clocks.push_back(std::move(clk));
  return OkStatus();
}

Status ParseIoDelay(const std::vector<std::string>& toks, uint32_t line, bool is_input,
                    SdcConstraints& out) {
  SdcIoDelay io;
  io.is_input = is_input;
  bool has_delay = false;

  for (size_t i = 1; i < toks.size(); ++i) {
    const std::string& arg = toks[i];
    if (arg == "-clock") {
      if (i + 1 >= toks.size()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, sv::Format("SDC line {}: -clock requires a name", line)));
      }
      std::vector<std::string> clk_names;
      ExtractTargets(toks[++i], line, clk_names);
      if (!clk_names.empty()) {
        io.clock_name = clk_names.front();
      }
    } else if (arg == "-reference_pin" || arg == "-comment") {
      if (i + 1 < toks.size()) {
        ++i;
      }
    } else if (arg == "-max" || arg == "-min" || arg == "-rise" || arg == "-fall" ||
               arg == "-clock_fall" || arg == "-add_delay" || arg == "-network_latency_included" ||
               arg == "-source_latency_included") {
      continue;
    } else if (!arg.empty() && arg.front() == '-' && !ParseDoubleExact(arg).has_value()) {
      continue;
    } else {
      if (!has_delay) {
        const auto delay_val = ParseDoubleExact(arg);
        if (delay_val.has_value()) {
          io.delay_ns = *delay_val;
          has_delay = true;
          continue;
        }
      }
      ExtractTargets(arg, line, io.targets);
    }
  }

  if (!has_delay) {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile,
                    sv::Format("SDC line {}: {} missing numeric delay value", line, toks[0])));
  }

  out.io_delays.push_back(std::move(io));
  return OkStatus();
}

Status ParseFalsePath(const std::vector<std::string>& toks, uint32_t line, SdcConstraints& out) {
  SdcException ex;
  ex.kind = "false_path";

  for (size_t i = 1; i < toks.size(); ++i) {
    const std::string& arg = toks[i];
    if (arg == "-from" || arg == "-rise_from" || arg == "-fall_from") {
      if (i + 1 >= toks.size()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, sv::Format("SDC line {}: {} requires an argument", line, arg)));
      }
      ExtractTargets(toks[++i], line, ex.from);
    } else if (arg == "-to" || arg == "-rise_to" || arg == "-fall_to") {
      if (i + 1 >= toks.size()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, sv::Format("SDC line {}: {} requires an argument", line, arg)));
      }
      ExtractTargets(toks[++i], line, ex.to);
    } else if (arg == "-through" || arg == "-rise_through" || arg == "-fall_through" ||
               arg == "-comment") {
      if (i + 1 < toks.size()) {
        ++i;
      }
    }
  }

  out.exceptions.push_back(std::move(ex));
  return OkStatus();
}

Status ParseMulticyclePath(const std::vector<std::string>& toks, uint32_t line,
                           SdcConstraints& out) {
  SdcException ex;
  ex.kind = "multicycle_path";
  bool has_mult = false;

  for (size_t i = 1; i < toks.size(); ++i) {
    const std::string& arg = toks[i];
    if (arg == "-from" || arg == "-rise_from" || arg == "-fall_from") {
      if (i + 1 >= toks.size()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, sv::Format("SDC line {}: {} requires an argument", line, arg)));
      }
      ExtractTargets(toks[++i], line, ex.from);
    } else if (arg == "-to" || arg == "-rise_to" || arg == "-fall_to") {
      if (i + 1 >= toks.size()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, sv::Format("SDC line {}: {} requires an argument", line, arg)));
      }
      ExtractTargets(toks[++i], line, ex.to);
    } else if (arg == "-through" || arg == "-rise_through" || arg == "-fall_through" ||
               arg == "-comment") {
      if (i + 1 < toks.size()) {
        ++i;
      }
    } else if (arg == "-setup" || arg == "-hold" || arg == "-start" || arg == "-end" ||
               arg == "-rise" || arg == "-fall") {
      continue;
    } else if (!arg.empty() && arg.front() == '-') {
      continue;
    } else if (!has_mult) {
      const auto m = ParseUint32Exact(arg);
      if (!m.has_value()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile,
            sv::Format("SDC line {}: invalid set_multicycle_path multiplier '{}'", line, arg)));
      }
      ex.multiplier = *m;
      has_mult = true;
    }
  }

  if (!has_mult) {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile,
                    sv::Format("SDC line {}: set_multicycle_path missing cycle multiplier", line)));
  }

  out.exceptions.push_back(std::move(ex));
  return OkStatus();
}

Status ParseClockGroups(const std::vector<std::string>& toks, uint32_t line, SdcConstraints& out) {
  SdcException ex;
  ex.kind = "clock_groups";
  std::vector<std::vector<std::string>> groups;

  for (size_t i = 1; i < toks.size(); ++i) {
    const std::string& arg = toks[i];
    if (arg == "-asynchronous") {
      ex.async_groups = true;
    } else if (arg == "-group") {
      if (i + 1 >= toks.size()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, sv::Format("SDC line {}: -group requires a clock list", line)));
      }
      std::vector<std::string> grp;
      ExtractTargets(toks[++i], line, grp);
      groups.push_back(std::move(grp));
    } else if (arg == "-name" || arg == "-comment") {
      if (i + 1 < toks.size()) {
        ++i;
      }
    }
  }

  if (!groups.empty()) {
    for (const std::string& item : groups[0]) {
      AppendUnique(ex.from, item);
    }
    for (size_t g = 1; g < groups.size(); ++g) {
      for (const std::string& item : groups[g]) {
        AppendUnique(ex.to, item);
      }
    }
  }

  out.exceptions.push_back(std::move(ex));
  return OkStatus();
}

bool TargetMatchesEntity(const spine::EntityRecord& rec, std::string_view raw_target) {
  const std::string_view target = TrimAscii(raw_target);
  if (target.empty()) {
    return false;
  }
  if (rec.kind == spine::EntityKind::kRoot) {
    return target == "/";
  }

  // Exact leaf-name check first (fast path for bare port/net names).
  if (rec.name == target || rec.path.LeafName() == target) {
    return true;
  }

  // Direct glob match against the canonical slash path.
  if (rec.path.MatchesGlob(target)) {
    return true;
  }

  // Normalize dotted hierarchical target or relative slash path to canonical glob forms.
  std::string norm(target);
  const bool has_slash = (norm.find('/') != std::string::npos);
  if (!has_slash && norm.find('.') != std::string::npos) {
    std::ranges::replace(norm, '.', '/');
  }

  if (!norm.empty() && norm.front() != '/') {
    const std::string rooted = "/" + norm;
    if (rec.path.MatchesGlob(rooted)) {
      return true;
    }
    const std::string suffix_glob = "/**/" + norm;
    if (rec.path.MatchesGlob(suffix_glob)) {
      return true;
    }
  }
  return false;
}

std::vector<EntityId> MatchTargetsInGraph(const spine::DesignGraph& graph,
                                          const std::vector<std::string>& targets) {
  std::vector<EntityId> matched;
  std::set<uint32_t> seen;
  const size_t total = graph.EntityCount();

  for (const std::string& target : targets) {
    for (size_t idx = 0; idx < total; ++idx) {
      const auto id = EntityId(static_cast<uint32_t>(idx));
      const spine::EntityRecord* rec = graph.GetEntity(id);
      if (rec == nullptr) {
        continue;
      }
      if (TargetMatchesEntity(*rec, target) && seen.insert(id.raw).second) {
        matched.push_back(id);
      }
    }
  }
  return matched;
}

void AppendJsonStringArray(std::string& out, const std::vector<std::string>& items) {
  out.push_back('[');
  for (size_t i = 0; i < items.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    out.append(EscapeJsonString(items[i]));
  }
  out.push_back(']');
}

}  // namespace

Result<SdcConstraints> ParseSdc(std::string_view source, std::string_view mode_name) {
  SdcConstraints result;
  result.mode_name = mode_name.empty() ? std::string("default") : std::string(mode_name);

  SV_ASSIGN_OR_RETURN(const std::vector<LogicalCommand> cmds, SplitCommands(source));

  for (const LogicalCommand& cmd : cmds) {
    SV_ASSIGN_OR_RETURN(const std::vector<std::string> toks, TokenizeCommand(cmd.text, cmd.line));
    if (toks.empty()) {
      continue;
    }
    const std::string& head = toks[0];
    if (head == "create_clock") {
      SV_RETURN_IF_ERROR(ParseCreateClock(toks, cmd.line, /*is_generated=*/false, result));
    } else if (head == "create_generated_clock") {
      SV_RETURN_IF_ERROR(ParseCreateClock(toks, cmd.line, /*is_generated=*/true, result));
    } else if (head == "set_input_delay") {
      SV_RETURN_IF_ERROR(ParseIoDelay(toks, cmd.line, /*is_input=*/true, result));
    } else if (head == "set_output_delay") {
      SV_RETURN_IF_ERROR(ParseIoDelay(toks, cmd.line, /*is_input=*/false, result));
    } else if (head == "set_false_path") {
      SV_RETURN_IF_ERROR(ParseFalsePath(toks, cmd.line, result));
    } else if (head == "set_multicycle_path") {
      SV_RETURN_IF_ERROR(ParseMulticyclePath(toks, cmd.line, result));
    } else if (head == "set_clock_groups") {
      SV_RETURN_IF_ERROR(ParseClockGroups(toks, cmd.line, result));
    }
  }

  return result;
}

Status ApplySdcOverlay(spine::DesignGraph& graph, const SdcConstraints& sdc,
                       std::string_view source_uri, const CancellationToken& cancel) {
  SV_RETURN_IF_ERROR(cancel.Check("ApplySdcOverlay"));

  const std::string mode = sdc.mode_name.empty() ? std::string("default") : sdc.mode_name;
  const std::string uri_str(source_uri);
  const std::string layer_name = source_uri.empty()
                                     ? sv::Format("svlang.frontend.sdc:{}", mode)
                                     : sv::Format("svlang.frontend.sdc:{}:{}", mode, source_uri);
  const LayerId sdc_layer =
      graph.Overlays().AddLayer(layer_name, spine::LayerPrecedence::kModeOverlay, uri_str);

  const std::string clock_schema = sv::Format("sdc.clock:{}", mode);
  const std::string io_schema = sv::Format("sdc.io_delay:{}", mode);
  const std::string exc_schema = sv::Format("sdc.exception:{}", mode);

  std::unordered_map<std::string, std::vector<EntityId>> clock_entities;

  // 1. Apply primary and generated clocks.
  for (const SdcClock& clk : sdc.clocks) {
    SV_RETURN_IF_ERROR(cancel.Check("ApplySdcOverlay"));
    std::vector<EntityId> matched = MatchTargetsInGraph(graph, clk.targets);
    if (matched.empty() && clk.targets.empty()) {
      if (const auto root = graph.FindByPath("/"); root.has_value()) {
        matched.push_back(*root);
      }
    }
    clock_entities[clk.name] = matched;
    for (const EntityId ent : matched) {
      graph.Overlays().ApplyOpinion(sdc_layer, ent, clock_schema, "name", clk.name);
      graph.Overlays().ApplyOpinion(sdc_layer, ent, clock_schema, "period_ns", clk.period_ns);
      graph.Overlays().ApplyOpinion(sdc_layer, ent, clock_schema, "is_generated", clk.is_generated);
      if (!clk.source_target.empty()) {
        graph.Overlays().ApplyOpinion(sdc_layer, ent, clock_schema, "source_target",
                                      clk.source_target);
      }
    }
  }

  // 2. Apply input/output boundary delays.
  for (const SdcIoDelay& io : sdc.io_delays) {
    SV_RETURN_IF_ERROR(cancel.Check("ApplySdcOverlay"));
    const std::vector<EntityId> matched = MatchTargetsInGraph(graph, io.targets);
    const std::string dir = io.is_input ? "input" : "output";
    for (const EntityId ent : matched) {
      graph.Overlays().ApplyOpinion(sdc_layer, ent, io_schema, "direction", dir);
      graph.Overlays().ApplyOpinion(sdc_layer, ent, io_schema, "clock", io.clock_name);
      graph.Overlays().ApplyOpinion(sdc_layer, ent, io_schema, "delay_ns", io.delay_ns);
    }
  }

  // 3. Apply timing exceptions on matched entities and root summary.
  if (!sdc.exceptions.empty()) {
    EntityId root = graph.FindByPath("/").value_or(EntityId::Invalid());
    if (!root.IsValid()) {
      root = graph.AddEntity(EntityId::Invalid(), spine::EntityKind::kRoot, "");
    }

    std::vector<std::string> exc_kinds;
    exc_kinds.reserve(sdc.exceptions.size());
    for (const SdcException& ex : sdc.exceptions) {
      SV_RETURN_IF_ERROR(cancel.Check("ApplySdcOverlay"));
      exc_kinds.push_back(ex.kind);

      std::vector<std::string> all_endpoints;
      all_endpoints.reserve(ex.from.size() + ex.to.size());
      for (const std::string& f : ex.from) {
        all_endpoints.push_back(f);
      }
      for (const std::string& t : ex.to) {
        all_endpoints.push_back(t);
      }

      std::vector<EntityId> matched = MatchTargetsInGraph(graph, all_endpoints);
      std::set<uint32_t> seen;
      for (const EntityId ent : matched) {
        seen.insert(ent.raw);
      }
      // Also resolve clock names referenced by `from`/`to` (e.g. `set_clock_groups`).
      for (const std::string& ep : all_endpoints) {
        if (const auto it = clock_entities.find(ep); it != clock_entities.end()) {
          for (const EntityId ent : it->second) {
            if (seen.insert(ent.raw).second) {
              matched.push_back(ent);
            }
          }
        }
      }

      for (const EntityId ent : matched) {
        graph.Overlays().ApplyOpinion(sdc_layer, ent, exc_schema, "kind", ex.kind);
        graph.Overlays().ApplyOpinion(sdc_layer, ent, exc_schema, "from", ex.from);
        graph.Overlays().ApplyOpinion(sdc_layer, ent, exc_schema, "to", ex.to);
        graph.Overlays().ApplyOpinion(sdc_layer, ent, exc_schema, "multiplier",
                                      static_cast<uint64_t>(ex.multiplier));
        graph.Overlays().ApplyOpinion(sdc_layer, ent, exc_schema, "async_groups", ex.async_groups);
      }
    }

    graph.Overlays().ApplyOpinion(sdc_layer, root, exc_schema, "count",
                                  static_cast<uint64_t>(sdc.exceptions.size()));
    graph.Overlays().ApplyOpinion(sdc_layer, root, exc_schema, "kinds", exc_kinds);
    const SdcException& last_ex = sdc.exceptions.back();
    graph.Overlays().ApplyOpinion(sdc_layer, root, exc_schema, "kind", last_ex.kind);
    graph.Overlays().ApplyOpinion(sdc_layer, root, exc_schema, "async_groups",
                                  last_ex.async_groups);
  }

  return OkStatus();
}

std::string DumpSdcJson(const SdcConstraints& sdc) {
  std::string out;
  out.reserve(512);
  out.append("{\"mode_name\":");
  out.append(EscapeJsonString(sdc.mode_name));
  out.append(",\"clocks\":[");
  for (size_t i = 0; i < sdc.clocks.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    const SdcClock& clk = sdc.clocks[i];
    out.append("{\"name\":");
    out.append(EscapeJsonString(clk.name));
    out.append(",\"period_ns\":");
    out.append(FormatDoubleJson(clk.period_ns));
    out.append(",\"waveform\":[");
    for (size_t w = 0; w < clk.waveform.size(); ++w) {
      if (w > 0) {
        out.push_back(',');
      }
      out.append(FormatDoubleJson(clk.waveform[w]));
    }
    out.append("],\"targets\":");
    AppendJsonStringArray(out, clk.targets);
    out.append(",\"is_generated\":");
    out.append(clk.is_generated ? "true" : "false");
    out.append(",\"source_target\":");
    out.append(EscapeJsonString(clk.source_target));
    out.push_back('}');
  }

  out.append("],\"io_delays\":[");
  for (size_t i = 0; i < sdc.io_delays.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    const SdcIoDelay& io = sdc.io_delays[i];
    out.append("{\"direction\":");
    out.append(EscapeJsonString(io.is_input ? "input" : "output"));
    out.append(",\"is_input\":");
    out.append(io.is_input ? "true" : "false");
    out.append(",\"clock_name\":");
    out.append(EscapeJsonString(io.clock_name));
    out.append(",\"delay_ns\":");
    out.append(FormatDoubleJson(io.delay_ns));
    out.append(",\"targets\":");
    AppendJsonStringArray(out, io.targets);
    out.push_back('}');
  }

  out.append("],\"exceptions\":[");
  for (size_t i = 0; i < sdc.exceptions.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    const SdcException& ex = sdc.exceptions[i];
    out.append("{\"kind\":");
    out.append(EscapeJsonString(ex.kind));
    out.append(",\"from\":");
    AppendJsonStringArray(out, ex.from);
    out.append(",\"to\":");
    AppendJsonStringArray(out, ex.to);
    out.append(",\"multiplier\":");
    out.append(std::to_string(ex.multiplier));
    out.append(",\"async_groups\":");
    out.append(ex.async_groups ? "true" : "false");
    out.push_back('}');
  }
  out.append("]}");
  return out;
}

std::string InferSdcModeFromPath(std::string_view source_uri) {
  const size_t slash = source_uri.find_last_of("/\\");
  std::string_view base =
      (slash == std::string_view::npos) ? source_uri : source_uri.substr(slash + 1u);
  const size_t dot = base.rfind('.');
  if (dot != std::string_view::npos) {
    base = base.substr(0u, dot);
  }
  std::string lower;
  lower.reserve(base.size());
  for (const char ch : base) {
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  for (const std::string_view mode : {"func", "scan", "mbist"}) {
    if (lower == mode || lower.ends_with(std::string("_") + std::string(mode)) ||
        lower.ends_with(std::string(".") + std::string(mode))) {
      return std::string(mode);
    }
  }
  return "default";
}

Status RegisterSdcPlugin(plugin::PluginRegistry& registry) {
  plugin::PluginDescriptor desc;
  desc.manifest = plugin::PluginManifest{
      .id = "svlang.frontend.sdc",
      .name = "Synopsys Design Constraints (SDC) Frontend",
      .version = "0.8.0",
      .abi_version = plugin::kPluginAbiVersion,
      .capabilities =
          plugin::PluginCapability::kFrontend | plugin::PluginCapability::kOverlaySchema,
      .extensions = {".sdc"},
      .overlay_schemas = {"sdc.clock", "sdc.io_delay", "sdc.exception"},
      .mcp_tools = {},
      .library_path = "",
  };
  desc.is_builtin = true;
  desc.on_frontend = [](spine::DesignGraph& graph, std::string_view source_uri,
                        std::string_view content, const CancellationToken& cancel) -> Status {
    SV_RETURN_IF_ERROR(cancel.Check("svlang.frontend.sdc"));
    const std::string mode = InferSdcModeFromPath(source_uri);
    SV_ASSIGN_OR_RETURN(const SdcConstraints sdc, ParseSdc(content, mode));
    return ApplySdcOverlay(graph, sdc, source_uri, cancel);
  };
  return registry.RegisterPlugin(std::move(desc));
}

}  // namespace sv::ir_sdc
