/// @file
/// @brief IEEE 1801-2024 (UPF 3.1) Low-Power Intent IR & Checker
///
/// Shared pure-C++23 UPF 3.1 intent representation consumed by `sv++`,
/// `systemc-lp`, `svcc/c++`, and `sv::kdb` (`informal-upf` artifact bridge).
/// Zero third-party dependencies, `-fno-exceptions -fno-rtti`.

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/ir_rtl/netlist.hpp"
#include "sv/sema/elab.hpp"

namespace sv::ir_power {

/// Enumeration `ClampValue`.
enum class ClampValue : uint8_t {
  kZero = 0,
  kOne = 1,
  kLatch = 2,
  kAny = 3,
};

/// Enumeration `IsolationSense`.
enum class IsolationSense : uint8_t {
  kHigh = 0,
  kLow = 1,
};

/// Enumeration `PowerStateKind`.
enum class PowerStateKind : uint8_t {
  kOn = 0,
  kOff = 1,
  kRetain = 2,
  kPartialOn = 3,
};

/// Represents `SupplyPort` (supply port).
struct SupplyPort {
  /// Identifier name.
  std::string name;
  /// Target hierarchical scope path.
  std::string scope;
  /// Direction.
  std::string direction = "in";
};

/// Represents `SupplyNet` (supply net).
struct SupplyNet {
  /// Identifier name.
  std::string name;
  /// Target hierarchical scope path.
  std::string scope;
  /// Target power or clock domain name.
  std::string domain;
  /// Connected ports.
  std::vector<std::string> connected_ports;
};

/// Represents `SupplySet` (supply set).
struct SupplySet {
  /// Identifier name.
  std::string name;
  /// Target hierarchical scope path.
  std::string scope;
  /// Power net.
  std::string power_net;
  /// Ground net.
  std::string ground_net;
  /// Nwell net.
  std::string nwell_net;
  /// Pwell net.
  std::string pwell_net;
};

/// Represents `PowerDomain` (power domain).
struct PowerDomain {
  /// Identifier name.
  std::string name;
  /// Target hierarchical scope path.
  std::string scope;
  /// Include scope.
  bool include_scope = false;
  /// Contained element expressions or entries.
  std::vector<std::string> elements;
  /// Primary supply set.
  std::string primary_supply_set;
  /// Primary power net.
  std::string primary_power_net;
  /// Primary ground net.
  std::string primary_ground_net;
};

/// Represents `PowerSwitch` (power switch).
struct PowerSwitch {
  /// Identifier name.
  std::string name;
  /// Target power or clock domain name.
  std::string domain;
  /// Input supply.
  std::string input_supply;
  /// Output supply.
  std::string output_supply;
  /// Control port.
  std::string control_port;
  /// Ack port.
  std::string ack_port;
  /// Active high.
  bool active_high = true;
};

/// Represents `IsolationRule` (isolation rule).
struct IsolationRule {
  /// Identifier name.
  std::string name;
  /// Target power or clock domain name.
  std::string domain;
  /// Isolation supply set.
  std::string isolation_supply_set;
  /// Isolation power net.
  std::string isolation_power_net;
  /// Isolation signal.
  std::string isolation_signal;
  /// Clamp value.
  ClampValue clamp_value = ClampValue::kZero;
  /// Sense.
  IsolationSense sense = IsolationSense::kHigh;
  std::string location = "parent";  ///< "self", "parent", "fanout", "automatic"
  /// Applies to.
  std::string applies_to = "outputs";
  /// Contained element expressions or entries.
  std::vector<std::string> elements;
};

/// Represents `RetentionRule` (retention rule).
struct RetentionRule {
  /// Identifier name.
  std::string name;
  /// Target power or clock domain name.
  std::string domain;
  /// Retention supply set.
  std::string retention_supply_set;
  /// Retention power net.
  std::string retention_power_net;
  /// Save signal.
  std::string save_signal;
  /// Restore signal.
  std::string restore_signal;
  /// Save active high.
  bool save_active_high = true;
  /// Restore active high.
  bool restore_active_high = true;
  /// Contained element expressions or entries.
  std::vector<std::string> elements;
};

/// Represents `LevelShifterRule` (level shifter rule).
struct LevelShifterRule {
  /// Identifier name.
  std::string name;
  /// Target power or clock domain name.
  std::string domain;
  std::string rule = "both";  ///< "low_to_high", "high_to_low", "both"
  /// Location.
  std::string location = "parent";
  /// Applies to.
  std::string applies_to = "outputs";
  /// Contained element expressions or entries.
  std::vector<std::string> elements;
};

/// Represents `PowerState` (power state).
struct PowerState {
  std::string object_name;  ///< Supply set or power domain name.
  /// State name.
  std::string state_name;
  /// Discriminator kind tag.
  PowerStateKind kind = PowerStateKind::kOn;
  /// Voltage nom.
  std::optional<double> voltage_nom;
  /// Simstate.
  std::string simstate;
};

/// Represents `PstRow` (pst row).
struct PstRow {
  /// State name.
  std::string state_name;
  /// Supply states.
  std::vector<std::string> supply_states;
};

/// Represents `PstTransition` (pst transition).
struct PstTransition {
  /// Pst name.
  std::string pst_name;
  /// From state.
  std::string from_state;
  /// To state.
  std::string to_state;
  /// Flag indicating whether is illegal.
  bool is_illegal = false;
};

/// Represents `PowerStateTable` (power state table).
struct PowerStateTable {
  /// Identifier name.
  std::string name;
  /// Supplies.
  std::vector<std::string> supplies;
  /// Rows.
  std::vector<PstRow> rows;
  /// Transitions.
  std::vector<PstTransition> transitions;
};

/// Canonical IEEE 1801-2024 (UPF 3.1) / Si2 CPF 2.0 low-power intent graph.
struct PowerIntent {
  /// Upf version.
  std::string upf_version = "3.1";
  /// Top scope.
  std::string top_scope;
  /// Supply ports.
  std::vector<SupplyPort> supply_ports;
  /// Supply nets.
  std::vector<SupplyNet> supply_nets;
  /// Supply sets.
  std::vector<SupplySet> supply_sets;
  /// Domains.
  std::vector<PowerDomain> domains;
  /// Switches.
  std::vector<PowerSwitch> switches;
  /// Isolations.
  std::vector<IsolationRule> isolations;
  /// Retentions.
  std::vector<RetentionRule> retentions;
  /// Level shifters.
  std::vector<LevelShifterRule> level_shifters;
  /// Power states.
  std::vector<PowerState> power_states;
  /// Psts.
  std::vector<PowerStateTable> psts;
  std::vector<std::pair<std::string, std::string>> orphan_pst_states;  ///< (pst_name, state_name)
  /// Orphan pst transitions.
  std::vector<PstTransition> orphan_pst_transitions;

