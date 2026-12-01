// =============================================================================
// sv/base/context.hpp — Per-Session Compiler Context (Zero Mutable Globals)
// =============================================================================
//
// `sv::Context` owns the session-scoped `Arena` and `DiagnosticBag` so every
// `svlang/c++` library remains thread-isolated, re-entrant, and ABI-ready with
// zero process-global mutable singletons.
// =============================================================================

#pragma once

#include <cstddef>

#include "sv/base/arena.hpp"
#include "sv/base/diagnostic.hpp"

namespace sv {

/// Per-compilation session container owning an `Arena` and `DiagnosticBag`.
class Context {
 public:
  explicit Context(size_t arena_chunk_bytes = Arena::kDefaultChunkBytes) noexcept
      : arena_(arena_chunk_bytes) {}

  Context(const Context&) = delete;
  Context& operator=(const Context&) = delete;
  Context(Context&&) noexcept = default;
  Context& operator=(Context&&) noexcept = default;
  ~Context() = default;

  [[nodiscard]] Arena& GetArena() noexcept { return arena_; }
  [[nodiscard]] const Arena& GetArena() const noexcept { return arena_; }

  [[nodiscard]] DiagnosticBag& Diagnostics() noexcept { return diagnostics_; }
  [[nodiscard]] const DiagnosticBag& Diagnostics() const noexcept { return diagnostics_; }

  /// Resets the arena cursors and clears collected diagnostics for reuse.
  void Reset() noexcept {
    arena_.Reset();
    diagnostics_.Clear();
  }

 private:
  Arena arena_;
  DiagnosticBag diagnostics_;
};

}  // namespace sv
