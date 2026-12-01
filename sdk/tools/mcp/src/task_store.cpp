#include "sv/mcp/task_store.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/format.hpp"

namespace sv::mcp {

namespace {

constexpr uint64_t SplitMix64(uint64_t x) noexcept {
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30u)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27u)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31u);
}

std::string EscapeJsonString(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  out.push_back('"');
  for (const char ch : s) {
    const auto u = static_cast<unsigned char>(ch);
    switch (ch) {
      case '"':
        out.append("\\\"");
        break;
      case '\\':
        out.append("\\\\");
        break;
      case '\b':
        out.append("\\b");
        break;
      case '\f':
        out.append("\\f");
        break;
      case '\n':
        out.append("\\n");
        break;
      case '\r':
        out.append("\\r");
        break;
      case '\t':
        out.append("\\t");
        break;
      default:
        if (u < 0x20u) {
          out.append("\\u00");
          out.append(sv::FormatHex2(u));
        } else {
          out.push_back(ch);
        }
        break;
    }
  }
  out.push_back('"');
  return out;
}

bool LooksLikeJsonValue(std::string_view s) noexcept {
  size_t i = 0;
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) {
    ++i;
  }
  if (i >= s.size()) {
    return false;
  }
  const char c = s[i];
  return c == '{' || c == '[' || c == '"' || c == '-' || (c >= '0' && c <= '9') ||
         s.substr(i).starts_with("true") || s.substr(i).starts_with("false") ||
         s.substr(i).starts_with("null");
}

}  // namespace

std::string_view TaskStatusName(TaskStatus status) noexcept {
  switch (status) {
    case TaskStatus::kWorking:
      return "working";
    case TaskStatus::kInputRequired:
      return "input_required";
    case TaskStatus::kCompleted:
      return "completed";
    case TaskStatus::kFailed:
      return "failed";
    case TaskStatus::kCancelled:
      return "cancelled";
  }
  return "working";
}

std::string GenerateOpaqueId(std::string_view prefix) {
  static std::atomic<uint64_t> g_counter{1u};
  const uint64_t seq = g_counter.fetch_add(1u, std::memory_order_relaxed);
  const auto steady_ns =
      static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
  const auto sys_ns =
      static_cast<uint64_t>(std::chrono::system_clock::now().time_since_epoch().count());
  const auto addr_bits = static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(&seq));

  const uint64_t s0 = SplitMix64(seq ^ (steady_ns * 0x9e3779b97f4a7c15ULL) ^ addr_bits);
  const uint64_t s1 = SplitMix64(s0 ^ sys_ns ^ (seq << 17u));

  // Encode 128 bits as RFC 4122 UUIDv4-style hex (`8-4-4-4-12`).
  std::array<uint8_t, 16> bytes{};
  for (size_t i = 0; i < 8; ++i) {
    bytes[i] = static_cast<uint8_t>((s0 >> (i * 8u)) & 0xFFu);
    bytes[8 + i] = static_cast<uint8_t>((s1 >> (i * 8u)) & 0xFFu);
  }
  // Set version 4 and RFC 4122 variant bits.
  bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0Fu) | 0x40u);
  bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3Fu) | 0x80u);

  static constexpr std::string_view kHex = "0123456789abcdef";
  std::string out;
  out.reserve(prefix.size() + 37u);
  if (!prefix.empty()) {
    out.append(prefix);
    out.push_back('-');
  }
  for (size_t i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) {
      out.push_back('-');
    }
    out.push_back(kHex[(static_cast<uint32_t>(bytes[i]) >> 4u) & 0x0Fu]);
    out.push_back(kHex[static_cast<uint32_t>(bytes[i]) & 0x0Fu]);
  }
  return out;
}

bool TaskStore::IsTerminal(TaskStatus status) noexcept {
  return status == TaskStatus::kCompleted || status == TaskStatus::kFailed ||
         status == TaskStatus::kCancelled;
}

std::pair<std::string, CancellationToken> TaskStore::CreateTask(std::string tool_name,
                                                                uint32_t ttl_ms,
                                                                uint32_t poll_interval_ms) {
  std::scoped_lock lock(mu_);
  std::string id = GenerateOpaqueId("task");
  while (tasks_.contains(id)) {
    id = GenerateOpaqueId("task");
  }
  const uint64_t seq = ++next_seq_;

  TaskEntry entry;
  entry.record = TaskRecord{
      .task_id = id,
      .tool_name = std::move(tool_name),
      .status = TaskStatus::kWorking,
      .progress_percent = 0u,
      .status_message = "working",
      .result_json = {},
      .error_message = {},
      .ttl_ms = ttl_ms,
      .poll_interval_ms = poll_interval_ms,
      .created_seq = seq,
      .updated_seq = seq,
  };
  CancellationToken token = entry.cancel_source.Token();
  tasks_.emplace(id, std::move(entry));
  return {std::move(id), std::move(token)};
}

