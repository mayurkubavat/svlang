/// @file
/// @brief Lock-free cooperative cancellation token and source implementation.
///
/// Invariant: once cancelled, `CancellationToken::IsCancelled()` monotonically remains true.

#include "sv/base/cancel.hpp"

#include <string>

namespace sv {

Status CancellationToken::Check(std::string_view operation) const {
  if (!IsCancelled()) {
    return OkStatus();
  }
  std::string msg = "operation cancelled";
  if (!operation.empty()) {
    msg.append(": ");
    msg.append(operation);
  }
  switch (Reason()) {
    case CancelReason::kPendingWrite:
      msg.append(" (superseded by newer workspace revision)");
      break;
    case CancelReason::kBudgetExceeded:
      msg.append(" (budget exceeded)");
      break;
    case CancelReason::kUserRequested:
    case CancelReason::kNone:
      break;
  }
  return std::unexpected(Error::Make(ErrorCode::kCancelled, std::move(msg)));
}

}  // namespace sv
