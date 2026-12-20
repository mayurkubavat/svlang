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
#include <sstream>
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

[[nodiscard]] std::string ResolvePath(std::string_view raw, std::string_view base_dir) {
  if (raw.empty()) {
    return {};
  }
  const std::filesystem::path p(raw);
  if (p.is_absolute() || base_dir.empty() || base_dir == ".") {
    return NormalizePath(raw);
  }
  return NormalizePath((std::filesystem::path(base_dir) / p).generic_string());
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

    // Line comments: `// ...` or `# ...` at token start.
    if ((ch == '/' && i + 1 < n && content[i + 1] == '/') || (ch == '#' && !in_token)) {
      flush();
      while (i < n && content[i] != '\n') {
        ++i;
      }
      continue;
    }

    // Block comment `/* ... */`.
    if (ch == '/' && i + 1 < n && content[i + 1] == '*') {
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

    // Double-quoted path / argument.
    if (ch == '"') {
      if (!in_token) {
        in_token = true;
        tok_line = line;
      }
      const uint32_t start_line = line;
      ++i;
      bool closed = false;
      while (i < n) {
        const char qc = content[i];
        if (qc == '\n') {
          ++line;
        }
        if (qc == '\\' && i + 1 < n && (content[i + 1] == '"' || content[i + 1] == '\\')) {
          cur.push_back(content[i + 1]);
          i += 2;
          continue;
        }
        if (qc == '"') {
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
    if (i + 1 < n && raw[i + 1] == '{') {
      const size_t close = raw.find('}', i + 2);
      if (close == std::string_view::npos) {
        diags.push_back(Diagnostic::MakeWarning(DiagnosticCode::kCliUsage,
                                                "unterminated '${...}' variable in filelist",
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
            DiagnosticCode::kCliUsage, sv::Format("undefined environment variable '${{{}}}'", var),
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

void SplitPlusValues(std::string_view rest, auto&& on_item) {
  size_t pos = 0;
  while (pos <= rest.size()) {
    const size_t plus = rest.find('+', pos);
    const std::string_view seg =
        (plus == std::string_view::npos) ? rest.substr(pos) : rest.substr(pos, plus - pos);
    if (!seg.empty()) {
      on_item(seg);
    }
    if (plus == std::string_view::npos) {
      break;
    }
    pos = plus + 1;
  }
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
      const std::string tok =
          ExpandEnvVars(tokens[i].text, opts_, result_.diagnostics, origin_file, line);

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

      if (tok == "-C") {
        if (auto dir = next_val(tok); dir.has_value()) {
          std::string resolved = ResolvePath(*dir, cur_base);
          cur_base = resolved;
          cur_cwd = std::move(resolved);
        }
      } else if (tok == "-f" || tok == "-F") {
        const bool rel = (tok == "-F");
        if (auto fpath = next_val(tok); fpath.has_value()) {
          const std::string resolved = ResolvePath(*fpath, cur_base);
          ParseNestedFile(resolved, rel, cur_cwd, depth + 1u, origin_file, line);
        }
      } else if (tok.starts_with("+incdir+")) {
        SplitPlusValues(std::string_view(tok).substr(8), [&](std::string_view d) {
          result_.include_dirs.push_back(ResolvePath(d, cur_base));
        });
      } else if (tok == "-I" || tok == "-incdir") {
        if (auto dir = next_val(tok); dir.has_value()) {
          result_.include_dirs.push_back(ResolvePath(*dir, cur_base));
        }
      } else if (tok.starts_with("-I") && tok.size() > 2) {
        result_.include_dirs.push_back(ResolvePath(std::string_view(tok).substr(2), cur_base));
      } else if (tok.starts_with("+define+")) {
        SplitPlusValues(std::string_view(tok).substr(8),
                        [&](std::string_view def) { AddDefineEntry(def, result_); });
      } else if (tok == "-D") {
        if (auto def = next_val(tok); def.has_value()) {
          AddDefineEntry(*def, result_);
        }
      } else if (tok.starts_with("-D") && tok.size() > 2) {
        AddDefineEntry(std::string_view(tok).substr(2), result_);
      } else if (tok == "-v") {
        if (auto lf = next_val(tok); lf.has_value()) {
          result_.lib_files.push_back(ResolvePath(*lf, cur_base));
        }
      } else if (tok == "-y") {
        if (auto ld = next_val(tok); ld.has_value()) {
          result_.lib_dirs.push_back(ResolvePath(*ld, cur_base));
        }
      } else if (tok.starts_with("+libext+")) {
        SplitPlusValues(std::string_view(tok).substr(8), [&](std::string_view ext) {
          AddUnique(result_.lib_exts, std::string(ext));
        });
      } else if (tok == "-libmap" || tok == "--libmap") {
        if (auto lm = next_val(tok); lm.has_value()) {
          result_.lib_maps.push_back(ResolvePath(*lm, cur_base));
        }
      } else if (tok == "-mfcu" || tok == "--single-unit") {
        result_.compilation_unit_mode = CompilationUnitMode::kMultiFile;
      } else if (tok == "-sfcu" || tok == "--separate-units") {
        result_.compilation_unit_mode = CompilationUnitMode::kSingleFile;
      } else if (tok == "-timescale" || tok == "--timescale") {
        if (auto ts = next_val(tok); ts.has_value()) {
          result_.timescale = std::move(*ts);
        }
      } else if (tok.starts_with("-timescale=")) {
        result_.timescale = tok.substr(11);
      } else if (tok.starts_with("--timescale=")) {
        result_.timescale = tok.substr(12);
      } else if (tok == "-uvm" || tok == "--uvm") {
        result_.enable_uvm = true;
      } else if (tok == "-top" || tok == "--top") {
        if (auto top = next_val(tok); top.has_value()) {
          result_.top_modules.push_back(std::move(*top));
        }
      } else if (tok.starts_with("-top=")) {
        result_.top_modules.push_back(tok.substr(5));
      } else if (tok.starts_with("--top=")) {
        result_.top_modules.push_back(tok.substr(6));
      } else if (tok == "-G") {
        if (auto ov = next_val(tok); ov.has_value()) {
          AddParamOverride(*ov, result_, origin_file, line);
        }
      } else if (tok.starts_with("-G") && tok.size() > 2) {
        AddParamOverride(std::string_view(tok).substr(2), result_, origin_file, line);
      } else if (tok.starts_with('-') || tok.starts_with('+')) {
        result_.diagnostics.push_back(Diagnostic::MakeWarning(
            DiagnosticCode::kCliUsage, sv::Format("unrecognized filelist option '{}'", tok),
            MakeSpan(origin_file, line)));
      } else if (!tok.empty()) {
        result_.files.push_back(ResolvePath(tok, cur_base));
      }
    }
  }

  Status ParseRootFile(std::string_view raw_path, bool relative_to_filelist) {
    const std::string base = NormalizePath(opts_.base_dir);
    const std::string resolved = ResolvePath(raw_path, base);
    SV_ASSIGN_OR_RETURN(std::string content, ReadFilelistContent(resolved, opts_.vfs));
    AddUnique(result_.visited_filelists, resolved);
    active_stack_.push_back(resolved);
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
    if (std::ranges::find(active_stack_, resolved) != active_stack_.end()) {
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
    active_stack_.push_back(resolved);
    const std::string child_base = relative_to_filelist ? ParentDirOf(resolved) : cwd;
    const std::vector<FilelistToken> tokens =
        TokenizeFilelist(*content, resolved, result_.diagnostics);
    ProcessTokens(tokens, resolved, child_base, cwd, depth);
    active_stack_.pop_back();
  }

  FilelistParseOptions opts_;
  FilelistResult& result_;
  std::vector<std::string> active_stack_;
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
