/// @file
/// @brief Macro definition parsing, formal argument substitution, stringification, and token
/// pasting.
///
/// Invariant: tracks active macro call stack to reject recursive macro expansion cycles.

// =============================================================================
// libs/svpp_lang/src/preprocessor_macro.cpp — Macro Definition & Substitution
// =============================================================================

#include <array>
#include <cctype>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "preprocessor_internal.hpp"
#include "sv/base/format.hpp"
#include "sv/syntax/preprocessor.hpp"

namespace sv::syntax {

namespace pp_detail {

std::string ReadLogicalLine(std::string_view s, size_t& pos) {
  std::string line;
  bool in_str = false;
  bool in_macro_str = false;
  while (pos < s.size()) {
    const char c = s[pos];
    if (in_macro_str) {
      if (c == '`' && pos + 3 < s.size() && s[pos + 1] == '\\' && s[pos + 2] == '`' &&
          s[pos + 3] == '"') {
        line.append(s.substr(pos, 4));
        pos += 4;
        continue;
      }
      if (c == '`' && pos + 2 < s.size() && s[pos + 1] == '\\' && s[pos + 2] == '"') {
        line.append(s.substr(pos, 3));
        pos += 3;
        continue;
      }
      if (c == '`' && pos + 1 < s.size() && s[pos + 1] == '`') {
        line.append("``");
        pos += 2;
        continue;
      }
      if (c == '`' && pos + 1 < s.size() && s[pos + 1] == '"') {
        in_macro_str = false;
        line.append("`\"");
        pos += 2;
        continue;
      }
      if (c == '\\') {
        size_t look = pos + 1;
        while (look < s.size() && (s[look] == ' ' || s[look] == '\t' || s[look] == '\r')) {
          ++look;
        }
        if (look < s.size() && s[look] == '\n') {
          pos = look + 1;
          continue;
        }
      }
      if (c == '\n') {
        ++pos;
        break;
      }
      line.push_back(s[pos++]);
      continue;
    }
    if (in_str) {
      if (c == '\\') {
        if (pos + 1 < s.size() && s[pos + 1] == '\n') {
          pos += 2;
          line.push_back('\n');
          continue;
        }
        if (pos + 2 < s.size() && s[pos + 1] == '\r' && s[pos + 2] == '\n') {
          pos += 3;
          line.push_back('\n');
          continue;
        }
        line.push_back(c);
        ++pos;
        if (pos < s.size()) {
          line.push_back(s[pos++]);
        }
        continue;
      }
      if (c == '"') {
        in_str = false;
      } else if (c == '\n') {
        ++pos;
        break;
      }
      line.push_back(c);
      ++pos;
      continue;
    }
    if (c == '`' && pos + 1 < s.size() && s[pos + 1] == '"') {
      in_macro_str = true;
      line.append("`\"");
      pos += 2;
      continue;
    }
    if (c == '"') {
      in_str = true;
      line.push_back(c);
      ++pos;
      continue;
    }
    // Strip `//` comment to end of physical line; preserve `\<newline>` continuation if present
    // at end of the comment line (required by Accellera UVM 1.2 macros).
    if (c == '/' && pos + 1 < s.size() && s[pos + 1] == '/') {
      pos += 2;
      char last_non_ws = '\0';
      while (pos < s.size() && s[pos] != '\n') {
        if (s[pos] != '\r' && s[pos] != ' ' && s[pos] != '\t') {
          last_non_ws = s[pos];
        }
        ++pos;
      }
      if (pos < s.size() && s[pos] == '\n') {
        ++pos;
      }
      if (last_non_ws == '\\') {
        line.push_back(' ');
        continue;
      }
      break;
    }
    // Strip `/* ... */` block comments inside macro definitions.
    if (c == '/' && pos + 1 < s.size() && s[pos + 1] == '*') {
      pos += 2;
      while (pos + 1 < s.size() && (s[pos] != '*' || s[pos + 1] != '/')) {
        ++pos;
      }
      pos = (pos + 1 < s.size()) ? (pos + 2) : s.size();
      line.push_back(' ');
      continue;
    }
    // Line continuation `\<optional horizontal ws><newline>`.
    if (c == '\\') {
      size_t look = pos + 1;
      while (look < s.size() && (s[look] == ' ' || s[look] == '\t' || s[look] == '\r')) {
        ++look;
      }
      if (look < s.size() && s[look] == '\n') {
        pos = look + 1;
        line.push_back(' ');
        continue;
      }
    }
    if (c == '\n') {
      ++pos;
      break;
    }
    line.push_back(s[pos++]);
  }
  return line;
}

Result<int32_t> ParseTimeUnitSpec(std::string_view spec, SourceLoc loc) {
  spec = Trim(spec);
  size_t i = 0;
  while (i < spec.size() && std::isdigit(static_cast<unsigned char>(spec[i])) != 0) {
    ++i;
  }
  const std::string_view mag_str = spec.substr(0, i);
  const std::string_view unit_str = Trim(spec.substr(i));

  int32_t mag_exp = 0;
  if (mag_str == "1") {
    mag_exp = 0;
  } else if (mag_str == "10") {
    mag_exp = 1;
  } else if (mag_str == "100") {
    mag_exp = 2;
  } else {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        sv::Format("invalid `timescale magnitude '{}' (expected 1, 10, or 100)", mag_str), loc));
  }

