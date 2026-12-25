/// @file
/// @brief EDA `-f` / `-F` / `+incdir+` / `+define+` filelist parser and resolver.
///
/// Invariant: enforces include-cycle detection and depth caps when expanding nested filelists.

#include "sv/query/filelist.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <sstream>
#include <unordered_set>
#include <utility>

#include "sv/base/format.hpp"

namespace sv::query {
namespace {

[[nodiscard]] std::string NormalizePath(std::string_view raw) {
  if (raw.empty()) {
    return {};
  }
  const std::filesystem::path p(raw);
  std::string s = sv::NormalizeVfsPath(p.lexically_normal().generic_string());
  while (s.size() > 2 && s.ends_with("/.")) {
    s.erase(s.size() - 2);
  }
  if (s.size() > 1 && s.back() == '/') {
    s.pop_back();
  }
  return s;
}

[[nodiscard]] std::string UnquoteIfWrapped(std::string_view raw) {
  if (raw.size() >= 2 &&
      ((raw.front() == '"' && raw.back() == '"') || (raw.front() == '\'' && raw.back() == '\''))) {
    const char q = raw.front();
    const std::string_view inner = raw.substr(1, raw.size() - 2);
    if (q == '\'') {
      return std::string(inner);
    }
    std::string out;
    out.reserve(inner.size());
    for (size_t i = 0; i < inner.size(); ++i) {
      if (inner[i] == '\\' && i + 1 < inner.size() &&
          (inner[i + 1] == '"' || inner[i + 1] == '\\')) {
        out.push_back(inner[i + 1]);
        ++i;
      } else {
        out.push_back(inner[i]);
      }
    }
    return out;
  }
  return std::string(raw);
}

[[nodiscard]] std::string ResolvePath(std::string_view raw, std::string_view base_dir) {
  const std::string unquoted = UnquoteIfWrapped(raw);
  if (unquoted.empty()) {
    return {};
  }
  const std::filesystem::path p(unquoted);
  if (p.is_absolute() || base_dir.empty() || base_dir == ".") {
    return NormalizePath(unquoted);
  }
  return NormalizePath((std::filesystem::path(base_dir) / p).generic_string());
}

[[nodiscard]] std::string CanonicalCycleKey(const std::string& resolved,
                                            const sv::VfsSnapshot* vfs) {
  if (resolved.empty() || (vfs != nullptr && vfs->Exists(resolved))) {
    return resolved;
  }
  std::error_code ec;
  const std::filesystem::path canon =
      std::filesystem::weakly_canonical(std::filesystem::path(resolved), ec);
  if (!ec && !canon.empty()) {
    return NormalizePath(canon.generic_string());
  }
  return resolved;
}

[[nodiscard]] std::string ParentDirOf(std::string_view path) {
  const std::filesystem::path parent = std::filesystem::path(path).parent_path();
  if (parent.empty()) {
    return {};
  }
  return NormalizePath(parent.generic_string());
}

[[nodiscard]] DiagnosticSpan MakeSpan(std::string_view file, uint32_t line) {
  return DiagnosticSpan{
      .file_id = 0,
      .file_path = std::string(file),
      .line = line,
      .column = 1,
      .length = 1,
  };
}

struct FilelistToken {
  std::string text;
  uint32_t line = 1;
};

[[nodiscard]] std::vector<FilelistToken> TokenizeFilelist(std::string_view content,
                                                          std::string_view origin_file,
                                                          std::vector<Diagnostic>& diags) {
  std::vector<FilelistToken> tokens;
  std::string cur;
  bool in_token = false;
  uint32_t tok_line = 1;
  uint32_t line = 1;

  auto flush = [&]() {
    if (in_token) {
      tokens.push_back(FilelistToken{.text = std::move(cur), .line = tok_line});
      cur.clear();
      in_token = false;
    }
  };

  size_t i = 0;
  const size_t n = content.size();
  while (i < n) {
    const char ch = content[i];

    // Line continuation `\` followed by `\n` or `\r\n`.
    if (ch == '\\' && i + 1 < n &&
        (content[i + 1] == '\n' ||
         (content[i + 1] == '\r' && i + 2 < n && content[i + 2] == '\n'))) {
      i += (content[i + 1] == '\r') ? 3u : 2u;
      ++line;
      continue;
    }

    // Backslash-escaped horizontal whitespace (`\ ` or `\t`).
    if (ch == '\\' && i + 1 < n && (content[i + 1] == ' ' || content[i + 1] == '\t')) {
      if (!in_token) {
        in_token = true;
        tok_line = line;
      }
      cur.push_back(content[i + 1]);
      i += 2;
      continue;
    }

    // Line comments: `// ...` or `# ...` ONLY when not inside a token.
    if (!in_token && ((ch == '/' && i + 1 < n && content[i + 1] == '/') || ch == '#')) {
      while (i < n && content[i] != '\n') {
        ++i;
      }
      continue;
    }

    // Block comment `/* ... */` ONLY when not inside a token.
    if (!in_token && ch == '/' && i + 1 < n && content[i + 1] == '*') {
      const uint32_t start_line = line;
      i += 2;
      bool closed = false;
      while (i < n) {
        if (content[i] == '\n') {
          ++line;
        }
        if (content[i] == '*' && i + 1 < n && content[i + 1] == '/') {
          i += 2;
          closed = true;
          break;
        }
        ++i;
      }
      if (!closed) {
        diags.push_back(Diagnostic::MakeError(DiagnosticCode::kCliUsage,
                                              "unterminated '/*' comment in filelist",
                                              MakeSpan(origin_file, start_line)));
      }
      continue;
    }

    // Double-quoted or token-start single-quoted path / argument.
    // Strip outer quotes when starting a fresh token; preserve inner double quotes inside an
    // active token (e.g. `+define+NAME="hello"` or `+incdir+"/opt/g++/inc"`). Mid-token `'`
    // stays literal so SV sized literals (`4'b1x01`, `8'hFF`, `'0`) are never swallowed.
    if (ch == '"' || (ch == '\'' && !in_token)) {
      const char quote = ch;
      const bool preserve_quotes = in_token;
      if (!in_token) {
        in_token = true;
        tok_line = line;
      }
      if (preserve_quotes) {
        cur.push_back(quote);
      }
      const uint32_t start_line = line;
      ++i;
      bool closed = false;
      while (i < n) {
        const char qc = content[i];
        if (qc == '\n') {
          ++line;
        }
        if (quote == '"' && qc == '\\' && i + 1 < n &&
            (content[i + 1] == '"' || content[i + 1] == '\\')) {
          if (preserve_quotes) {
            cur.push_back(qc);
          }
          cur.push_back(content[i + 1]);
          i += 2;
          continue;
        }
        if (qc == quote) {
          if (preserve_quotes) {
            cur.push_back(quote);
          }
          ++i;
          closed = true;
          break;
        }
        cur.push_back(qc);
        ++i;
      }
      if (!closed) {
        diags.push_back(Diagnostic::MakeError(DiagnosticCode::kCliUsage,
                                              "unterminated quoted string in filelist",
                                              MakeSpan(origin_file, start_line)));
      }
      continue;
    }

    if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
      flush();
      if (ch == '\n') {
        ++line;
      }
      ++i;
      continue;
    }

    if (!in_token) {
      in_token = true;
      tok_line = line;
    }
    cur.push_back(ch);
    ++i;
  }
  flush();
  return tokens;
}

[[nodiscard]] std::optional<std::string> LookupEnv(const FilelistParseOptions& opts,
                                                   std::string_view name) {
  if (opts.env_lookup) {
    return opts.env_lookup(name);
  }
  const std::string key(name);
  if (const char* val = std::getenv(key.c_str()); val != nullptr) {
    return std::string(val);
  }
  return std::nullopt;
}

[[nodiscard]] std::string ExpandEnvVars(std::string_view raw, const FilelistParseOptions& opts,
                                        std::vector<Diagnostic>& diags,
                                        std::string_view origin_file, uint32_t line) {
  std::string out;
  out.reserve(raw.size());
  size_t i = 0;
  const size_t n = raw.size();
  while (i < n) {
    if (raw[i] != '$') {
      out.push_back(raw[i]);
      ++i;
      continue;
    }
    if (i + 1 < n && raw[i + 1] == '$') {
      out.push_back('$');
      i += 2;
      continue;
    }
    if (i + 1 < n && (raw[i + 1] == '{' || raw[i + 1] == '(')) {
      const char open = raw[i + 1];
      const char close_ch = (open == '{') ? '}' : ')';
      const size_t close = raw.find(close_ch, i + 2);
      if (close == std::string_view::npos) {
        diags.push_back(Diagnostic::MakeWarning(DiagnosticCode::kCliUsage,
                                                open == '{'
                                                    ? "unterminated '${...}' variable in filelist"
                                                    : "unterminated '$(...)' variable in filelist",
                                                MakeSpan(origin_file, line)));
        out.push_back('$');
        ++i;
        continue;
      }
      const std::string_view var = raw.substr(i + 2, close - (i + 2));
      if (auto val = LookupEnv(opts, var); val.has_value()) {
        out.append(*val);
      } else {
        diags.push_back(Diagnostic::MakeWarning(
            DiagnosticCode::kCliUsage,
            open == '{' ? sv::Format("undefined environment variable '${{{}}}'", var)
                        : sv::Format("undefined environment variable '$({})'", var),
            MakeSpan(origin_file, line)));
      }
      i = close + 1;
      continue;
    }
    if (i + 1 < n &&
        (std::isalpha(static_cast<unsigned char>(raw[i + 1])) != 0 || raw[i + 1] == '_')) {
      size_t end = i + 2;
      while (end < n &&
             (std::isalnum(static_cast<unsigned char>(raw[end])) != 0 || raw[end] == '_')) {
        ++end;
      }
      const std::string_view var = raw.substr(i + 1, end - (i + 1));
      if (auto val = LookupEnv(opts, var); val.has_value()) {
        out.append(*val);
      } else {
        diags.push_back(Diagnostic::MakeWarning(
            DiagnosticCode::kCliUsage, sv::Format("undefined environment variable '${}'", var),
            MakeSpan(origin_file, line)));
      }
      i = end;
      continue;
    }
    out.push_back('$');
    ++i;
  }
  return out;
}

[[nodiscard]] Result<std::string> ReadFilelistContent(std::string_view path,
                                                      const sv::VfsSnapshot* vfs) {
  if (vfs != nullptr) {
    if (auto content = vfs->ReadFile(path); content.has_value()) {
      return std::string(*content);
    }
  }
  std::ifstream in{std::filesystem::path(path), std::ios::binary};
  if (!in.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("failed to open filelist '{}'", path)));
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

enum class PlusSplitMode : uint8_t {
  kGeneric = 0,
  kIncdir = 1,
  kDefine = 2,
};

[[nodiscard]] bool IsIdentStart(char ch) noexcept {
  return std::isalpha(static_cast<unsigned char>(ch)) != 0 || ch == '_';
}

void SplitPlusValues(std::string_view rest, PlusSplitMode mode, auto&& on_item) {
  std::string cur;
  cur.reserve(rest.size());
  char quote = 0;
  int paren_depth = 0;
  bool has_eq = false;

  auto flush = [&]() {
    if (!cur.empty()) {
      on_item(std::string_view(cur));
      cur.clear();
    }
    has_eq = false;
  };

  size_t i = 0;
  const size_t n = rest.size();
  while (i < n) {
    const char ch = rest[i];

    // Escaped literal `\+` never splits (outside quotes).
    if (quote == 0 && ch == '\\' && i + 1 < n && rest[i + 1] == '+') {
      cur.push_back('+');
      i += 2;
      continue;
    }

    if (quote != 0) {
      if (quote == '"' && ch == '\\' && i + 1 < n) {
        cur.push_back(ch);
        cur.push_back(rest[i + 1]);
        i += 2;
        continue;
      }
      if (ch == quote) {
        quote = 0;
      }
      cur.push_back(ch);
      ++i;
      continue;
    }

    if (ch == '"' || (ch == '\'' && mode != PlusSplitMode::kDefine && cur.empty())) {
      quote = ch;
      cur.push_back(ch);
      ++i;
      continue;
    }
    if (ch == '(') {
      ++paren_depth;
      cur.push_back(ch);
      ++i;
      continue;
    }
    if (ch == ')') {
      if (paren_depth > 0) {
        --paren_depth;
      }
      cur.push_back(ch);
      ++i;
      continue;
    }
    if (ch == '=' && paren_depth == 0) {
      has_eq = true;
      cur.push_back(ch);
      ++i;
      continue;
    }

    if (ch == '+' && paren_depth == 0) {
      if (mode == PlusSplitMode::kIncdir && !cur.empty() && i + 1 < n && rest[i + 1] == '+') {
        // Preserve `++` inside directory paths (e.g. `/opt/g++/inc`).
        cur.append("++");
        i += 2;
        continue;
      }
      if (mode == PlusSplitMode::kDefine && has_eq && i + 1 < n && rest[i + 1] != '+' &&
          !IsIdentStart(rest[i + 1])) {
        // Keep arithmetic `+` in macro RHS (e.g. `+define+EXPR=1+2`), while splitting
        // `+define+A=1+B=2` where the next segment begins with a valid identifier and
        // treating consecutive `++` (e.g. from `$EMPTY`) as separators.
        cur.push_back(ch);
        ++i;
        continue;
      }
      flush();
      ++i;
      continue;
    }

    cur.push_back(ch);
    ++i;
  }
  flush();
}

void AddDefineEntry(std::string_view entry, FilelistResult& result) {
  if (entry.empty()) {
    return;
  }
  const size_t eq = entry.find('=');
  if (eq == std::string_view::npos) {
    result.defines.insert_or_assign(std::string(entry), std::string{});
  } else {
    const std::string_view key = entry.substr(0, eq);
    const std::string_view val = entry.substr(eq + 1);
    if (!key.empty()) {
      result.defines.insert_or_assign(std::string(key), std::string(val));
    }
  }
}

void AddParamOverride(std::string_view raw, FilelistResult& result, std::string_view origin_file,
                      uint32_t line) {
  const size_t eq = raw.find('=');
  if (eq == std::string_view::npos || eq == 0) {
    result.diagnostics.push_back(Diagnostic::MakeError(
        DiagnosticCode::kCliUsage, sv::Format("parameter override needs 'K=V': '{}'", raw),
        MakeSpan(origin_file, line)));
    return;
  }
  result.param_overrides.emplace_back(std::string(raw.substr(0, eq)),
                                      std::string(raw.substr(eq + 1)));
}

void AddUnique(std::vector<std::string>& vec, std::string value) {
  if (!value.empty() && std::ranges::find(vec, value) == vec.end()) {
    vec.push_back(std::move(value));
  }
}

void AddNonEmpty(std::vector<std::string>& vec, std::string value) {
  if (!value.empty()) {
    vec.push_back(std::move(value));
  }
}

void AddSdfSpec(std::vector<std::string>& dst, std::string_view prefix, std::string_view raw_spec) {
  const std::string spec = UnquoteIfWrapped(raw_spec);
  if (spec.empty()) {
    return;
  }
  if (prefix.empty() || spec.starts_with(prefix)) {
    dst.push_back(spec);
  } else {
    dst.push_back(sv::Format("{}{}", prefix, spec));
  }
}

[[nodiscard]] bool IsSafeZeroArgSwitch(std::string_view tok) noexcept {
  return tok == "-full64" || tok == "-64bit" || tok == "-kdb" || tok == "-lca" ||
         tok == "-linedebug" || tok == "-debug_all" || tok.starts_with("-debug_access") ||
         tok == "--timing" || tok == "-R" || tok == "-c" || tok == "-compile" ||
         tok == "-licqueue" || tok == "-licwait" || tok == "-uvmnoautocompile" ||
         tok == "-maxdelays" || tok == "-mindelays" || tok == "-typdelays" || tok == "-nospecify" ||
         tok == "-notimingchecks" || tok == "-covoverwrite" || tok.starts_with("-Mdir=") ||
         tok.starts_with("-access+");
}

[[nodiscard]] bool IsSafeOneArgSwitch(std::string_view tok) noexcept {
  return tok == "-access" || tok == "-cm" || tok == "-cm_dir" || tok == "-cm_name" ||
         tok == "-coverage" || tok == "-covtest" || tok == "-Mdir";
}

[[nodiscard]] bool IsLrmEditionSwitch(std::string_view tok) noexcept {
  return tok == "-sverilog" || tok == "-sv" || tok == "-sv09" || tok == "-sv12" || tok == "-sv17" ||
         tok == "-sv23" || tok == "+v2k" || tok == "-v95" || tok == "-v2001";
}

void ApplyNtbOpts(std::string_view val, FilelistResult& result) {
  if (val.starts_with("uvm-2020") || val.starts_with("uvm-ieee")) {
    result.enable_uvm = true;
    result.enable_uvm_2020 = true;
  } else if (val.starts_with("uvm")) {
    result.enable_uvm = true;
  } else if (!val.empty()) {
    result.extra_flags.push_back(sv::Format("-ntb_opts {}", val));
  }
}

void SetIfNonEmpty(std::optional<std::string>& dst, std::string value) {
  if (!value.empty()) {
    dst = std::move(value);
  }
}

[[nodiscard]] std::optional<std::string_view> StripEqPrefix(
    std::string_view tok, std::initializer_list<std::string_view> prefixes) noexcept {
  for (const std::string_view pfx : prefixes) {
    if (tok.starts_with(pfx)) {
      return tok.substr(pfx.size());
    }
  }
  return std::nullopt;
}

class FilelistParserState {
 public:
  FilelistParserState(FilelistParseOptions opts, FilelistResult& result)
      : opts_(std::move(opts)), result_(result) {}

