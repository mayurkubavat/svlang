// =============================================================================
// sv/spine/canonical_path.hpp — Canonical Cross-Domain Hierarchical Path
// =============================================================================
//
// Universal slash-separated path identifier shared across SystemVerilog, UPF,
// SystemC, SDC, and RDL entities in `sv::spine::DesignGraph`:
//   - Hierarchy path:  `/top/u_cpu/u_alu`
//   - Property path:   `/top/u_cpu/u_alu.valid`
//   - Domain path:     `/top@PD_CORE`
//   - Root path:       `/`
//
// Dotted SystemVerilog hierarchical paths (`top.u_cpu.valid`) are normalized
// deterministically to canonical slash form (`/top/u_cpu/valid`), while
// slash-form paths preserve a trailing `.property` suffix.
// =============================================================================

#pragma once

#include <compare>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace sv::spine {

/// Immutable canonical hierarchical path starting with `/`.
class CanonicalPath {
 public:
  /// Constructs the root path `"/"`.
  CanonicalPath() : path_("/") {}

  /// Returns the canonical root path `"/"`.
  [[nodiscard]] static CanonicalPath Root() { return {}; }

  /// Parses and normalizes either a slash-separated path (`/top/u_cpu.valid`,
  /// `top/u_cpu`, `/top@PD_CORE`) or a dotted hierarchical path (`top.u_cpu.valid`).
  [[nodiscard]] static CanonicalPath Parse(std::string_view raw);

  /// Appends a child hierarchy segment (strips any property suffix on `*this`).
  [[nodiscard]] CanonicalPath JoinChild(std::string_view name) const;

  /// Attaches or replaces the trailing `.property` suffix on the current hierarchy path.
  [[nodiscard]] CanonicalPath WithProperty(std::string_view prop) const;

  /// Attaches or replaces the `@DOMAIN` suffix on the leaf hierarchy segment.
  [[nodiscard]] CanonicalPath WithDomain(std::string_view domain) const;

  /// Returns the parent path (`/top/u_cpu.valid` -> `/top/u_cpu`, `/top/u_cpu` -> `/top`,
  /// `/top` -> `/`, `/` -> `/`).
  [[nodiscard]] CanonicalPath Parent() const;

  /// Returns the leaf hierarchy segment name (without `.property`; empty for root `/`).
  [[nodiscard]] std::string_view LeafName() const noexcept;

  /// Returns the trailing property name after `.` (empty if this is not a property path).
  [[nodiscard]] std::string_view PropertyName() const noexcept;

  /// Returns the `@DOMAIN` annotation on the leaf segment, if present (empty otherwise).
  [[nodiscard]] std::string_view DomainName() const noexcept;

  /// Returns true iff this path is the root `"/"`.
  [[nodiscard]] bool IsRoot() const noexcept { return path_ == "/"; }

  /// Returns the canonical path string view (always starts with `/`).
  [[nodiscard]] std::string_view Str() const noexcept { return path_; }

  /// Splits the hierarchy portion (excluding `.property`) into individual segments.
  [[nodiscard]] std::vector<std::string_view> Segments() const;

  /// Matches this path against a glob pattern supporting `*` (single segment wildcard),
  /// `**` (zero or more segments), and `?` (single non-`/` character).
  [[nodiscard]] bool MatchesGlob(std::string_view pattern) const;

  bool operator==(const CanonicalPath&) const noexcept = default;
  auto operator<=>(const CanonicalPath&) const noexcept = default;

 private:
  explicit CanonicalPath(std::string normalized) : path_(std::move(normalized)) {}

  std::string path_;
};

}  // namespace sv::spine

template <>
struct std::hash<sv::spine::CanonicalPath> {
  size_t operator()(const sv::spine::CanonicalPath& p) const noexcept {
    return std::hash<std::string_view>{}(p.Str());
  }
};