  int32_t base_exp = -9;
  if (unit_str == "s") {
    base_exp = 0;
  } else if (unit_str == "ms") {
    base_exp = -3;
  } else if (unit_str == "us") {
    base_exp = -6;
  } else if (unit_str == "ns") {
    base_exp = -9;
  } else if (unit_str == "ps") {
    base_exp = -12;
  } else if (unit_str == "fs") {
    base_exp = -15;
  } else {
    return std::unexpected(Error::Make(ErrorCode::kCompile,
                                       sv::Format("invalid `timescale unit '{}'", unit_str), loc));
  }
  return base_exp + mag_exp;
}

}  // namespace pp_detail

namespace {

using pp_detail::IsIdentCont;
using pp_detail::IsIdentStart;
using pp_detail::ReadLogicalLine;
using pp_detail::SkipSpacesNoNewline;
using pp_detail::Trim;

bool IsCompilerDirectiveName(std::string_view name) noexcept {
  return name == "define" || name == "undef" || name == "undefineall" || name == "include" ||
         name == "ifdef" || name == "ifndef" || name == "elsif" || name == "else" ||
         name == "endif" || name == "timescale" || name == "default_nettype" ||
         name == "resetall" || name == "celldefine" || name == "endcelldefine" ||
         name == "unconnected_drive" || name == "nounconnected_drive" || name == "line" ||
         name == "pragma" || name == "begin_keywords" || name == "end_keywords" ||
         name == "__FILE__" || name == "__LINE__";
}

void SkipDefineParamWs(std::string_view text, size_t& pos, bool allow_multiline) noexcept {
  while (pos < text.size()) {
    if (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\r') {
      ++pos;
      continue;
    }
    if (allow_multiline && text[pos] == '\n') {
      ++pos;
      continue;
    }
    if (text[pos] == '\\') {
      size_t look = pos + 1;
      while (look < text.size() &&
             (text[look] == ' ' || text[look] == '\t' || text[look] == '\r')) {
        ++look;
      }
      if (look < text.size() && text[look] == '\n') {
        pos = look + 1;
        continue;
      }
    }
    if (allow_multiline && text[pos] == '/' && pos + 1 < text.size() && text[pos + 1] == '/') {
      pos += 2;
      while (pos < text.size() && text[pos] != '\n') {
        ++pos;
      }
      if (pos < text.size() && text[pos] == '\n') {
        ++pos;
      }
      continue;
    }
    if (text[pos] == '/' && pos + 1 < text.size() && text[pos + 1] == '*') {
      pos += 2;
      while (pos + 1 < text.size() && (text[pos] != '*' || text[pos + 1] != '/')) {
        ++pos;
      }
      pos = (pos + 1 < text.size()) ? (pos + 2) : text.size();
      continue;
    }
    break;
  }
}

bool ParseMacroCallArgs(std::string_view text, size_t& pos, std::vector<std::string>& args_out,
                        bool zero_params) {
  args_out.clear();
  size_t p = pos;
  while (p < text.size()) {
    if (std::isspace(static_cast<unsigned char>(text[p])) != 0) {
      ++p;
    } else if (text[p] == '/' && p + 1 < text.size() && text[p + 1] == '/') {
      while (p < text.size() && text[p] != '\n') {
        ++p;
      }
    } else if (text[p] == '/' && p + 1 < text.size() && text[p + 1] == '*') {
      p += 2;
      while (p + 1 < text.size() && (text[p] != '*' || text[p + 1] != '/')) {
        ++p;
      }
      p = (p + 1 < text.size()) ? (p + 2) : text.size();
    } else {
      break;
    }
  }
  if (p >= text.size() || text[p] != '(') {
    return false;
  }
  ++p;
  int paren_depth = 1;
  int brace_depth = 0;
  int bracket_depth = 0;
  std::string cur;
  bool in_str = false;
  bool in_triple_str = false;
  bool in_macro_str = false;
  while (p < text.size() && paren_depth > 0) {
    const char ch = text[p++];
    if (in_macro_str) {
      cur.push_back(ch);
      if (ch == '`' && p + 2 < text.size() && text[p] == '\\' && text[p + 1] == '`' &&
          text[p + 2] == '"') {
        cur.append(text.substr(p, 3));
        p += 3;
      } else if (ch == '`' && p + 1 < text.size() && text[p] == '\\' && text[p + 1] == '"') {
        cur.append(text.substr(p, 2));
        p += 2;
      } else if (ch == '`' && p < text.size() && text[p] == '`') {
        cur.push_back(text[p++]);
      } else if (ch == '`' && p < text.size() && text[p] == '"') {
        cur.push_back(text[p++]);
        in_macro_str = false;
      }
      continue;
    }
    if (in_triple_str) {
      cur.push_back(ch);
      if (ch == '\\' && p < text.size()) {
        cur.push_back(text[p++]);
      } else if (ch == '"' && p + 1 < text.size() && text[p] == '"' && text[p + 1] == '"') {
        cur.push_back(text[p++]);
        cur.push_back(text[p++]);
        in_triple_str = false;
      }
      continue;
    }
    if (in_str) {
      cur.push_back(ch);
      if (ch == '\\' && p < text.size()) {
        cur.push_back(text[p++]);
      } else if (ch == '"') {
        in_str = false;
      }
      continue;
    }
    if (ch == '/' && p < text.size() && text[p] == '/') {
      ++p;
      while (p < text.size() && text[p] != '\n') {
        ++p;
      }
      cur.push_back(' ');
      continue;
    }
    if (ch == '/' && p < text.size() && text[p] == '*') {
      ++p;
      while (p + 1 < text.size() && (text[p] != '*' || text[p + 1] != '/')) {
        ++p;
      }
      p = (p + 1 < text.size()) ? (p + 2) : text.size();
      cur.push_back(' ');
      continue;
    }
    if (ch == '`' && p < text.size() && text[p] == '"') {
      in_macro_str = true;
      cur.push_back(ch);
      cur.push_back(text[p++]);
    } else if (ch == '"' && p + 1 < text.size() && text[p] == '"' && text[p + 1] == '"') {
      in_triple_str = true;
      cur.push_back(ch);
      cur.push_back(text[p++]);
      cur.push_back(text[p++]);
    } else if (ch == '"') {
      in_str = true;
      cur.push_back(ch);
    } else if (ch == '(') {
      ++paren_depth;
      cur.push_back(ch);
    } else if (ch == ')') {
      --paren_depth;
      if (paren_depth == 0) {
        if (!(zero_params && args_out.empty() && Trim(cur).empty())) {
          args_out.emplace_back(Trim(cur));
        }
        break;
      }
      cur.push_back(ch);
    } else if (ch == '{') {
      ++brace_depth;
      cur.push_back(ch);
    } else if (ch == '}') {
      if (brace_depth > 0) {
        --brace_depth;
      }
      cur.push_back(ch);
    } else if (ch == '[') {
      ++bracket_depth;
      cur.push_back(ch);
    } else if (ch == ']') {
      if (bracket_depth > 0) {
        --bracket_depth;
      }
      cur.push_back(ch);
    } else if (ch == ',' && paren_depth == 1 && brace_depth == 0 && bracket_depth == 0) {
      args_out.emplace_back(Trim(cur));
      cur.clear();
    } else {
      cur.push_back(ch);
    }
  }
  if (paren_depth != 0) {
    return false;
  }
  pos = p;
  return true;
}

}  // namespace