bool TaskStore::UpdateProgress(std::string_view task_id, uint32_t percent, std::string message) {
  std::scoped_lock lock(mu_);
  const auto it = tasks_.find(task_id);
  if (it == tasks_.end() || IsTerminal(it->second.record.status)) {
    return false;
  }
  it->second.record.progress_percent = std::min(percent, 100u);
  if (!message.empty()) {
    it->second.record.status_message = std::move(message);
  }
  it->second.record.updated_seq = ++next_seq_;
  return true;
}

bool TaskStore::CompleteTask(std::string_view task_id, std::string result_json,
                             std::string status_message) {
  std::scoped_lock lock(mu_);
  const auto it = tasks_.find(task_id);
  if (it == tasks_.end() || IsTerminal(it->second.record.status)) {
    return false;
  }
  it->second.record.status = TaskStatus::kCompleted;
  it->second.record.progress_percent = 100u;
  it->second.record.result_json = std::move(result_json);
  it->second.record.status_message = std::move(status_message);
  it->second.record.error_message.clear();
  it->second.record.updated_seq = ++next_seq_;
  return true;
}

bool TaskStore::FailTask(std::string_view task_id, std::string error_message) {
  std::scoped_lock lock(mu_);
  const auto it = tasks_.find(task_id);
  if (it == tasks_.end() || IsTerminal(it->second.record.status)) {
    return false;
  }
  it->second.record.status = TaskStatus::kFailed;
  it->second.record.status_message = error_message;
  it->second.record.error_message = std::move(error_message);
  it->second.record.updated_seq = ++next_seq_;
  return true;
}

bool TaskStore::RequestInput(std::string_view task_id, std::string prompt) {
  std::scoped_lock lock(mu_);
  const auto it = tasks_.find(task_id);
  if (it == tasks_.end() || IsTerminal(it->second.record.status)) {
    return false;
  }
  it->second.record.status = TaskStatus::kInputRequired;
  it->second.record.status_message = std::move(prompt);
  it->second.record.updated_seq = ++next_seq_;
  return true;
}

bool TaskStore::CancelTask(std::string_view task_id, std::string reason) {
  std::scoped_lock lock(mu_);
  const auto it = tasks_.find(task_id);
  if (it == tasks_.end()) {
    return false;
  }
  if (it->second.record.status == TaskStatus::kCompleted ||
      it->second.record.status == TaskStatus::kFailed) {
    return false;
  }
  it->second.cancel_source.Cancel(CancelReason::kUserRequested);
  if (it->second.record.status != TaskStatus::kCancelled) {
    it->second.record.status = TaskStatus::kCancelled;
    it->second.record.status_message = reason.empty() ? "cancelled" : std::move(reason);
    it->second.record.updated_seq = ++next_seq_;
  }
  return true;
}

std::optional<TaskRecord> TaskStore::GetTask(std::string_view task_id) const {
  std::scoped_lock lock(mu_);
  const auto it = tasks_.find(task_id);
  if (it == tasks_.end()) {
    return std::nullopt;
  }
  return it->second.record;
}

std::vector<TaskRecord> TaskStore::ListTasks() const {
  std::vector<TaskRecord> out;
  {
    std::scoped_lock lock(mu_);
    out.reserve(tasks_.size());
    for (const auto& [_, entry] : tasks_) {
      out.push_back(entry.record);
    }
  }
  std::ranges::sort(out, [](const TaskRecord& a, const TaskRecord& b) {
    if (a.created_seq != b.created_seq) {
      return a.created_seq < b.created_seq;
    }
    return a.task_id < b.task_id;
  });
  return out;
}

std::string TaskStore::DumpTaskJson(const TaskRecord& record) {
  std::string out;
  out.reserve(256 + record.result_json.size() + record.status_message.size());
  out.append("{\"taskId\":");
  out.append(EscapeJsonString(record.task_id));
  out.append(",\"toolName\":");
  out.append(EscapeJsonString(record.tool_name));
  out.append(",\"status\":");
  out.append(EscapeJsonString(TaskStatusName(record.status)));
  out.append(",\"progressPercent\":");
  out.append(std::to_string(record.progress_percent));
  out.append(",\"statusMessage\":");
  out.append(EscapeJsonString(record.status_message));
  out.append(",\"ttl\":");
  out.append(std::to_string(record.ttl_ms));
  out.append(",\"pollInterval\":");
  out.append(std::to_string(record.poll_interval_ms));
  out.append(",\"createdSeq\":");
  out.append(std::to_string(record.created_seq));
  out.append(",\"updatedSeq\":");
  out.append(std::to_string(record.updated_seq));
  out.append(",\"result\":");
  if (record.result_json.empty()) {
    out.append("null");
  } else if (LooksLikeJsonValue(record.result_json)) {
    out.append(record.result_json);
  } else {
    out.append(EscapeJsonString(record.result_json));
  }
  out.append(",\"error\":");
  if (record.error_message.empty()) {
    out.append("null");
  } else {
    out.append(EscapeJsonString(record.error_message));
  }
  out.push_back('}');
  return out;
}

}  // namespace sv::mcp
