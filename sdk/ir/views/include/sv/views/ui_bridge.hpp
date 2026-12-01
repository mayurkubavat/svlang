// =============================================================================
// sv/views/ui_bridge.hpp — Host-Agnostic Semantic UI Bridge & HITL Decisions
// =============================================================================
//
// Decouples waveform viewers, schematic/hierarchy panels, MCP/WCP/DAP servers,
// and interactive GUI hosts through a structured semantic state snapshot and
// typed command protocol:
//
//   * `UiState` (`schema: "svsdk.ui_state/1"`): active panel, time viewport
//     `[t_start, t_end]` + primary/secondary cursors, watched signals,
//     highlighted causal cone, selected scope, annotations, HITL decision
//     cards (`UiDecision`), and monotonic `revision`.
//   * `UiCommand`: strongly-typed `std::variant` covering panel/viewport/signal
//     mutations, annotations, and human-in-the-loop decision lifecycle.
//   * `UiBridge` / `HeadlessUiBridge`: pure C++23 thread-safe in-memory state
//     bridge with zero GUI, HTTP, or socket dependencies.
// =============================================================================

#pragma once

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "sv/base/error.hpp"

namespace sv::views {

/// Severity level attached to a `UiAnnotation`.
enum class AnnotationSeverity : uint8_t {
  kInfo = 0,
  kWarning = 1,
  kError = 2,
};

/// Returns the canonical lowercase name (`"info"`, `"warning"`, `"error"`).
[[nodiscard]] std::string_view AnnotationSeverityName(AnnotationSeverity sev) noexcept;

/// Time-domain waveform viewport and cursor state.
struct UiViewport {
  uint64_t t_start = 0;
  uint64_t t_end = 100;
  std::optional<uint64_t> cursor_primary;
  std::optional<uint64_t> cursor_secondary;

  bool operator==(const UiViewport&) const noexcept = default;
};

/// Timestamped semantic marker attached to the timeline or a specific signal.
struct UiAnnotation {
  uint64_t id = 0;
  uint64_t time = 0;
  std::optional<std::string> signal_path;
  std::string label;
  AnnotationSeverity severity = AnnotationSeverity::kInfo;

  bool operator==(const UiAnnotation&) const noexcept = default;
};

/// Lifecycle state of a human-in-the-loop `UiDecision`.
enum class DecisionStateKind : uint8_t {
  kPending = 0,
  kResolved = 1,
  kDismissed = 2,
};

/// Returns the canonical lowercase name (`"pending"`, `"resolved"`, `"dismissed"`).
[[nodiscard]] std::string_view DecisionStateKindName(DecisionStateKind kind) noexcept;

/// Selectable choice presented inside a `UiDecision` card.
struct DecisionOption {
  std::string id;
  std::string label;
  std::string description;

  bool operator==(const DecisionOption&) const noexcept = default;
};

/// Human-in-the-loop decision card proposed by tools/agents and resolved by a user.
struct UiDecision {
  uint64_t id = 0;
  std::string title;
  std::string summary;
  std::vector<DecisionOption> options;
  DecisionStateKind state = DecisionStateKind::kPending;
  std::optional<std::string> resolved_option_id;
  std::optional<std::string> resolved_note;

  bool operator==(const UiDecision&) const noexcept = default;
};

/// Structured semantic snapshot of the live UI (`schema: "svsdk.ui_state/1"`).
struct UiState {
  static constexpr std::string_view kSchema = "svsdk.ui_state/1";

  std::string active_panel = "waveform";
  std::optional<std::string> session_id;
  UiViewport viewport;
  std::vector<std::string> watched_signals;
  std::vector<std::string> highlighted_cone;
  std::optional<std::string> selected_scope;
  std::vector<UiAnnotation> annotations;
  std::vector<UiDecision> decisions;
  uint64_t revision = 0;

  /// Serializes this snapshot to deterministic RFC 8259 JSON (`"schema":"svsdk.ui_state/1"`).
  [[nodiscard]] std::string ToJson() const;