Status Preprocessor::ParseDefine(std::string_view text, size_t& pos, SourceLoc loc) {
  SkipSpacesNoNewline(text, pos);
  const size_t id_start = pos;
  if (pos >= text.size() || !IsIdentStart(text[pos])) {
    return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax, "expected macro name after `define", loc,
                      7);
  }
  while (pos < text.size() && IsIdentCont(text[pos])) {
    ++pos;
  }
  MacroDef def;
  def.name = std::string(text.substr(id_start, pos - id_start));
  def.def_loc = loc;
  if (IsCompilerDirectiveName(def.name)) {
    (void)ReadLogicalLine(text, pos);
    return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                      sv::Format("cannot redefine compiler directive '`{}' as macro", def.name),
                      loc, static_cast<uint32_t>(7 + def.name.size()));
  }

  // Function-like macro requires `(` IMMEDIATELY after the name (no whitespace, IEEE 1800 §22.5.1).
  if (pos < text.size() && text[pos] == '(') {
    def.function_like = true;
    ++pos;
    const bool allow_multiline = options_.vcs_compat_ops;
    bool closed_params = false;
    while (pos < text.size()) {
      SkipDefineParamWs(text, pos, allow_multiline);
      if (pos >= text.size() || (!allow_multiline && text[pos] == '\n')) {
        break;
      }
      if (text[pos] == ')') {
        ++pos;
        closed_params = true;
        break;
      }
      const size_t pstart = pos;
      if (!IsIdentStart(text[pos])) {
        (void)ReadLogicalLine(text, pos);
        return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                          sv::Format("expected parameter name in `define '{}'", def.name), loc,
                          static_cast<uint32_t>(7 + def.name.size()));
      }
      while (pos < text.size() && IsIdentCont(text[pos])) {
        ++pos;
      }
      def.params.emplace_back(text.substr(pstart, pos - pstart));
      SkipDefineParamWs(text, pos, allow_multiline);
      std::optional<std::string> dflt;
      if (pos < text.size() && text[pos] == '=') {
        ++pos;
        std::string dflt_buf;
        int pdepth = 0;
        int bdepth = 0;
        int kdepth = 0;
        bool in_str = false;
        while (pos < text.size()) {
          const char ch = text[pos];
          if (in_str) {
            dflt_buf.push_back(ch);
            ++pos;
            if (ch == '\\' && pos < text.size()) {
              dflt_buf.push_back(text[pos++]);
            } else if (ch == '"') {
              in_str = false;
            }
            continue;
          }
          if (ch == '\\') {
            size_t look = pos + 1;
            while (look < text.size() &&
                   (text[look] == ' ' || text[look] == '\t' || text[look] == '\r')) {
              ++look;
            }
            if (look < text.size() && text[look] == '\n') {
              pos = look + 1;
              dflt_buf.push_back(' ');
              continue;
            }
          }
          if (ch == '/' && pos + 1 < text.size() && text[pos + 1] == '*') {
            pos += 2;
            while (pos + 1 < text.size() && (text[pos] != '*' || text[pos + 1] != '/')) {
              ++pos;
            }
            pos = (pos + 1 < text.size()) ? (pos + 2) : text.size();
            dflt_buf.push_back(' ');
            continue;
          }
          if (allow_multiline && ch == '/' && pos + 1 < text.size() && text[pos + 1] == '/') {
            pos += 2;
            while (pos < text.size() && text[pos] != '\n') {
              ++pos;
            }
            if (pos < text.size() && text[pos] == '\n') {
              ++pos;
            }
            dflt_buf.push_back(' ');
            continue;
          }
          if (ch == '\n' || ch == '\r') {
            if (allow_multiline) {
              ++pos;
              if (ch == '\r' && pos < text.size() && text[pos] == '\n') {
                ++pos;
              }
              dflt_buf.push_back(' ');
              continue;
            }
            break;
          }
          if (ch == '"') {
            in_str = true;
            dflt_buf.push_back(ch);
          } else if (ch == '(') {
            ++pdepth;
            dflt_buf.push_back(ch);
          } else if (ch == ')') {
            if (pdepth == 0 && bdepth == 0 && kdepth == 0) {
              break;
            }
            if (pdepth > 0) {
              --pdepth;
            }
            dflt_buf.push_back(ch);
          } else if (ch == '{') {
            ++bdepth;
            dflt_buf.push_back(ch);
          } else if (ch == '}') {
            if (bdepth > 0) {
              --bdepth;
            }
            dflt_buf.push_back(ch);
          } else if (ch == '[') {
            ++kdepth;
            dflt_buf.push_back(ch);
          } else if (ch == ']') {
            if (kdepth > 0) {
              --kdepth;
            }
            dflt_buf.push_back(ch);
          } else if (ch == ',' && pdepth == 0 && bdepth == 0 && kdepth == 0) {
            break;
          } else {
            dflt_buf.push_back(ch);
          }
          ++pos;
        }
        dflt = std::string(Trim(dflt_buf));
      }
      def.defaults.push_back(std::move(dflt));
      SkipDefineParamWs(text, pos, allow_multiline);
      if (pos < text.size() && text[pos] == ',') {
        ++pos;
      } else if (pos < text.size() && text[pos] == ')') {
        ++pos;
        closed_params = true;
        break;
      } else {
        break;
      }
    }
    if (!closed_params) {
      (void)ReadLogicalLine(text, pos);
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        sv::Format("unterminated parameter list in `define '{}'", def.name), loc,
                        static_cast<uint32_t>(7 + def.name.size()));
    }
  }

  SkipSpacesNoNewline(text, pos);
  def.body = std::string(Trim(ReadLogicalLine(text, pos)));
  if (options_.diagnostics != nullptr) {
    if (const auto prev = macros_.find(def.name);
        prev != macros_.end() && prev->second->def.body != def.body) {
      Diagnostic w = Diagnostic::MakeWarning(
          DiagnosticCode::kPpRedefinedMacro, sv::Format("macro '{}' redefined", def.name),
          sources_.MakeSpan(loc, static_cast<uint32_t>(7 + def.name.size())));
      if (prev->second->def.def_loc.IsKnown()) {
        w.notes.push_back(DiagnosticNote{
            .message = sv::Format("previous definition of '{}' was here", def.name),
            .span = sources_.MakeSpan(prev->second->def.def_loc,
                                      static_cast<uint32_t>(7 + def.name.size())),
        });
      }
      options_.diagnostics->Emit(std::move(w));
    }
  }
  RecordMacroDef(def);
  auto compiled = std::make_shared<CompiledMacro>();
  compiled->has_backtick = (def.body.find('`') != std::string::npos);
  if (!def.function_like) {
    compiled->self_referencing = true;
  } else if (compiled->has_backtick) {
    std::string needle;
    needle.reserve(1 + def.name.size());
    needle.push_back('`');
    needle.append(def.name);
    compiled->self_referencing = (def.body.find(needle) != std::string::npos);
  }
  std::string key = def.name;
  compiled->def = std::move(def);
  macros_.insert_or_assign(std::move(key), std::move(compiled));
  return OkStatus();
}

