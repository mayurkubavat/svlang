// =============================================================================
// sv/base/cancel.hpp — Cooperative Lock-Free Cancellation for Query & Tool APIs
// =============================================================================
//
// Because `svlang/c++` compiles with `-fno-exceptions -fno-rtti`, long-running
// incremental queries, elaborations, passes, and MCP/LSP handlers propagate
// cancellation deterministically through `sv::Status` (`ErrorCode::kCancelled`)
// using lightweight atomic `CancellationToken` checks.
// =============================================================================

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string_view>

#include "sv/base/error.hpp"

namespace sv {

/// Reason code recorded when a `CancellationSource` is triggered.
enum class CancelReason : uint8_t {
  kNone = 0,
  kPendingWrite = 1,    ///< `AnalysisHost::ApplyChange` superseded this snapshot.
  kUserRequested = 2,   ///< Explicit caller / MCP `notifications/cancelled` / LSP cancel.
  kBudgetExceeded = 3,  ///< Time or resource cap reached.
};

/// Lightweight copyable read-only handle polled by queries and passes.
class CancellationToken {
 public:
  /// Constructs a non-cancellable token (fast no-op for batch CLI invocations).
  CancellationToken() noexcept = default;

  /// Returns true if cancellation has been requested.
  [[nodiscard]] bool IsCancelled() const noexcept {
    return state_ != nullptr && state_->reason.load(std::memory_order_acquire) != 0u;
  }

  /// Returns the cancellation reason (`CancelReason::kNone` when not cancelled).
  [[nodiscard]] CancelReason Reason() const noexcept {
    if (state_ == nullptr) {
      return CancelReason::kNone;
    }
    return static_cast<CancelReason>(state_->reason.load(std::memory_order_acquire));
  }

  /// Returns `OkStatus()` if active, or `ErrorCode::kCancelled` if cancelled.
  [[nodiscard]] Status Check(std::string_view operation = {}) const;

  /// Returns a non-cancellable token.
  [[nodiscard]] static CancellationToken None() noexcept { return CancellationToken{}; }

 private:
  friend class CancellationSource;

  struct State {
    std::atomic<uint8_t> reason{0u};
  };

  explicit CancellationToken(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}

  std::shared_ptr<State> state_;
};

/// Owning producer handle that issues linked `CancellationToken`s.
class CancellationSource {
 public:
  CancellationSource() : state_(std::make_shared<CancellationToken::State>()) {}

  /// Requests cancellation for all tokens issued by this source.
  void Cancel(CancelReason reason = CancelReason::kUserRequested) noexcept {
    if (state_ == nullptr) {
      return;
    }
    const auto code =
        static_cast<uint8_t>(reason == CancelReason::kNone ? CancelReason::kUserRequested : reason);
    uint8_t expected = 0u;
    (void)state_->reason.compare_exchange_strong(expected, code, std::memory_order_acq_rel,
                                                 std::memory_order_acquire);
  }

  [[nodiscard]] bool IsCancelled() const noexcept {
    return state_ != nullptr && state_->reason.load(std::memory_order_acquire) != 0u;
  }

  [[nodiscard]] CancellationToken Token() const noexcept { return CancellationToken(state_); }

 private:
  std::shared_ptr<CancellationToken::State> state_;
};

}  // namespace sv
