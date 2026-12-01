// =============================================================================
// sv/mcp/task_store.hpp — Durable Thread-Safe MCP 2026-07-28 Task Store
// =============================================================================
//
// Zero-dependency, `-fno-exceptions -fno-rtti`, TSan-clean durable task state
// store implementing the MCP `2026-07-28` `io.modelcontextprotocol/tasks`
// lifecycle (`working`, `input_required`, `completed`, `failed`, `cancelled`).
//
// Every task owns a cooperative `sv::CancellationSource`, so `CancelTask` (via
// `tasks/cancel` or `notifications/cancelled`) immediately signals the task's
// `sv::CancellationToken` with `CancelReason::kUserRequested`.
// =============================================================================

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/cancel.hpp"

namespace sv::mcp {

/// Lifecycle state for an MCP `io.modelcontextprotocol/tasks` task.
enum class TaskStatus : uint8_t {
  kWorking = 0,
  kInputRequired = 1,
  kCompleted = 2,
  kFailed = 3,
  kCancelled = 4,
};

/// Returns the canonical MCP lowercase status string for `status`.
[[nodiscard]] std::string_view TaskStatusName(TaskStatus status) noexcept;

/// Generates a high-entropy opaque UUIDv4-style handle (optionally prefixed with `prefix-`).
[[nodiscard]] std::string GenerateOpaqueId(std::string_view prefix = {});

/// Immutable value snapshot of one tracked MCP task record.
struct TaskRecord {
  std::string task_id;
  std::string tool_name;
  TaskStatus status = TaskStatus::kWorking;
  uint32_t progress_percent = 0;  ///< Clamped to `[0, 100]`.
  std::string status_message;
  std::string result_json;
  std::string error_message;
  uint32_t ttl_ms = 300000;
  uint32_t poll_interval_ms = 500;
  uint64_t created_seq = 0;
  uint64_t updated_seq = 0;
};

/// Thread-safe store managing durable MCP task state and linked `CancellationSource`s.
class TaskStore {
 public:
  TaskStore() = default;
  ~TaskStore() = default;

  TaskStore(const TaskStore&) = delete;
  TaskStore& operator=(const TaskStore&) = delete;
  TaskStore(TaskStore&&) = delete;
  TaskStore& operator=(TaskStore&&) = delete;

  /// Creates a new task in `kWorking` state with an owned `CancellationSource` and
  /// returns `{task_id, cancel_token}`.
  [[nodiscard]] std::pair<std::string, CancellationToken> CreateTask(
      std::string tool_name, uint32_t ttl_ms = 300000, uint32_t poll_interval_ms = 500);

  /// Updates progress (`percent` clamped to `0..100`) and status message on a non-terminal task.
  bool UpdateProgress(std::string_view task_id, uint32_t percent, std::string message = {});

  /// Transitions a non-terminal task to `kCompleted` with `result_json` and `progress_percent=100`.
  bool CompleteTask(std::string_view task_id, std::string result_json,
                    std::string status_message = "completed");

  /// Transitions a non-terminal task to `kFailed` with `error_message`.
  bool FailTask(std::string_view task_id, std::string error_message);

  /// Transitions a non-terminal task to `kInputRequired` with an input prompt.
  bool RequestInput(std::string_view task_id, std::string prompt);

  /// Triggers `CancellationSource::Cancel(CancelReason::kUserRequested)` and transitions
  /// any non-terminal task to `kCancelled`. Returns false if `task_id` does not exist or
  /// was already completed/failed.
  bool CancelTask(std::string_view task_id, std::string reason = "cancelled by client");

  /// Returns a thread-safe value copy of `task_id`'s record, or `std::nullopt` if unknown.
  [[nodiscard]] std::optional<TaskRecord> GetTask(std::string_view task_id) const;

  /// Returns all tracked task records sorted deterministically by `(created_seq, task_id)`.
  [[nodiscard]] std::vector<TaskRecord> ListTasks() const;

  /// Serializes `record` into valid RFC 8259 JSON for MCP `tasks/*` responses.
  [[nodiscard]] static std::string DumpTaskJson(const TaskRecord& record);

 private:
  struct TaskEntry {
    TaskRecord record;
    CancellationSource cancel_source;
  };

  [[nodiscard]] static bool IsTerminal(TaskStatus status) noexcept;

  mutable std::mutex mu_;
  uint64_t next_seq_ = 0;
  std::map<std::string, TaskEntry, std::less<>> tasks_;
};

}  // namespace sv::mcp