Status Preprocessor::ParseTimescale(std::string_view text, size_t& pos, SourceLoc loc,
                                    size_t tok_idx) {
  const std::string line = ReadLogicalLine(text, pos);
  const size_t slash = line.find('/');
  if (slash == std::string::npos) {
    return EmitOrFail(DiagnosticCode::kPpTimescale, "expected '/' in `timescale directive", loc,
                      10);
  }
  auto unit_exp = pp_detail::ParseTimeUnitSpec(std::string_view(line).substr(0, slash), loc);
  if (!unit_exp.has_value()) {
    return EmitOrFail(DiagnosticCode::kPpTimescale, unit_exp.error().message, loc, 10);
  }
  auto prec_exp = pp_detail::ParseTimeUnitSpec(std::string_view(line).substr(slash + 1), loc);
  if (!prec_exp.has_value()) {
    return EmitOrFail(DiagnosticCode::kPpTimescale, prec_exp.error().message, loc, 10);
  }
  if (*prec_exp > *unit_exp) {
    return EmitOrFail(DiagnosticCode::kPpTimescale,
                      "`timescale precision must not be coarser than time unit", loc, 10);
  }
  timescale_ = Timescale{.unit_exp = *unit_exp, .precision_exp = *prec_exp};
  active_timescale_ = timescale_;
  recorded_timescales_.emplace_back(tok_idx, active_timescale_);
  return OkStatus();
}