  void ProcessTokens(std::span<const FilelistToken> tokens, std::string_view origin_file,
                     std::string initial_base, std::string initial_cwd, uint32_t depth) {
    std::string cur_base = std::move(initial_base);
    std::string cur_cwd = std::move(initial_cwd);

    for (size_t i = 0; i < tokens.size(); ++i) {
      const uint32_t line = tokens[i].line;
      const std::string_view raw_tok = tokens[i].text;
      if (raw_tok.starts_with("+incdir+")) {
        SplitPlusValues(raw_tok.substr(8), PlusSplitMode::kIncdir, [&](std::string_view raw_seg) {
          const std::string expanded =
              ExpandEnvVars(raw_seg, opts_, result_.diagnostics, origin_file, line);
          if (expanded.empty()) {
            return;
          }
          if (expanded != raw_seg && expanded.find('+') != std::string::npos) {
            SplitPlusValues(expanded, PlusSplitMode::kIncdir, [&](std::string_view d) {
              AddNonEmpty(result_.include_dirs, ResolvePath(d, cur_base));
            });
          } else {
            AddNonEmpty(result_.include_dirs, ResolvePath(expanded, cur_base));
          }
        });
        continue;
      }
      const std::string tok = ExpandEnvVars(raw_tok, opts_, result_.diagnostics, origin_file, line);

      auto next_val = [&](std::string_view flag) -> std::optional<std::string> {
        if (i + 1 >= tokens.size()) {
          result_.diagnostics.push_back(Diagnostic::MakeError(
              DiagnosticCode::kCliUsage, sv::Format("'{}' requires an argument", flag),
              MakeSpan(origin_file, line)));
          return std::nullopt;
        }
        ++i;
        return ExpandEnvVars(tokens[i].text, opts_, result_.diagnostics, origin_file,
                             tokens[i].line);
      };

      // Matches either exact 2-token flag (`-k <val>`) or attached `=` form (`-k=<val>`).
      auto match_kv = [&](std::initializer_list<std::string_view> flags,
                          std::optional<std::string>& out) -> bool {
        for (const std::string_view f : flags) {
          if (tok == f) {
            out = next_val(tok);
            return true;
          }
          if (tok.size() > f.size() && tok.starts_with(f) && tok[f.size()] == '=') {
            out = tok.substr(f.size() + 1u);
            return true;
          }
        }
        return false;
      };

      std::optional<std::string> arg_val;
      if (tok == "-C") {
        if (auto dir = next_val(tok); dir.has_value()) {
          if (std::string resolved = ResolvePath(*dir, cur_base); !resolved.empty()) {
            cur_base = resolved;
            cur_cwd = std::move(resolved);
          }
        }
      } else if (tok == "-f" || tok == "-F") {
        const bool rel = (tok == "-F");
        if (auto fpath = next_val(tok); fpath.has_value()) {
          if (const std::string resolved = ResolvePath(*fpath, cur_base); !resolved.empty()) {
            ParseNestedFile(resolved, rel, cur_cwd, depth + 1u, origin_file, line);
          }
        }
      } else if (tok.starts_with("+incdir+")) {
        SplitPlusValues(std::string_view(tok).substr(8), PlusSplitMode::kIncdir,
                        [&](std::string_view d) {
                          AddNonEmpty(result_.include_dirs, ResolvePath(d, cur_base));
                        });
      } else if (tok == "-I" || tok == "-incdir") {
        if (auto dir = next_val(tok); dir.has_value()) {
          AddNonEmpty(result_.include_dirs, ResolvePath(*dir, cur_base));
        }
      } else if (tok.starts_with("-I") && tok.size() > 2) {
        AddNonEmpty(result_.include_dirs, ResolvePath(std::string_view(tok).substr(2), cur_base));
      } else if (tok.starts_with("+define+")) {
        SplitPlusValues(std::string_view(tok).substr(8), PlusSplitMode::kDefine,
                        [&](std::string_view def) { AddDefineEntry(def, result_); });
      } else if (tok == "-D") {
        if (auto def = next_val(tok); def.has_value()) {
          AddDefineEntry(*def, result_);
        }
      } else if (tok.starts_with("-D") && tok.size() > 2) {
        AddDefineEntry(std::string_view(tok).substr(2), result_);
      } else if (tok == "-v") {
        if (auto lf = next_val(tok); lf.has_value()) {
          AddNonEmpty(result_.lib_files, ResolvePath(*lf, cur_base));
        }
      } else if (tok == "-y") {
        if (auto ld = next_val(tok); ld.has_value()) {
          AddNonEmpty(result_.lib_dirs, ResolvePath(*ld, cur_base));
        }
      } else if (tok.starts_with("+libext+")) {
        SplitPlusValues(
            std::string_view(tok).substr(8), PlusSplitMode::kGeneric,
            [&](std::string_view ext) { AddUnique(result_.lib_exts, UnquoteIfWrapped(ext)); });
      } else if (tok == "-libmap" || tok == "--libmap") {
        if (auto lm = next_val(tok); lm.has_value()) {
          AddNonEmpty(result_.lib_maps, ResolvePath(*lm, cur_base));
        }
      } else if (tok == "-mfcu" || tok == "--single-unit") {
        result_.compilation_unit_mode = CompilationUnitMode::kMultiFile;
      } else if (tok == "-sfcu" || tok == "--separate-units") {
        result_.compilation_unit_mode = CompilationUnitMode::kSingleFile;
      } else if (match_kv({"-timescale", "--timescale"}, arg_val)) {
        if (arg_val.has_value()) {
          SetIfNonEmpty(result_.timescale, UnquoteIfWrapped(*arg_val));
        }
      } else if (match_kv({"-override_timescale", "--override_timescale"}, arg_val)) {
        if (arg_val.has_value()) {
          SetIfNonEmpty(result_.override_timescale, UnquoteIfWrapped(*arg_val));
        }
      } else if (tok == "-uvm" || tok == "--uvm") {
        result_.enable_uvm = true;
      } else if (tok == "-uvm-2020" || tok == "--uvm-2020") {
        result_.enable_uvm = true;
        result_.enable_uvm_2020 = true;
      } else if (tok == "-uvm-ms" || tok == "--uvm-ms") {
        result_.enable_uvm = true;
        result_.enable_uvm_ms = true;
      } else if (match_kv({"-uvmhome"}, arg_val)) {
        if (arg_val.has_value()) {
          SetIfNonEmpty(result_.uvm_home, ResolvePath(*arg_val, cur_base));
        }
      } else if (match_kv({"-ntb_opts"}, arg_val)) {
        if (arg_val.has_value()) {
          ApplyNtbOpts(UnquoteIfWrapped(*arg_val), result_);
        }
      } else if (match_kv({"-top", "--top", "-top-module", "--top-module"}, arg_val)) {
        if (arg_val.has_value()) {
          AddNonEmpty(result_.top_modules, UnquoteIfWrapped(*arg_val));
        }
      } else if (tok == "-G") {
        if (auto ov = next_val(tok); ov.has_value()) {
          AddParamOverride(*ov, result_, origin_file, line);
        }
      } else if (tok.starts_with("-G") && tok.size() > 2) {
        AddParamOverride(std::string_view(tok).substr(2), result_, origin_file, line);
      } else if (tok.starts_with("-pvalue+")) {
        AddParamOverride(std::string_view(tok).substr(8), result_, origin_file, line);
      } else if (tok == "-sv_lib") {
        if (auto lib = next_val(tok); lib.has_value()) {
          std::string unq = UnquoteIfWrapped(*lib);
          if (!unq.empty()) {
            const bool has_sep =
                (unq.find('/') != std::string::npos) || (unq.find('\\') != std::string::npos);
            result_.sv_libs.push_back(has_sep ? ResolvePath(unq, cur_base) : std::move(unq));
          }
        }
      } else if (tok == "-sv_root") {
        if (auto dir = next_val(tok); dir.has_value()) {
          SetIfNonEmpty(result_.sv_root, ResolvePath(*dir, cur_base));
        }
      } else if (tok == "-sv_liblist") {
        if (auto f = next_val(tok); f.has_value()) {
          AddNonEmpty(result_.sv_liblists, ResolvePath(*f, cur_base));
        }
      } else if (tok == "-L") {
        if (auto lib = next_val(tok); lib.has_value()) {
          AddNonEmpty(result_.lib_search_order, UnquoteIfWrapped(*lib));
        }
      } else if (tok.starts_with("-L") && tok.size() > 2) {
        AddNonEmpty(result_.lib_search_order, UnquoteIfWrapped(std::string_view(tok).substr(2)));
      } else if (tok == "-work") {
        if (auto lib = next_val(tok); lib.has_value()) {
          SetIfNonEmpty(result_.work_lib, UnquoteIfWrapped(*lib));
        }
      } else if (match_kv({"-config", "--config"}, arg_val)) {
        if (arg_val.has_value()) {
          SetIfNonEmpty(result_.config_name, UnquoteIfWrapped(*arg_val));
        }
      } else if (IsLrmEditionSwitch(tok)) {
        result_.lrm_edition = tok.substr(1);
      } else if (tok == "-xprop" || tok == "--xprop") {
        result_.xprop_mode = "tmerge";
      } else if (auto xm = StripEqPrefix(tok, {"-xprop=", "--xprop="}); xm.has_value()) {
        SetIfNonEmpty(result_.xprop_mode, UnquoteIfWrapped(*xm));
      } else if (match_kv({"-upf", "--upf", "-lpf"}, arg_val)) {
        if (arg_val.has_value()) {
          SetIfNonEmpty(result_.upf_file, ResolvePath(*arg_val, cur_base));
        }
      } else if (match_kv({"-sdf"}, arg_val)) {
        if (arg_val.has_value()) {
          AddSdfSpec(result_.sdf_specs, "", *arg_val);
        }
      } else if (match_kv({"-sdfmin"}, arg_val)) {
        if (arg_val.has_value()) {
          AddSdfSpec(result_.sdf_specs, "min:", *arg_val);
        }
      } else if (match_kv({"-sdfmax"}, arg_val)) {
        if (arg_val.has_value()) {
          AddSdfSpec(result_.sdf_specs, "max:", *arg_val);
        }
      } else if (match_kv({"-sdftyp"}, arg_val)) {
        if (arg_val.has_value()) {
          AddSdfSpec(result_.sdf_specs, "typ:", *arg_val);
        }
      } else if (tok == "-Werror") {
        result_.warnings_as_errors = true;
        result_.warning_flags.push_back(tok);
      } else if (tok == "-Wno-error") {
        result_.warnings_as_errors = false;
        result_.warning_flags.push_back(tok);
      } else if (tok == "-Wno-" || tok == "-Werror=" || tok == "-Wno-error=" || tok == "-Wwarn=") {
        result_.diagnostics.push_back(Diagnostic::MakeWarning(
            DiagnosticCode::kCliUsage,
            sv::Format("empty diagnostic target in filelist option '{}'", tok),
            MakeSpan(origin_file, line)));
      } else if (tok.starts_with("-Werror=") && tok.size() > 8) {
        const std::string_view target = std::string_view(tok).substr(8);
        if (target == "all" || target == "ALL") {
          result_.warnings_as_errors = true;
        }
        result_.warning_flags.push_back(tok);
      } else if (tok.starts_with("-Wno-error=") && tok.size() > 11) {
        const std::string_view target = std::string_view(tok).substr(11);
        if (target == "all" || target == "ALL") {
          result_.warnings_as_errors = false;
        }
        result_.warning_flags.push_back(tok);
      } else if (tok.starts_with("-Wwarn=") && tok.size() > 7) {
        result_.warning_flags.push_back(tok);
      } else if (tok.starts_with("-Wno-") && tok.size() > 5) {
        result_.suppress_warnings.push_back(tok.substr(5));
        result_.warning_flags.push_back(tok);
      } else if (tok == "-Wall") {
        result_.warning_flags.push_back(tok);
      } else if (tok.starts_with("-W") && tok.size() > 2) {
        result_.warning_flags.push_back(tok);
      } else if (tok == "-suppress" || tok == "-nowarn") {
        if (auto id = next_val(tok); id.has_value()) {
          const std::string unq = UnquoteIfWrapped(*id);
          if (!unq.empty()) {
            result_.suppress_warnings.push_back(unq);
            result_.warning_flags.push_back("-Wno-" + unq);
          }
        }
      } else if (tok == "-vcs-compat" || tok == "--vcs-compat") {
        result_.compat_ops = true;
      } else if (tok == "-relax_svbind" || tok == "--relax_svbind" || tok == "--relax-svbind") {
        result_.relax_svbind = true;
        result_.warning_flags.emplace_back("-Wwarn=bind-unmatched-wildcard");
      } else if (tok == "--strict-ieee") {
        result_.strict_ieee = true;
        result_.warning_flags.emplace_back("--strict-ieee");
      } else if (match_kv({"--waivers"}, arg_val)) {
        if (arg_val.has_value()) {
          AddNonEmpty(result_.waiver_files, ResolvePath(*arg_val, cur_base));
        }
      } else if (tok == "-l") {
        if (auto lf = next_val(tok); lf.has_value()) {
          SetIfNonEmpty(result_.log_file, ResolvePath(*lf, cur_base));
        }
      } else if (match_kv({"-log", "-logfile"}, arg_val)) {
        if (arg_val.has_value()) {
          SetIfNonEmpty(result_.log_file, ResolvePath(*arg_val, cur_base));
        }
      } else if (IsSafeZeroArgSwitch(tok)) {
        result_.extra_flags.push_back(tok);
      } else if (IsSafeOneArgSwitch(tok)) {
        if (auto arg = next_val(tok); arg.has_value()) {
          result_.extra_flags.push_back(sv::Format("{} {}", tok, *arg));
        }
      } else if (tok.starts_with('+')) {
        result_.plusargs.push_back(tok);
      } else if (tok.starts_with('-')) {
        result_.diagnostics.push_back(Diagnostic::MakeWarning(
            DiagnosticCode::kCliUsage, sv::Format("unrecognized filelist option '{}'", tok),
            MakeSpan(origin_file, line)));
      } else if (!tok.empty()) {
        if (std::string resolved = ResolvePath(tok, cur_base);
            !resolved.empty() && seen_files_.insert(resolved).second) {
          result_.files.push_back(std::move(resolved));
        }
      }
    }
  }

