/// @file
/// @brief Bounded cooperative C++23 worker thread pool (`WorkPool`).
///
/// Invariant: honors `CancellationToken` before dispatching queued tasks and joins cleanly on
/// destruction.

#include "sv/base/work_pool.hpp"

#include <algorithm>
#include <atomic>

namespace sv {

struct WorkPool::Batch {
  size_t count = 0u;
  const CancellationToken* cancel = nullptr;
  ItemFn fn = nullptr;
  void* ctx = nullptr;

  std::atomic<size_t> next_index{0u};
  std::atomic<size_t> stop_at_index{0u};
  std::atomic<bool> cancelled{false};

  std::mutex done_mu;
  std::condition_variable done_cv;
  uint32_t pending_workers = 0u;
};

namespace {

constexpr uint32_t kMaxDefaultWorkers = 64u;
constexpr uint32_t kMaxWorkers = 256u;
constexpr size_t kMinQueueCapacity = 256u;
constexpr size_t kMaxDynamicChunk = 64u;

thread_local bool g_in_worker_context = false;

class ScopedWorkerContext {
 public:
  ScopedWorkerContext() noexcept : prev_(g_in_worker_context) { g_in_worker_context = true; }
  ~ScopedWorkerContext() noexcept { g_in_worker_context = prev_; }

  ScopedWorkerContext(const ScopedWorkerContext&) = delete;
  ScopedWorkerContext& operator=(const ScopedWorkerContext&) = delete;

