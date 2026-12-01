// =============================================================================
// sv/base/epoch_arena.hpp — Snapshot-Scoped Epoch Arena (Zero Immortal Leaks)
// =============================================================================
//
// Unlike immortal compiler contexts (e.g. MLIRContext) that retain interned
// nodes for the lifetime of an LSP/MCP daemon, `EpochArena` binds an `Arena`
// to a refcounted snapshot epoch. Once the last reader referencing an epoch
// finishes, its slabs are reclaimed immediately in O(1).
// =============================================================================

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "sv/base/arena.hpp"

namespace sv {

/// Refcounted, generation-tagged arena whose lifetime matches an immutable snapshot.
class EpochArena {
 public:
  explicit EpochArena(uint64_t epoch_id = 0, size_t chunk_bytes = Arena::kDefaultChunkBytes)
      : state_(std::make_shared<State>(epoch_id, chunk_bytes)) {}

  [[nodiscard]] uint64_t EpochId() const noexcept { return state_ != nullptr ? state_->epoch : 0u; }
  [[nodiscard]] Arena& GetArena() noexcept { return state_->arena; }
  [[nodiscard]] const Arena& GetArena() const noexcept { return state_->arena; }

  /// Total live `EpochArena` backing states across the process (for leak verification tests).
  [[nodiscard]] static uint64_t LiveEpochs() noexcept {
    return LiveCounter().load(std::memory_order_acquire);
  }

 private:
  static std::atomic<uint64_t>& LiveCounter() noexcept {
    static std::atomic<uint64_t> live{0u};
    return live;
  }

  struct State {
    uint64_t epoch = 0;
    Arena arena;

    State(uint64_t ep, size_t chunk_bytes) noexcept : epoch(ep), arena(chunk_bytes) {
      LiveCounter().fetch_add(1u, std::memory_order_relaxed);
    }
    ~State() noexcept { LiveCounter().fetch_sub(1u, std::memory_order_relaxed); }

    State(const State&) = delete;
    State& operator=(const State&) = delete;
  };

  std::shared_ptr<State> state_;
};

}  // namespace sv