  Status ParseRootFile(std::string_view raw_path, bool relative_to_filelist) {
    const std::string base = NormalizePath(opts_.base_dir);
    const std::string resolved = ResolvePath(raw_path, base);
    SV_ASSIGN_OR_RETURN(std::string content, ReadFilelistContent(resolved, opts_.vfs));
    AddUnique(result_.visited_filelists, resolved);
    active_stack_.push_back(CanonicalCycleKey(resolved, opts_.vfs));
    const std::string child_base = relative_to_filelist ? ParentDirOf(resolved) : base;
    const std::vector<FilelistToken> tokens =
        TokenizeFilelist(content, resolved, result_.diagnostics);
    ProcessTokens(tokens, resolved, child_base, base, 0u);
    active_stack_.pop_back();
    return OkStatus();
  }

 private:
  void ParseNestedFile(const std::string& resolved, bool relative_to_filelist,
                       const std::string& cwd, uint32_t depth, std::string_view origin_file,
                       uint32_t line) {
    const std::string cycle_key = CanonicalCycleKey(resolved, opts_.vfs);
    if (std::ranges::find(active_stack_, cycle_key) != active_stack_.end()) {
      result_.diagnostics.push_back(
          Diagnostic::MakeError(DiagnosticCode::kCliUsage,
                                sv::Format("filelist include cycle detected for '{}'", resolved),
                                MakeSpan(origin_file, line)));
      return;
    }
    if (depth > opts_.max_depth) {
      result_.diagnostics.push_back(Diagnostic::MakeError(
          DiagnosticCode::kCliUsage,
          sv::Format("filelist include depth {} exceeds max_depth {}", depth, opts_.max_depth),
          MakeSpan(origin_file, line)));
      return;
    }
    auto content = ReadFilelistContent(resolved, opts_.vfs);
    if (!content.has_value()) {
      result_.diagnostics.push_back(Diagnostic::MakeError(
          DiagnosticCode::kIoError, content.error().message, MakeSpan(origin_file, line)));
      return;
    }
    AddUnique(result_.visited_filelists, resolved);
    active_stack_.push_back(cycle_key);
    const std::string child_base = relative_to_filelist ? ParentDirOf(resolved) : cwd;
    const std::vector<FilelistToken> tokens =
        TokenizeFilelist(*content, resolved, result_.diagnostics);
    ProcessTokens(tokens, resolved, child_base, cwd, depth);
    active_stack_.pop_back();
  }

  FilelistParseOptions opts_;
  FilelistResult& result_;
  std::vector<std::string> active_stack_;
  std::unordered_set<std::string> seen_files_;
};

}  // namespace

Result<FilelistResult> ParseFilelistArgs(std::span<const std::string_view> args,
                                         FilelistParseOptions opts) {
  FilelistResult result;
  std::vector<FilelistToken> tokens;
  tokens.reserve(args.size());
  for (size_t i = 0; i < args.size(); ++i) {
    tokens.push_back(
        FilelistToken{.text = std::string(args[i]), .line = static_cast<uint32_t>(i + 1u)});
  }
  const std::string base = NormalizePath(opts.base_dir);
  FilelistParserState state(std::move(opts), result);
  state.ProcessTokens(tokens, "<args>", base, base, 0u);
  return result;
}

Result<FilelistResult> ParseFilelistFile(std::string_view path, bool relative_to_filelist,
                                         FilelistParseOptions opts) {
  FilelistResult result;
  FilelistParserState state(std::move(opts), result);
  SV_RETURN_IF_ERROR(state.ParseRootFile(path, relative_to_filelist));
  return result;
}

}  // namespace sv::query