  /// Find domain.
  [[nodiscard]] const PowerDomain* FindDomain(std::string_view name) const noexcept;
  /// Find supply set.
  [[nodiscard]] const SupplySet* FindSupplySet(std::string_view name) const noexcept;
  /// Returns `true` when has switchable domain.
  [[nodiscard]] bool HasSwitchableDomain(std::string_view domain_name) const noexcept;
};

/// Enumeration `LpViolationSeverity`.
enum class LpViolationSeverity : uint8_t {
  kWarning = 0,
  kError = 1,
};

/// Represents `LpViolation` (lp violation).
struct LpViolation {
  std::string rule_id;  ///< e.g. "LP-ISO-001", "LP-ISO-002", "LP-RET-001", "LP-DOM-001"
  /// Diagnostic severity level.
  LpViolationSeverity severity = LpViolationSeverity::kError;
  /// Target power or clock domain name.
  std::string domain;
  /// Target.
  std::string target;
  /// Human-readable diagnostic or status message.
  std::string message;
};

/// Parses an IEEE 1801-2024 UPF script from source text (resolving `load_upf` relative to
/// `base_dir` when non-empty).
[[nodiscard]] Result<PowerIntent> ParseUpf(std::string_view source,
                                           const std::filesystem::path& base_dir = {},
                                           DiagnosticBag* diags = nullptr);

/// Parses a UPF file from disk.
[[nodiscard]] Result<PowerIntent> ParseUpfFile(const std::filesystem::path& path,
                                               DiagnosticBag* diags = nullptr);

/// Parses a Si2 Common Power Format (CPF 2.0) script from source text and lowers it into
/// the canonical `PowerIntent` IR for parity validation (`ValidatePowerIntent`) and JSON export.
[[nodiscard]] Result<PowerIntent> ParseCpf(std::string_view source, DiagnosticBag* diags = nullptr);

/// Parses a Si2 CPF 2.0 file from disk.
[[nodiscard]] Result<PowerIntent> ParseCpfFile(const std::filesystem::path& path,
                                               DiagnosticBag* diags = nullptr);

/// Runs static IEEE 1801 structural and semantic low-power checks against `intent`
/// and optional elaborated hierarchy (`design`) / word-level RTL netlist (`nl`).
[[nodiscard]] std::vector<LpViolation> ValidatePowerIntent(
    const PowerIntent& intent, const sema::ElaboratedDesign* design = nullptr,
    const ir_rtl::Netlist* nl = nullptr);

/// Emits a deterministic RFC 8259 JSON summary of `intent` for interop with `sv++`,
/// `systemc-lp`, `svcc/c++`, and `informal-upf`.
[[nodiscard]] std::string DumpPowerIntentJson(const PowerIntent& intent);

}  // namespace sv::ir_power
