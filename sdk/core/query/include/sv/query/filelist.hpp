/// @file
/// @brief Simulator Filelist (-f/-F/+incdir+/+define+) Parser
///
///
/// Layer 0 (`sv::query`, depends ONLY on `sv::base`):
///   Parses SystemVerilog simulator command-line arguments and `-f` / `-F`
///   filelist files into normalized paths, include directories, preprocessor
///   defines, library search paths, top modules, and parameter overrides.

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
  /// Files.
  std::vector<std::string> files;
  /// Include dirs.
  std::vector<std::string> include_dirs;
  /// Lib files.
  std::vector<std::string> lib_files;
  /// Lib dirs.
  std::vector<std::string> lib_dirs;
  /// Lib exts.
  std::vector<std::string> lib_exts;
  std::vector<std::string> lib_maps;  ///< IEEE 1800-2023 §33.3 `-libmap` / `--libmap` files.
  /// Defines.
  std::unordered_map<std::string, std::string> defines;
  /// Param overrides.
  std::vector<std::pair<std::string, std::string>> param_overrides;
  /// Top modules.
  std::vector<std::string> top_modules;
  /// Timescale.
  std::optional<std::string> timescale;
  /// Compilation unit mode.
  CompilationUnitMode compilation_unit_mode = CompilationUnitMode::kDefault;
  /// Flag indicating whether enable uvm.
  bool enable_uvm = false;
  /// Visited filelists.
  std::vector<std::string> visited_filelists;
  /// Collected compiler diagnostics.
  std::vector<Diagnostic> diagnostics;
};

/// Configuration controlling filelist resolution, VFS lookup, and variable expansion.
struct FilelistParseOptions {
  /// Base dir.
  std::string base_dir;
  /// Max depth.
  uint32_t max_depth = 32;
  /// Vfs.
  const sv::VfsSnapshot* vfs = nullptr;
  /// Env lookup.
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