  /// Parses a `UiState` snapshot from RFC 8259 JSON.
  [[nodiscard]] static Result<UiState> FromJson(std::string_view json);

  bool operator==(const UiState&) const noexcept = default;
};

/// Switches the active host UI panel (e.g. `"waveform"`, `"schematic"`, `"source"`).
struct CmdSetPanel {
  std::string panel;
};

/// Updates the visible time window and optional primary/secondary cursors.
struct CmdFocusTime {
  uint64_t t_start = 0;
  uint64_t t_end = 0;
  std::optional<uint64_t> cursor_primary;
  std::optional<uint64_t> cursor_secondary;
};

/// Appends unique signal paths to `watched_signals`.
struct CmdAddSignals {
  std::vector<std::string> signals;
};

/// Removes matching signal paths from `watched_signals`.
struct CmdRemoveSignals {
  std::vector<std::string> signals;
};

/// Replaces `watched_signals` with the deduplicated list in `signals`.
struct CmdSetWatchedSignals {
  std::vector<std::string> signals;
};

/// Sets the highlighted causal/logic cone signal paths.
struct CmdHighlightCone {
  std::vector<std::string> signals;
};

/// Sets the currently selected hierarchical scope path.
struct CmdSelectScope {
  std::string scope;
};

/// Adds a timestamped annotation and assigns a monotonic annotation ID.
struct CmdAddAnnotation {
  uint64_t time = 0;
  std::optional<std::string> signal_path;
  std::string label;
  AnnotationSeverity severity = AnnotationSeverity::kInfo;
};

/// Removes all annotations from the UI state.
struct CmdClearAnnotations {};

/// Proposes a new pending human-in-the-loop decision card and assigns its ID.
struct CmdProposeDecision {
  std::string title;
  std::string summary;
  std::vector<DecisionOption> options;
};

/// Marks a decision card resolved with the chosen `option_id` and optional `note`.
struct CmdResolveDecision {
  uint64_t decision_id = 0;
  std::string option_id;
  std::optional<std::string> note;
};

/// Marks a decision card dismissed without selecting an option.
struct CmdDismissDecision {
  uint64_t decision_id = 0;
};

/// Strongly-typed UI command variant dispatched through `UiBridge::Apply`.
using UiCommand =
    std::variant<CmdSetPanel, CmdFocusTime, CmdAddSignals, CmdRemoveSignals, CmdSetWatchedSignals,
                 CmdHighlightCone, CmdSelectScope, CmdAddAnnotation, CmdClearAnnotations,
                 CmdProposeDecision, CmdResolveDecision, CmdDismissDecision>;

/// Serializes a `UiCommand` to deterministic RFC 8259 JSON.
[[nodiscard]] std::string UiCommandToJson(const UiCommand& cmd);

/// Parses a `UiCommand` from RFC 8259 JSON.
[[nodiscard]] Result<UiCommand> UiCommandFromJson(std::string_view json);

/// Abstract host-agnostic semantic UI bridge.
class UiBridge {
 public:
  virtual ~UiBridge() = default;

  /// Returns an immutable value snapshot of the current semantic UI state.
  [[nodiscard]] virtual UiState Snapshot() const = 0;

  /// Applies `cmd` atomically, increments `revision`, and returns the updated snapshot.
  virtual UiState Apply(const UiCommand& cmd) = 0;
};

/// Deterministic, thread-safe in-memory `UiBridge` for headless tools, tests, and controllers.
class HeadlessUiBridge : public UiBridge {
 public:
  explicit HeadlessUiBridge(std::optional<std::string> session_id = std::nullopt);

  /// Binds or clears the active session identifier and increments `revision`.
  void BindSession(std::optional<std::string> session_id);

  /// Replaces the internal state snapshot and advances monotonic ID watermarks.
  void SyncFrom(UiState state);

  [[nodiscard]] UiState Snapshot() const override;
  UiState Apply(const UiCommand& cmd) override;

 private:
  mutable std::mutex mu_;
  UiState state_;
  uint64_t next_annotation_id_ = 0;
  uint64_t next_decision_id_ = 0;
};

}  // namespace sv::views
