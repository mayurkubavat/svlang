/// @file
/// @brief Unified Span-Stripped Reduced Interface Summary (`.svbmi`).
///
/// Extracts a deterministic 128-bit BLAKE3 interface fingerprint (`interface_hash`)
/// and dependency lists (`defined_packages`, `imported_packages`, `defined_units`,
/// `referenced_units`, `included_files`) from a parsed `CompilationUnit`.
///
/// Soundness & early-cutoff invariant:
///   - Zero `SourceLoc` or `SourceSpan` bytes enter `interface_hash`, so comment,
///     whitespace, and line-number edits preserve the exact hash.
///   - Procedural bodies (`always*`, `initial`, `final`, continuous `assign`,
///     subprogram/method bodies) and internal module variables are excluded so
///     internal implementation edits trigger early cutoff.
///   - All externally visible surface declarations (timescale, `default_nettype`,
///     packages, typedefs, enums, structs, parameters/default exprs, module/interface/
///     program/checker/UDP headers & ports, modports, clocking blocks, interface
///     members, class headers, DPI imports/exports, `$unit` public declarations,
///     and Clause 33 `config` rules) are hashed exhaustively.

#pragma once

#include <span>
#include <string>
#include <utility>
#include <vector>

#include "sv/base/hash.hpp"
#include "sv/syntax/ast.hpp"

namespace sv::syntax {

/// Span-stripped reduced interface summary (`.svbmi`) for a single compilation unit.
struct ReducedInterfaceSummary {
  /// Deterministic 128-bit BLAKE3 hash over all span-stripped interface declarations.
  StableHash128 interface_hash{};
  /// Sorted, deduplicated package names defined in this compilation unit.
  std::vector<std::string> defined_packages;
  /// Sorted, deduplicated package names imported or referenced via `pkg::`.
  std::vector<std::string> imported_packages;
  /// Sorted, deduplicated design units (modules, interfaces, programs, checkers, UDPs, configs).
  std::vector<std::string> defined_units;
  /// Sorted, deduplicated instantiated module/interface/checker type names referenced.
  std::vector<std::string> referenced_units;
  /// Sorted, deduplicated canonical included file paths.
  std::vector<std::string> included_files;
  /// Sorted `(module_name, interface_hash)` pairs for each design unit defined in this unit.
  std::vector<std::pair<std::string, StableHash128>> module_interface_hashes;
  /// Sorted `(package_name, interface_hash)` pairs for each package defined in this unit.
  std::vector<std::pair<std::string, StableHash128>> package_interface_hashes;
  /// Whether preprocessing or parsing encountered errors.
  bool had_errors = false;

  /// Equality comparison operator.
  bool operator==(const ReducedInterfaceSummary&) const noexcept = default;
};

/// Computes the span-stripped 128-bit BLAKE3 `.svbmi` interface hash for a single module,
/// interface, program, checker, or UDP declaration (including `defparam`/`bind` and
/// interface `generate` surface declarations while excluding internal RTL bodies).
[[nodiscard]] StableHash128 ComputeModuleInterfaceHash(const ModuleDecl& mod) noexcept;

/// Computes the span-stripped 128-bit BLAKE3 `.svbmi` interface hash for a single package
/// declaration (including non-task constant-callable function bodies while excluding `task`
/// and class method bodies for semantic early cutoff).
[[nodiscard]] StableHash128 ComputePackageInterfaceHash(const PackageDecl& pkg) noexcept;

/// Extracts the canonical span-stripped `ReducedInterfaceSummary` from `unit`.
[[nodiscard]] ReducedInterfaceSummary ExtractReducedInterfaceSummary(
    const CompilationUnit& unit, std::span<const std::string> included_files = {},
    bool had_errors = false);

}  // namespace sv::syntax
