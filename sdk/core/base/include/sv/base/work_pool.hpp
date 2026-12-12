// =============================================================================
// sv/base/work_pool.hpp — Bounded Work-Queue Thread Pool (Layer 0)
// =============================================================================
//
// Design Pattern: Bounded Work-Queue Thread Pool with dynamic work-stealing
// index partitioning and cooperative cancellation (`CancellationToken`).
//
// Key invariants:
//   - Zero third-party dependencies; compiles with C++23 `-fno-exceptions
//     -fno-rtti -Werror`.
//   - Single-worker mode (`worker_count == 1`) spawns zero background threads
//     and executes all work inline on the calling thread.
//   - Re-entrant calls from inside an active worker context execute inline
//     automatically (tracked via a thread-local guard) to guarantee deadlock
//     freedom for nested parallel passes.
//   - `ParallelMap` writes directly into pre-sized per-index slots without
//     locks on the success path and deterministically reports the lowest-index
//     `Error` on failure.
// =============================================================================

#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"

namespace sv {

/// Bounded work-queue thread pool for deterministic data-parallel execution.
class WorkPool {
 public:
  /// Constructs a pool with `worker_count` logical workers.
  ///
  /// Passing `0` selects `DefaultWorkerCount()`. Passing `1` runs inline with
  /// zero spawned background threads.
  explicit WorkPool(uint32_t worker_count = 0u);

  /// Drains pending work and joins all worker threads cleanly.
  ~WorkPool() noexcept;

  WorkPool(const WorkPool&) = delete;
  WorkPool& operator=(const WorkPool&) = delete;
  WorkPool(WorkPool&&) = delete;
  WorkPool& operator=(WorkPool&&) = delete;

  /// Returns the effective number of logical workers (always `>= 1`).
  [[nodiscard]] uint32_t WorkerCount() const noexcept { return worker_count_; }

  /// Returns the default hardware-derived worker count (clamped to `[1, 64]`).
  [[nodiscard]] static uint32_t DefaultWorkerCount() noexcept;

  /// Executes `fn(i)` across indices `[0, count)` using atomic work-stealing
  /// dynamic chunking.
  ///
  /// Checks `cancel->IsCancelled()` before claiming each item and returns
  /// `ErrorCode::kCancelled` if cancellation is observed. `fn` may return
  /// `void` or `Status`; when returning `Status`, the lowest-index `Error` is
  /// reported deterministically.
  ///
  /// Executes inline when `count <= 1`, `WorkerCount() <= 1`, or called
  /// re-entrantly from inside an active worker context.
  template <typename Fn>
  [[nodiscard]] Status ParallelFor(size_t count, const CancellationToken* cancel, Fn&& fn) {
    if (cancel != nullptr && cancel->IsCancelled()) {
      return cancel->Check("WorkPool::ParallelFor");
    }
    if (count == 0u) {
      return OkStatus();
    }

    using InvokeResult = std::invoke_result_t<Fn&, size_t>;
    if constexpr (std::is_void_v<InvokeResult>) {
      auto thunk = [](void* raw_ctx, size_t index) -> bool {
        auto& callable = *static_cast<std::remove_reference_t<Fn>*>(raw_ctx);
        callable(index);
        return true;
      };
      return RunParallelFor(count, cancel, "WorkPool::ParallelFor", thunk,
                            const_cast<void*>(static_cast<const void*>(std::addressof(fn))));
    } else {
      static_assert(std::is_same_v<std::remove_cvref_t<InvokeResult>, Status>,
                    "WorkPool::ParallelFor callback must return void or sv::Status");
      struct ErrorState {
        std::remove_reference_t<Fn>* callable = nullptr;
        std::mutex error_mu;
        size_t first_error_index = std::numeric_limits<size_t>::max();
        std::optional<Error> first_error;
      };
      ErrorState state{.callable = std::addressof(fn)};
      auto thunk = [](void* raw_ctx, size_t index) -> bool {
        auto& st = *static_cast<ErrorState*>(raw_ctx);
        Status res = (*st.callable)(index);
        if (res.has_value()) {
          return true;
        }
        std::scoped_lock lock(st.error_mu);
        if (index < st.first_error_index) {
          st.first_error_index = index;
          st.first_error = std::move(res.error());
        }
        return false;
      };
      Status status = RunParallelFor(count, cancel, "WorkPool::ParallelFor", thunk, &state);
      if (!status.has_value()) {
        return status;
      }
      if (state.first_error.has_value()) {
        return std::unexpected(std::move(*state.first_error));
      }
      return OkStatus();
    }
  }