Result<std::string> Preprocessor::SubstituteMacro(const CompiledMacro& compiled,
                                                  const std::vector<std::string>& args,
                                                  SourceLoc call_loc, uint32_t initial_depth,
                                                  DiagnosticCode* out_err_code) {
  if (!compiled.def.function_like && !compiled.has_backtick) {
    return compiled.def.body;
  }

  struct MacroSubstitutor {
    const decltype(macros_)& macros;
    const PreprocessOptions& options;
    const std::vector<std::string>& outer_active;
    SourceLoc call_loc;
    uint64_t& expansion_count;
    DiagnosticCode* out_err_code = nullptr;
    std::vector<std::string_view> local_active;

    [[nodiscard]] Error MakeErr(DiagnosticCode code, std::string msg) const {
      if (out_err_code != nullptr) {
        *out_err_code = code;
      }
      return Error::Make(ErrorCode::kCompile, std::move(msg), call_loc);
    }

    struct ActiveGuard {
      std::vector<std::string_view>& stack;
      bool active;
      ActiveGuard(std::vector<std::string_view>& s, bool enabled, std::string_view name)
          : stack(s), active(enabled) {
        if (active) {
          stack.push_back(name);
        }
      }
      ~ActiveGuard() noexcept {
        if (active) {
          stack.pop_back();
        }
      }
      ActiveGuard(const ActiveGuard&) = delete;
      ActiveGuard& operator=(const ActiveGuard&) = delete;
    };

    [[nodiscard]] bool IsActiveMacro(std::string_view name) const noexcept {
      for (const std::string& active : outer_active) {
        if (active == name) {
          return true;
        }
      }
      for (const std::string_view active : local_active) {
        if (active == name) {
          return true;
        }
      }
      return false;
    }

    [[nodiscard]] Status CheckSize(size_t sz, std::string_view macro_name) const {
      if (options.max_expanded_bytes > 0 && sz > options.max_expanded_bytes) {
        return std::unexpected(MakeErr(DiagnosticCode::kPpMacroDepth,
                                       sv::Format("expanded macro '`{}' exceeds {} bytes limit",
                                                  macro_name, options.max_expanded_bytes)));
      }
      return OkStatus();
    }

    [[nodiscard]] Status ExpandNestedInMacroStr(const CompiledMacro& target, std::string_view mname,
                                                const std::vector<std::string>& sub_args,
                                                std::string& out, std::string_view owner_name,
                                                uint32_t depth) {
      if (depth >= options.max_macro_depth) {
        return std::unexpected(
            MakeErr(DiagnosticCode::kPpMacroDepth,
                    sv::Format("macro expansion depth exceeded for '`{}'", mname)));
      }
      if (options.max_macro_expansions > 0 && expansion_count >= options.max_macro_expansions) {
        return std::unexpected(MakeErr(DiagnosticCode::kPpMacroDepth,
                                       sv::Format("macro expansion limit ({}) exceeded at '`{}'",
                                                  options.max_macro_expansions, mname)));
      }
      ++expansion_count;
      if (target.self_referencing && IsActiveMacro(mname)) {
        return std::unexpected(
            MakeErr(DiagnosticCode::kPpMacroDepth,
                    sv::Format("recursive macro expansion detected for '`{}'", mname)));
      }
      ActiveGuard guard(local_active, target.self_referencing, mname);
      auto sub = Substitute(target, sub_args, depth + 1);
      if (!sub.has_value()) {
        return std::unexpected(sub.error());
      }
      return AppendInMacroStr(*sub, out, owner_name, depth + 1);
    }

    [[nodiscard]] Status AppendInMacroStr(std::string_view text, std::string& out,
                                          std::string_view owner_name, uint32_t depth) {
      bool in_arg_str = false;
      size_t p = 0;
      while (p < text.size()) {
        SV_RETURN_IF_ERROR(CheckSize(out.size(), owner_name));
        if (in_arg_str) {
          if (text[p] == '`' && p + 3 < text.size() && text[p + 1] == '\\' && text[p + 2] == '`' &&
              text[p + 3] == '"') {
            out.append("\\\"");
            p += 4;
            continue;
          }
          if (text[p] == '`' && p + 2 < text.size() && text[p + 1] == '\\' && text[p + 2] == '"') {
            out.append("\\\"");
            p += 3;
            continue;
          }
          if (text[p] == '`' && p + 1 < text.size() && text[p + 1] == '"') {
            out.append("\\\"");
            p += 2;
            continue;
          }
          if (text[p] == '\\' && p + 1 < text.size()) {
            out.push_back(text[p]);
            out.push_back(text[p + 1]);
            p += 2;
            continue;
          }
          if (text[p] == '"') {
            in_arg_str = false;
            out.append("\\\"");
            ++p;
            continue;
          }
          out.push_back(text[p++]);
          continue;
        }
        if (text[p] == '"' && p + 2 < text.size() && text[p + 1] == '"' && text[p + 2] == '"') {
          out.append("\\\"\\\"\\\"");
          p += 3;
          while (p < text.size()) {
            SV_RETURN_IF_ERROR(CheckSize(out.size(), owner_name));
            if (text[p] == '`' && p + 3 < text.size() && text[p + 1] == '\\' &&
                text[p + 2] == '`' && text[p + 3] == '"') {
              out.append("\\\"");
              p += 4;
            } else if (text[p] == '`' && p + 2 < text.size() && text[p + 1] == '\\' &&
                       text[p + 2] == '"') {
              out.append("\\\"");
              p += 3;
            } else if (text[p] == '`' && p + 1 < text.size() && text[p + 1] == '"') {
              out.append("\\\"");
              p += 2;
            } else if (text[p] == '\\' && p + 1 < text.size()) {
              out.push_back(text[p]);
              out.push_back(text[p + 1]);
              p += 2;
            } else if (text[p] == '"' && p + 2 < text.size() && text[p + 1] == '"' &&
                       text[p + 2] == '"') {
              out.append("\\\"\\\"\\\"");
              p += 3;
              break;
            } else if (text[p] == '"') {
              out.append("\\\"");
              ++p;
            } else {
              out.push_back(text[p++]);
            }
          }
          continue;
        }
        if (text[p] == '"') {
          in_arg_str = true;
          out.append("\\\"");
          ++p;
          continue;
        }
        if (text[p] == '`' && p + 3 < text.size() && text[p + 1] == '\\' && text[p + 2] == '`' &&
            text[p + 3] == '"') {
          out.append("\\\"");
          p += 4;
          continue;
        }
        if (text[p] == '`' && p + 2 < text.size() && text[p + 1] == '\\' && text[p + 2] == '"') {
          out.append("\\\"");
          p += 3;
          continue;
        }
        if (text[p] == '`' && p + 1 < text.size() && text[p + 1] == '`') {
          p += 2;
          continue;
        }
        if (text[p] == '`' && p + 1 < text.size() && text[p + 1] == '"') {
          out.append("\\\"");
          p += 2;
          continue;
        }
        if (text[p] == '\\' && p + 1 < text.size() && text[p + 1] != '`') {
          out.push_back(text[p]);
          out.push_back(text[p + 1]);
          p += 2;
          continue;
        }
        if (text[p] == '`' && p + 1 < text.size() && IsIdentStart(text[p + 1])) {
          size_t mpos = p + 1;
          while (mpos < text.size() && IsIdentCont(text[mpos])) {
            ++mpos;
          }
          const std::string_view mname = text.substr(p + 1, mpos - (p + 1));
          if (const auto mit = macros.find(mname); mit != macros.end()) {
            const CompiledMacro& target = *mit->second;
            if (!target.def.function_like) {
              SV_RETURN_IF_ERROR(ExpandNestedInMacroStr(target, mname, {}, out, owner_name, depth));
              p = mpos;
              continue;
            }
            size_t after_args = mpos;
            std::vector<std::string> sub_args;
            if (ParseMacroCallArgs(text, after_args, sub_args, target.def.params.empty())) {
              SV_RETURN_IF_ERROR(
                  ExpandNestedInMacroStr(target, mname, sub_args, out, owner_name, depth));
              p = after_args;
              continue;
            }
          }
        }
        out.push_back(text[p++]);
      }
      return CheckSize(out.size(), owner_name);
    }

    [[nodiscard]] Result<std::string> Substitute(const CompiledMacro& c,
                                                 const std::vector<std::string>& a,
                                                 uint32_t depth) {
      const MacroDef& def = c.def;
      using Binding = std::pair<std::string_view, std::string_view>;
      std::array<Binding, 16> small_bindings{};
      std::vector<Binding> heap_bindings;
      size_t binding_count = 0;

      auto add_binding = [&](std::string_view param, std::string_view val) {
        if (binding_count < small_bindings.size()) {
          small_bindings[binding_count++] = {param, val};
        } else {
          if (heap_bindings.empty()) {
            heap_bindings.assign(small_bindings.begin(), small_bindings.end());
          }
          heap_bindings.emplace_back(param, val);
          ++binding_count;
        }
      };
      auto find_binding = [&](std::string_view word) noexcept -> std::optional<std::string_view> {
        if (heap_bindings.empty()) {
          for (size_t k = 0; k < binding_count; ++k) {
            if (small_bindings[k].first == word) {
              return small_bindings[k].second;
            }
          }
        } else {
          for (const auto& [param, val] : heap_bindings) {
            if (param == word) {
              return val;
            }
          }
        }
        return std::nullopt;
      };
      auto apply_bindings = [&](std::string_view raw) -> Result<std::string> {
        if (binding_count == 0 && raw.find("``") == std::string_view::npos) {
          SV_RETURN_IF_ERROR(CheckSize(raw.size(), def.name));
          return std::string(raw);
        }
        // `apply_bindings` is only called for nested macro call arguments inside `` `" ... `" ``,
        // where plain `"` does not suppress parameter substitution and `\<non-backtick>` escapes
        // (such as `\n`, `\t`, `\\`) must be preserved intact before identifier lookup.
        std::string res;
        res.reserve(raw.size());
        size_t k = 0;
        while (k < raw.size()) {
          if (raw[k] == '`' && k + 3 < raw.size() && raw[k + 1] == '\\' && raw[k + 2] == '`' &&
              raw[k + 3] == '"') {
            res.append(raw.substr(k, 4));
            k += 4;
            SV_RETURN_IF_ERROR(CheckSize(res.size(), def.name));
            continue;
          }
          if (raw[k] == '`' && k + 2 < raw.size() && raw[k + 1] == '\\' && raw[k + 2] == '"') {
            res.append(raw.substr(k, 3));
            k += 3;
            SV_RETURN_IF_ERROR(CheckSize(res.size(), def.name));
            continue;
          }
          if (raw[k] == '`' && k + 1 < raw.size() && raw[k + 1] == '`') {
            k += 2;
            continue;
          }
          if (raw[k] == '`' && k + 1 < raw.size() && raw[k + 1] == '"') {
            res.append("`\"");
            k += 2;
            SV_RETURN_IF_ERROR(CheckSize(res.size(), def.name));
            continue;
          }
          if (raw[k] == '\\' && k + 1 < raw.size() && raw[k + 1] != '`') {
            res.push_back(raw[k]);
            res.push_back(raw[k + 1]);
            k += 2;
            SV_RETURN_IF_ERROR(CheckSize(res.size(), def.name));
            continue;
          }
          if (IsIdentStart(raw[k])) {
            const size_t st = k;
            while (k < raw.size() && IsIdentCont(raw[k])) {
              ++k;
            }
            const std::string_view w = raw.substr(st, k - st);
            if (const auto b = find_binding(w); b.has_value()) {
              res.append(*b);
            } else {
              res.append(w);
            }
            SV_RETURN_IF_ERROR(CheckSize(res.size(), def.name));
            continue;
          }
          res.push_back(raw[k++]);
          SV_RETURN_IF_ERROR(CheckSize(res.size(), def.name));
        }
        SV_RETURN_IF_ERROR(CheckSize(res.size(), def.name));
        return res;
      };

      if (def.function_like) {
        if (a.size() > def.params.size()) {
          return std::unexpected(
              MakeErr(DiagnosticCode::kPpMacroArgs,
                      sv::Format("macro '`{}' expects at most {} arguments, got {}", def.name,
                                 def.params.size(), a.size())));
        }
        for (size_t idx = 0; idx < def.params.size(); ++idx) {
          if (idx < a.size() && !a[idx].empty()) {
            add_binding(def.params[idx], a[idx]);
          } else if (idx < def.defaults.size() && def.defaults[idx].has_value()) {
            add_binding(def.params[idx], *def.defaults[idx]);
          } else if (idx < a.size()) {
            add_binding(def.params[idx], std::string_view{});
          } else {
            return std::unexpected(MakeErr(DiagnosticCode::kPpMacroArgs,
                                           sv::Format("macro '`{}' expects {} arguments, got {}",
                                                      def.name, def.params.size(), a.size())));
          }
        }
      } else if (!c.has_backtick) {
        return def.body;
      }

      // Replace identifier tokens matching parameters, strip ` `` ` token-pasting,
      // turn `` `" `` into `"` and `` `\`" `` into `\"`, escape embedded plain `"`
      // inside `` `" ... `" ``, expand nested macros inside `` `" ... `" ``, and
      // preserve plain `"..."` literals outside `` `" ... `" `` without substitution
      // (IEEE 1800-2023 §22.5.1).
      std::string out;
      out.reserve(def.body.size() + 32);
      size_t i = 0;
      bool in_plain_str = false;
      bool in_macro_str = false;
      const std::string_view body = def.body;
      auto try_expand_nested_at = [&](size_t& pos) -> Result<bool> {
        size_t mpos = pos + 1;
        while (mpos < body.size() && IsIdentCont(body[mpos])) {
          ++mpos;
        }
        const std::string_view mname = body.substr(pos + 1, mpos - (pos + 1));
        if (const auto mit = macros.find(mname); mit != macros.end()) {
          const CompiledMacro& target = *mit->second;
          if (!target.def.function_like) {
            SV_RETURN_IF_ERROR(ExpandNestedInMacroStr(target, mname, {}, out, def.name, depth));
            pos = mpos;
            return true;
          }
          size_t after_args = mpos;
          std::vector<std::string> sub_args;
          if (ParseMacroCallArgs(body, after_args, sub_args, target.def.params.empty())) {
            size_t total_arg_bytes = 0;
            for (std::string& sa : sub_args) {
              auto bound_arg = apply_bindings(sa);
              if (!bound_arg.has_value()) {
                return std::unexpected(bound_arg.error());
              }
              sa = std::move(*bound_arg);
              total_arg_bytes += sa.size();
              SV_RETURN_IF_ERROR(CheckSize(total_arg_bytes, def.name));
            }
            SV_RETURN_IF_ERROR(
                ExpandNestedInMacroStr(target, mname, sub_args, out, def.name, depth));
            pos = after_args;
            return true;
          }
        }
        return false;
      };
      while (i < body.size()) {
        if (in_plain_str) {
          const char ch = body[i++];
          out.push_back(ch);
          if (ch == '\\' && i < body.size()) {
            out.push_back(body[i++]);
          } else if (ch == '"') {
            in_plain_str = false;
          }
          continue;
        }
        if (body[i] == '`' && i + 3 < body.size() && body[i + 1] == '\\' && body[i + 2] == '`' &&
            body[i + 3] == '"') {
          out.append("\\\"");
          i += 4;
          continue;
        }
        if (body[i] == '`' && i + 2 < body.size() && body[i + 1] == '\\' && body[i + 2] == '"') {
          out.append("\\\"");
          i += 3;
          continue;
        }
        if (body[i] == '`' && i + 1 < body.size() && body[i + 1] == '`') {
          i += 2;
          continue;
        }
        if (body[i] == '`' && i + 1 < body.size() && body[i + 1] == '"') {
          in_macro_str = !in_macro_str;
          out.push_back('"');
          i += 2;
          continue;
        }
        if (in_macro_str && body[i] == '`' && i + 1 < body.size() && IsIdentStart(body[i + 1])) {
          SV_ASSIGN_OR_RETURN(const bool expanded, try_expand_nested_at(i));
          if (expanded) {
            continue;
          }
        }
        if (in_macro_str && body[i] == '\\' && i + 1 < body.size() && body[i + 1] != '`') {
          out.push_back(body[i]);
          out.push_back(body[i + 1]);
          i += 2;
          SV_RETURN_IF_ERROR(CheckSize(out.size(), def.name));
          continue;
        }
        if (in_macro_str && body[i] == '"' && i + 2 < body.size() && body[i + 1] == '"' &&
            body[i + 2] == '"') {
          out.append("\\\"\\\"\\\"");
          i += 3;
          SV_RETURN_IF_ERROR(CheckSize(out.size(), def.name));
          while (i < body.size()) {
            if (body[i] == '"' && i + 2 < body.size() && body[i + 1] == '"' && body[i + 2] == '"') {
              out.append("\\\"\\\"\\\"");
              i += 3;
              SV_RETURN_IF_ERROR(CheckSize(out.size(), def.name));
              break;
            }
            if (body[i] == '`' && i + 3 < body.size() && body[i + 1] == '\\' &&
                body[i + 2] == '`' && body[i + 3] == '"') {
              out.append("\\\"");
              i += 4;
            } else if (body[i] == '`' && i + 2 < body.size() && body[i + 1] == '\\' &&
                       body[i + 2] == '"') {
              out.append("\\\"");
              i += 3;
            } else if (body[i] == '`' && i + 1 < body.size() && body[i + 1] == '`') {
              i += 2;
            } else if (body[i] == '`' && i + 1 < body.size() && body[i + 1] == '"') {
              out.append("\\\"");
              i += 2;
            } else if (body[i] == '`' && i + 1 < body.size() && IsIdentStart(body[i + 1])) {
              SV_ASSIGN_OR_RETURN(const bool expanded, try_expand_nested_at(i));
              if (!expanded) {
                out.push_back(body[i++]);
              }
            } else if (body[i] == '\\' && i + 1 < body.size() && body[i + 1] != '`') {
              out.push_back(body[i]);
              out.push_back(body[i + 1]);
              i += 2;
            } else if (body[i] == '"') {
              out.append("\\\"");
              ++i;
            } else if (IsIdentStart(body[i])) {
              const size_t start = i;
              while (i < body.size() && IsIdentCont(body[i])) {
                ++i;
              }
              const std::string_view word = body.substr(start, i - start);
              if (const auto bound = find_binding(word); bound.has_value()) {
                SV_RETURN_IF_ERROR(AppendInMacroStr(*bound, out, def.name, depth));
              } else {
                out.append(word);
              }
            } else {
              out.push_back(body[i++]);
            }
            SV_RETURN_IF_ERROR(CheckSize(out.size(), def.name));
          }
          continue;
        }
        if (in_macro_str && body[i] == '"') {
          out.append("\\\"");
          ++i;
          continue;
        }
        if (body[i] == '"' && !in_macro_str) {
          in_plain_str = true;
          out.push_back('"');
          ++i;
          continue;
        }
        if (IsIdentStart(body[i])) {
          const size_t start = i;
          while (i < body.size() && IsIdentCont(body[i])) {
            ++i;
          }
          const std::string_view word = body.substr(start, i - start);
          if (const auto bound = find_binding(word); bound.has_value()) {
            if (in_macro_str) {
              SV_RETURN_IF_ERROR(AppendInMacroStr(*bound, out, def.name, depth));
            } else {
              out.append(*bound);
            }
          } else {
            out.append(word);
          }
          SV_RETURN_IF_ERROR(CheckSize(out.size(), def.name));
          continue;
        }
        out.push_back(body[i++]);
        SV_RETURN_IF_ERROR(CheckSize(out.size(), def.name));
      }
      SV_RETURN_IF_ERROR(CheckSize(out.size(), def.name));
      return out;
    }
  };

  MacroSubstitutor substitutor{
      .macros = macros_,
      .options = options_,
      .outer_active = active_macros_,
      .call_loc = call_loc,
      .expansion_count = macro_expansion_count_,
      .out_err_code = out_err_code,
      .local_active = {},
  };
  if (compiled.self_referencing) {
    substitutor.local_active.push_back(compiled.def.name);
  }
  return substitutor.Substitute(compiled, args, initial_depth);
}

}  // namespace sv::syntax
