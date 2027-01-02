/// @file
/// @brief NFS-Safe Disk-Backed Content-Addressed Compilation Unit Store (`UnitCasStore`).
///
/// Stores preprocessed compilation units (`kPreprocessedUnit`) and span-stripped
/// interface summaries (`kInterfaceSummary`) as immutable 16-byte aligned `.svdb` v3
/// containers under `<cas_root>/units/<2-hex>/<64-hex>.svdb`.
///
/// Concurrency & fault-tolerance guarantees:
///   - Atomic publish via unique temp file (`<path>.tmp.<pid>.<entropy>.<seq>`) + rename;
///     concurrent writers publishing the same immutable CAS key treat an existing
///     target as a benign CAS hit.
///   - Corrupt or truncated cache entries gracefully degrade to cache miss (`std::nullopt`)
///     on read rather than aborting builds on shared network filesystems.

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/base/hash.hpp"
#include "sv/db/svdb.hpp"
#include "sv/syntax/edition.hpp"
#include "sv/syntax/interface_summary.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"

namespace sv::db {

/// Compilation-unit grouping mode affecting macro visibility across source files.
enum class CompilationUnitMode : uint8_t {
  kSingleFile = 0,  ///< Separate compilation unit per file (`-sfcu`).
  kMultiFile = 1,   ///< Shared compilation unit across files (`-mfcu`).
};

/// Complete set of build inputs determining a compilation unit's content-addressed cache key.
struct UnitCasKeyInput {
  /// Canonical source file path.
  std::string canonical_source_path;
  /// 256-bit BLAKE3 digest of the root source file contents.
  Digest256 source_content_digest{};
  /// Included file `(canonical_path, content_digest)` pairs (sorted deterministically on hash).
  std::vector<std::pair<std::string, Digest256>> includes;
  /// Command-line / filelist `(define_name, define_value)` pairs (sorted deterministically).
  std::vector<std::pair<std::string, std::string>> defines;
  /// Include search directories (search order preserved deterministically).
  std::vector<std::string> include_dirs;
  /// Active IEEE 1364/1800 LRM edition.
  syntax::LrmEdition lrm_edition = syntax::LrmEdition::kSv2023;
  /// Active runtime edition/feature policy.
  syntax::EditionPolicy edition_policy = syntax::EditionPolicy::All();
  /// Whether legacy wildcard equality operators (`=?=`, `!?=`) are accepted.
  bool vcs_compat_ops = false;
  /// Single-file vs multi-file compilation-unit mode.
  CompilationUnitMode cu_mode = CompilationUnitMode::kSingleFile;
  /// Compiler / container ABI version tag invalidating stale cache entries across upgrades.
  std::string compiler_abi_tag = "svlang-sdk-0.8.0-svdb3";
};

/// Computes a deterministic domain-separated `BLAKE3("sv.cas.unit.v1", ...)` CAS key.
[[nodiscard]] Digest256 ComputeUnitCasKey(const UnitCasKeyInput& in);

/// NFS-safe content-addressed disk store for preprocessed units & interface summaries.
class UnitCasStore {
 public:
  /// Constructs a store rooted at `cas_root`.
  explicit UnitCasStore(std::filesystem::path cas_root);

  /// Returns the store root directory.
  [[nodiscard]] const std::filesystem::path& Root() const noexcept { return cas_root_; }

  /// Returns the canonical sharded path `<cas_root>/units/<2-hex>/<64-hex>.svdb`.
  [[nodiscard]] std::filesystem::path EntryPath(const Digest256& key) const;

  /// Atomically publishes a `.svdb` v3 container for `key`.
  [[nodiscard]] Status Put(const Digest256& key, const syntax::PreprocessOutput& pp,
                           const syntax::SourceManager& sm,
                           const syntax::ReducedInterfaceSummary& bmi,
                           std::span<const Diagnostic> diagnostics = {}) const;

  /// Opens and fully validates a cached unit via `MappedSvdbView`.
  /// Returns `std::nullopt` on cache miss or corrupt/truncated file.
  [[nodiscard]] Result<std::optional<MappedSvdbView>> GetMapped(const Digest256& key) const;

  /// Reads ONLY the container header and `kInterfaceSummary` section via `MappedSvdbView`
  /// without decoding token payloads. Returns `std::nullopt` on miss or corrupt file.
  [[nodiscard]] Result<std::optional<syntax::ReducedInterfaceSummary>> ReadInterfaceSummary(
      const Digest256& key) const;

  /// Returns `true` when an entry file exists on disk for `key`.
  [[nodiscard]] bool Contains(const Digest256& key) const noexcept;

 private:
  std::filesystem::path cas_root_;
};

}  // namespace sv::db