 private:
  bool prev_;
};

void AtomicMin(std::atomic<size_t>& target, size_t value) noexcept {
  size_t current = target.load(std::memory_order_relaxed);
  while (value < current && !target.compare_exchange_weak(current, value, std::memory_order_acq_rel,
                                                          std::memory_order_relaxed)) {
  }
}

size_t ComputeDynamicChunk(size_t remaining, uint32_t worker_count) noexcept {
  const size_t divisor = static_cast<size_t>(worker_count) * 4u;
  const size_t chunk = remaining / divisor;
  if (chunk <= 1u) {
    return 1u;
  }
  return std::min(chunk, kMaxDynamicChunk);
}

}  // namespace

void WorkPool::ExecuteBatch(Batch& batch, uint32_t worker_count) {
  size_t start = batch.next_index.load(std::memory_order_relaxed);
  while (start < batch.count) {
    const size_t limit = batch.stop_at_index.load(std::memory_order_acquire);
    if (start >= limit) {
      break;
    }
    if (batch.cancel != nullptr && batch.cancel->IsCancelled()) {
      batch.cancelled.store(true, std::memory_order_release);
      batch.stop_at_index.store(0u, std::memory_order_release);
      break;
    }

    const size_t remaining = limit - start;
    const size_t chunk = ComputeDynamicChunk(remaining, worker_count);
    const size_t end = start + chunk;
    if (!batch.next_index.compare_exchange_weak(start, end, std::memory_order_acq_rel,
                                                std::memory_order_relaxed)) {
      continue;
    }

    for (size_t i = start; i < end; ++i) {
      if (i >= batch.stop_at_index.load(std::memory_order_acquire)) {
        break;
      }
      if (batch.cancel != nullptr && batch.cancel->IsCancelled()) {
        batch.cancelled.store(true, std::memory_order_release);
        batch.stop_at_index.store(0u, std::memory_order_release);
        break;
      }
      if (!batch.fn(batch.ctx, i)) {
        AtomicMin(batch.stop_at_index, i);
        break;
      }
    }

    start = batch.next_index.load(std::memory_order_relaxed);
  }
}

uint32_t WorkPool::DefaultWorkerCount() noexcept {
  const unsigned int hw = std::thread::hardware_concurrency();
  if (hw == 0u) {
    return 1u;
  }
  return std::min(static_cast<uint32_t>(hw), kMaxDefaultWorkers);
}

WorkPool::WorkPool(uint32_t worker_count) {
  const uint32_t resolved = (worker_count == 0u) ? DefaultWorkerCount() : worker_count;
  worker_count_ = std::clamp(resolved, 1u, kMaxWorkers);

  if (worker_count_ <= 1u) {
    return;
  }

  const size_t queue_capacity =
      std::max(kMinQueueCapacity, static_cast<size_t>(worker_count_) * 32u);
  queue_ring_.assign(queue_capacity, nullptr);

  const uint32_t background_threads = worker_count_ - 1u;
  workers_.reserve(background_threads);
  for (uint32_t i = 0u; i < background_threads; ++i) {
    workers_.emplace_back([this]() noexcept { WorkerLoop(); });
  }
}

WorkPool::~WorkPool() noexcept {
  if (workers_.empty()) {
    return;
  }
  {
    std::scoped_lock lock(queue_mu_);
    stopping_ = true;
  }
  queue_cv_.notify_all();
  for (std::thread& worker : workers_) {
    if (worker.joinable()) {
      worker.join();
    }
  }
}

Status WorkPool::RunParallelFor(size_t count, const CancellationToken* cancel,
                                std::string_view operation, ItemFn fn, void* ctx) {
  if (count == 1u || worker_count_ <= 1u || g_in_worker_context) {
    for (size_t i = 0u; i < count; ++i) {
      if (cancel != nullptr && cancel->IsCancelled()) {
        return cancel->Check(operation);
      }
      if (!fn(ctx, i)) {
        break;
      }
    }
    return OkStatus();
  }

  Batch batch;
  batch.count = count;
  batch.cancel = cancel;
  batch.fn = fn;
  batch.ctx = ctx;
  batch.stop_at_index.store(count, std::memory_order_relaxed);

  uint32_t enqueued = 0u;
  {
    std::scoped_lock lock(queue_mu_);
    if (!stopping_) {
      const size_t max_helpers = std::min<size_t>(workers_.size(), count - 1u);
      const size_t free_slots = queue_ring_.size() - queue_size_;
      enqueued = static_cast<uint32_t>(std::min(max_helpers, free_slots));
      batch.pending_workers = enqueued;
      for (uint32_t h = 0u; h < enqueued; ++h) {
        queue_ring_[queue_tail_] = &batch;
        queue_tail_ = (queue_tail_ + 1u) % queue_ring_.size();
        ++queue_size_;
      }
    }
  }

  if (enqueued == 1u) {
    queue_cv_.notify_one();
  } else if (enqueued > 1u) {
    queue_cv_.notify_all();
  }

  {
    ScopedWorkerContext guard;
    ExecuteBatch(batch, worker_count_);
  }

  if (enqueued > 0u) {
    std::unique_lock<std::mutex> lock(batch.done_mu);
    batch.done_cv.wait(lock, [&batch]() noexcept { return batch.pending_workers == 0u; });
  }

  if (batch.cancelled.load(std::memory_order_acquire)) {
    return cancel->Check(operation);
  }
  return OkStatus();
}

void WorkPool::WorkerLoop() noexcept {
  ScopedWorkerContext guard;
  for (;;) {
    Batch* batch = nullptr;
    {
      std::unique_lock<std::mutex> lock(queue_mu_);
      queue_cv_.wait(lock, [this]() noexcept { return stopping_ || queue_size_ > 0u; });
      if (queue_size_ == 0u) {
        return;
      }
      batch = queue_ring_[queue_head_];
      queue_ring_[queue_head_] = nullptr;
      queue_head_ = (queue_head_ + 1u) % queue_ring_.size();
      --queue_size_;
    }

    ExecuteBatch(*batch, worker_count_);

    {
      std::scoped_lock lock(batch->done_mu);
      if (--batch->pending_workers == 0u) {
        batch->done_cv.notify_one();
      }
    }
  }
}

}  // namespace sv
