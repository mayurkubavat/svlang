// =============================================================================
// sv/base/side_table.hpp — O(1) Epoch-Reset External Side Table for StrongId<T>
// =============================================================================
//
// Lets downstream passes and tools (`sv++`, `svcc`, CDC/UPF/waiver analyzers)
// attach arbitrary per-node/per-symbol metadata externally in O(1) without
// mutating core AST/IR headers or reserving intrusive `user1..user5` fields.
//
// `Clear()` bumps the generation epoch in O(1) (only zeroing stamps on uint32_t
// wraparound), making repeated graph traversals and fixed-point passes cheap.
// =============================================================================

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "sv/base/ids.hpp"

namespace sv {

/// Dense O(1) external metadata table indexed by `StrongId<Tag>` with O(1) epoch reset.
template <typename Id, typename Value>
class SideTable {
 public:
  SideTable() = default;

  explicit SideTable(size_t initial_capacity) { Reserve(initial_capacity); }

  /// Reserves storage for dense indices `[0, count)`.
  void Reserve(size_t count) {
    values_.reserve(count);
    epochs_.reserve(count);
  }

  /// Clears all entries in O(1) by advancing the active epoch.
  void Clear() noexcept {
    if (epoch_ == UINT32_MAX) {
      std::ranges::fill(epochs_, uint32_t{0});
      epoch_ = 1;
    } else {
      ++epoch_;
    }
    size_ = 0;
  }

  /// Returns true if `id` is valid and has an entry in the current epoch.
  [[nodiscard]] bool Contains(Id id) const noexcept {
    if (!id.IsValid()) {
      return false;
    }
    const size_t idx = id.Index();
    return idx < epochs_.size() && epochs_[idx] == epoch_;
  }

  /// Inserts or overwrites the value for `id` and returns a reference to it.
  Value& Set(Id id, Value value) {
    const size_t idx = id.Index();
    EnsureSlot(idx);
    if (epochs_[idx] != epoch_) {
      epochs_[idx] = epoch_;
      ++size_;
    }
    values_[idx] = std::move(value);
    return values_[idx];
  }

  /// Returns a pointer to the entry for `id`, or `nullptr` if absent.
  [[nodiscard]] Value* Find(Id id) noexcept {
    if (!Contains(id)) {
      return nullptr;
    }
    return &values_[id.Index()];
  }

  /// Returns a const pointer to the entry for `id`, or `nullptr` if absent.
  [[nodiscard]] const Value* Find(Id id) const noexcept {
    if (!Contains(id)) {
      return nullptr;
    }
    return &values_[id.Index()];
  }

  /// Removes `id` from the current epoch if present.
  void Erase(Id id) noexcept {
    if (!Contains(id)) {
      return;
    }
    epochs_[id.Index()] = 0;
    --size_;
  }

  /// Number of active entries in the current epoch.
  [[nodiscard]] size_t Size() const noexcept { return size_; }

  /// True if no entries exist in the current epoch.
  [[nodiscard]] bool Empty() const noexcept { return size_ == 0; }

 private:
  void EnsureSlot(size_t idx) {
    if (idx >= values_.size()) {
      values_.resize(idx + 1);
      epochs_.resize(idx + 1, 0);
    }
  }

  std::vector<Value> values_;
  std::vector<uint32_t> epochs_;
  uint32_t epoch_ = 1;
  size_t size_ = 0;
};

}  // namespace sv