  /// Evaluates `fn(i)` into pre-sized slot `results[i]` in deterministic index
  /// order with zero locking on the success path.
  ///
  /// `fn(i)` may return `Result<T>` or a value convertible to `T`. Short-circuits
  /// on cancellation (`ErrorCode::kCancelled`) or on the first `Error`, returning
  /// the lowest-index error deterministically.
  template <typename T, typename Fn>
  [[nodiscard]] Result<std::vector<T>> ParallelMap(size_t count, const CancellationToken* cancel,
                                                   Fn&& fn) {
    if (cancel != nullptr && cancel->IsCancelled()) {
      return std::unexpected(cancel->Check("WorkPool::ParallelMap").error());
    }
    if (count == 0u) {
      return std::vector<T>{};
    }

    using RawInvokeResult = std::invoke_result_t<Fn&, size_t>;
    using InvokeResult = std::remove_cvref_t<RawInvokeResult>;
    std::vector<std::optional<T>> slots(count);

    if constexpr (std::is_same_v<InvokeResult, Result<T>>) {
      struct MapState {
        std::remove_reference_t<Fn>* callable = nullptr;
        std::vector<std::optional<T>>* out_slots = nullptr;
        std::mutex error_mu;
        size_t first_error_index = std::numeric_limits<size_t>::max();
        std::optional<Error> first_error;
      };
      MapState state{.callable = std::addressof(fn), .out_slots = &slots};
      auto thunk = [](void* raw_ctx, size_t index) -> bool {
        auto& st = *static_cast<MapState*>(raw_ctx);
        Result<T> item = (*st.callable)(index);
        if (item.has_value()) {
          (*st.out_slots)[index].emplace(std::move(*item));
          return true;
        }
        std::scoped_lock lock(st.error_mu);
        if (index < st.first_error_index) {
          st.first_error_index = index;
          st.first_error = std::move(item.error());
        }
        return false;
      };
      Status status = RunParallelFor(count, cancel, "WorkPool::ParallelMap", thunk, &state);
      if (!status.has_value()) {
        return std::unexpected(std::move(status.error()));
      }
      if (state.first_error.has_value()) {
        return std::unexpected(std::move(*state.first_error));
      }
    } else {
      static_assert(std::is_constructible_v<T, RawInvokeResult>,
                    "WorkPool::ParallelMap callback must return sv::Result<T> or a T-convertible");
      struct MapState {
        std::remove_reference_t<Fn>* callable = nullptr;
        std::vector<std::optional<T>>* out_slots = nullptr;
      };
      MapState state{.callable = std::addressof(fn), .out_slots = &slots};
      auto thunk = [](void* raw_ctx, size_t index) -> bool {
        auto& st = *static_cast<MapState*>(raw_ctx);
        (*st.out_slots)[index].emplace((*st.callable)(index));
        return true;
      };
      Status status = RunParallelFor(count, cancel, "WorkPool::ParallelMap", thunk, &state);
      if (!status.has_value()) {
        return std::unexpected(std::move(status.error()));
      }
    }

    std::vector<T> results;
    results.reserve(count);
    for (auto& slot : slots) {
      if (!slot.has_value()) {
        return std::unexpected(
            Error::Make(ErrorCode::kInternal, "WorkPool::ParallelMap: missing output slot"));
      }
      results.push_back(std::move(*slot));
    }
    return results;
  }

 private:
  struct Batch;
  using ItemFn = bool (*)(void* ctx, size_t index);

  [[nodiscard]] Status RunParallelFor(size_t count, const CancellationToken* cancel,
                                      std::string_view operation, ItemFn fn, void* ctx);
  static void ExecuteBatch(Batch& batch, uint32_t worker_count);
  void WorkerLoop() noexcept;

  uint32_t worker_count_ = 1u;
  std::vector<std::thread> workers_;

  std::mutex queue_mu_;
  std::condition_variable queue_cv_;
  std::vector<Batch*> queue_ring_;
  size_t queue_head_ = 0u;
  size_t queue_tail_ = 0u;
  size_t queue_size_ = 0u;
  bool stopping_ = false;
};

}  // namespace sv
