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
  /// Flag indicating whether UVM library support is enabled (`-uvm`, `--uvm`, `-ntb_opts uvm*`).
  bool enable_uvm = false;
  /// DPI shared libraries (`-sv_lib <path>`).
  std::vector<std::string> sv_libs;
  /// Root directory for DPI shared library lookup (`-sv_root <dir>`).
  std::optional<std::string> sv_root;
  /// DPI shared library list files (`-sv_liblist <file>`).
  std::vector<std::string> sv_liblists;
  /// Logical library search order (`-L <lib>`, `-L<lib>`).
  std::vector<std::string> lib_search_order;
  /// Target work library name (`-work <lib>`).
  std::optional<std::string> work_lib;
  /// IEEE 1800-2023 §33 configuration name (`-config <name>`, `--config <name>`).
  std::optional<std::string> config_name;
  /// Explicit UVM library root directory (`-uvmhome <dir>`).
  std::optional<std::string> uvm_home;
  /// Flag indicating whether IEEE 1800.2-2020 UVM support is enabled (`-uvm-2020`, `-ntb_opts
  /// uvm-2020`/`uvm-ieee`).
  bool enable_uvm_2020 = false;
  /// Flag indicating whether mixed-signal UVM support is enabled (`-uvm-ms`).
  bool enable_uvm_ms = false;
  /// Global timescale override (`-override_timescale <u/p>`, `-override_timescale=<u/p>`).
  std::optional<std::string> override_timescale;
  /// Selected language edition (`sverilog`, `sv`, `sv09`, `sv12`, `sv17`, `sv23`, `v2k`, `v95`,
  /// `v2001`).
  std::optional<std::string> lrm_edition;
  /// X-propagation mode (`-xprop`, `--xprop` -> `"tmerge"`, or explicit `=<mode>`).
  std::optional<std::string> xprop_mode;
  /// Power intent UPF/LPF file path (`-upf`, `--upf`, `-lpf`).
  std::optional<std::string> upf_file;
  /// SDF timing back-annotation specs (`-sdf`, `-sdfmin`, `-sdfmax`, `-sdftyp`).
  std::vector<std::string> sdf_specs;
  /// Suppressed warning identifiers (`-Wno-<id>`, `-suppress <id>`, `-nowarn <id>`).
  std::vector<std::string> suppress_warnings;
  /// Ordered diagnostic severity and warning flags in encounter order (e.g. `-Werror`, `-Wno-<t>`,
  /// `-Wwarn=<t>`, `--strict-ieee`).
  std::vector<std::string> warning_flags;
  /// Layer 2 TOML waiver file paths (`--waivers <path>`, `--waivers=<path>`).
  std::vector<std::string> waiver_files;
  /// Flag indicating whether warnings are promoted to errors (`-Werror`).
  bool warnings_as_errors = false;
  /// Flag indicating whether strict IEEE mode is enabled (`--strict-ieee`).
  bool strict_ieee = false;
  /// Flag indicating whether legacy simulator compatibility semantics are enabled.
  bool compat_ops = false;
  /// Flag indicating whether relaxed SystemVerilog `bind` checks are enabled (`-relax_svbind`).
  bool relax_svbind = false;
  /// Log output file path (`-l <file>`, `-log <file>`, `-logfile <file>`).
  std::optional<std::string> log_file;
  /// Simulation runtime plusargs (`+...` tokens not consumed as filelist directives).
  std::vector<std::string> plusargs;
  /// Recognized compatibility flags preserved without emitting unknown-option warnings.
  std::vector<std::string> extra_flags;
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
