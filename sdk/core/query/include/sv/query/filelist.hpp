// =============================================================================
// sv/query/filelist.hpp — Simulator Filelist (-f/-F/+incdir+/+define+) Parser
// =============================================================================
//
// Layer 0 (`sv::query`, depends ONLY on `sv::base`):
//   Parses SystemVerilog simulator command-line arguments and `-f` / `-F`
//   filelist files into normalized paths, include directories, preprocessor
//   defines, library search paths, top modules, and parameter overrides.
// =============================================================================

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/base/vfs.hpp"

namespace sv::query {

/// IEEE 1800-2023 §3.12.1 compilation-unit grouping mode (`-mfcu` vs `-sfcu`).
enum class CompilationUnitMode : uint8_t {
  kDefault = 0,
  kMultiFile = 1,   ///< `-mfcu` / `--single-unit`: shared preprocessor and `$unit`.
  kSingleFile = 2,  ///< `-sfcu` / `--separate-units`: per-file isolated preprocessor and `$unit`.
};

/// Structured result of parsing simulator CLI arguments or `-f` / `-F` filelists.
struct FilelistResult {
  std::vector<std::string> files;
  std::vector<std::string> include_dirs;
  std::vector<std::string> lib_files;
  std::vector<std::string> lib_dirs;
  std::vector<std::string> lib_exts;
  std::vector<std::string> lib_maps;  ///< IEEE 1800-2023 §33.3 `-libmap` / `--libmap` files.
  std::unordered_map<std::string, std::string> defines;
  std::vector<std::pair<std::string, std::string>> param_overrides;
  std::vector<std::string> top_modules;
  std::optional<std::string> timescale;
  CompilationUnitMode compilation_unit_mode = CompilationUnitMode::kDefault;
  bool enable_uvm = false;
  std::vector<std::string> visited_filelists;
  std::vector<Diagnostic> diagnostics;
};

/// Configuration controlling filelist resolution, VFS lookup, and variable expansion.
struct FilelistParseOptions {
  std::string base_dir;
  uint32_t max_depth = 32;
  const sv::VfsSnapshot* vfs = nullptr;
  std::function<std::optional<std::string>(std::string_view)> env_lookup;
};

/// Parses simulator-style CLI arguments (`-f`, `-F`, `-C`, `+incdir+`, `-I`,
/// `+define+`, `-D`, `-v`, `-y`, `+libext+`, `-timescale`, `-uvm`, `-top`, `-G`).
[[nodiscard]] Result<FilelistResult> ParseFilelistArgs(std::span<const std::string_view> args,
                                                       FilelistParseOptions opts = {});

/// Parses a single `-f` (`relative_to_filelist = false`) or `-F`
/// (`relative_to_filelist = true`) filelist file recursively.
[[nodiscard]] Result<FilelistResult> ParseFilelistFile(std::string_view path,
                                                       bool relative_to_filelist = false,
                                                       FilelistParseOptions opts = {});

}  // namespace sv::query
