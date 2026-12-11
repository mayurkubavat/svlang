// =============================================================================
// sv/ir_power/upf.hpp — IEEE 1801-2024 (UPF 3.1) Low-Power Intent IR & Checker
// =============================================================================
// Shared pure-C++23 UPF 3.1 intent representation consumed by `sv++`,
// `systemc-lp`, `svcc/c++`, and `sv::kdb` (`informal-upf` artifact bridge).
// Zero third-party dependencies, `-fno-exceptions -fno-rtti`.
// =============================================================================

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

enum class ClampValue : uint8_t {
  kZero = 0,
  kOne = 1,
  kLatch = 2,
  kAny = 3,
};

enum class IsolationSense : uint8_t {
  kHigh = 0,
  kLow = 1,
};

enum class PowerStateKind : uint8_t {
  kOn = 0,
  kOff = 1,
  kRetain = 2,
  kPartialOn = 3,
};

struct SupplyPort {
  std::string name;
  std::string scope;
  std::string direction = "in";
};

struct SupplyNet {
  std::string name;
  std::string scope;
  std::string domain;
  std::vector<std::string> connected_ports;
};

struct SupplySet {
  std::string name;
  std::string scope;
  std::string power_net;
  std::string ground_net;
  std::string nwell_net;
  std::string pwell_net;
};

struct PowerDomain {
  std::string name;
  std::string scope;
  bool include_scope = false;
  std::vector<std::string> elements;
  std::string primary_supply_set;
  std::string primary_power_net;
  std::string primary_ground_net;
};

struct PowerSwitch {
  std::string name;
  std::string domain;
  std::string input_supply;
  std::string output_supply;
  std::string control_port;
  std::string ack_port;
  bool active_high = true;
};

struct IsolationRule {
  std::string name;
  std::string domain;
  std::string isolation_supply_set;
  std::string isolation_power_net;
  std::string isolation_signal;
  ClampValue clamp_value = ClampValue::kZero;
  IsolationSense sense = IsolationSense::kHigh;
  std::string location = "parent";  ///< "self", "parent", "fanout", "automatic"
  std::string applies_to = "outputs";
  std::vector<std::string> elements;
};

struct RetentionRule {
  std::string name;
  std::string domain;
  std::string retention_supply_set;
  std::string retention_power_net;
  std::string save_signal;
  std::string restore_signal;
  bool save_active_high = true;
  bool restore_active_high = true;
  std::vector<std::string> elements;
};

struct LevelShifterRule {
  std::string name;
  std::string domain;
  std::string rule = "both";  ///< "low_to_high", "high_to_low", "both"
  std::string location = "parent";
  std::string applies_to = "outputs";
  std::vector<std::string> elements;
};

struct PowerState {
  std::string object_name;  ///< Supply set or power domain name.
  std::string state_name;
  PowerStateKind kind = PowerStateKind::kOn;
  std::optional<double> voltage_nom;
  std::string simstate;
};

struct PstRow {
  std::string state_name;
  std::vector<std::string> supply_states;
};

struct PstTransition {
  std::string pst_name;
  std::string from_state;
  std::string to_state;
  bool is_illegal = false;
};

struct PowerStateTable {
  std::string name;
  std::vector<std::string> supplies;
  std::vector<PstRow> rows;
  std::vector<PstTransition> transitions;
};

/// Canonical IEEE 1801-2024 (UPF 3.1) / Si2 CPF 2.0 low-power intent graph.
struct PowerIntent {
  std::string upf_version = "3.1";
  std::string top_scope;
  std::vector<SupplyPort> supply_ports;
  std::vector<SupplyNet> supply_nets;
  std::vector<SupplySet> supply_sets;
  std::vector<PowerDomain> domains;
  std::vector<PowerSwitch> switches;
  std::vector<IsolationRule> isolations;
  std::vector<RetentionRule> retentions;
  std::vector<LevelShifterRule> level_shifters;
  std::vector<PowerState> power_states;
  std::vector<PowerStateTable> psts;
  std::vector<std::pair<std::string, std::string>> orphan_pst_states;  ///< (pst_name, state_name)
  std::vector<PstTransition> orphan_pst_transitions;

  [[nodiscard]] const PowerDomain* FindDomain(std::string_view name) const noexcept;
  [[nodiscard]] const SupplySet* FindSupplySet(std::string_view name) const noexcept;
  [[nodiscard]] bool HasSwitchableDomain(std::string_view domain_name) const noexcept;
};

enum class LpViolationSeverity : uint8_t {
  kWarning = 0,
  kError = 1,
};

struct LpViolation {
  std::string rule_id;  ///< e.g. "LP-ISO-001", "LP-ISO-002", "LP-RET-001", "LP-DOM-001"
  LpViolationSeverity severity = LpViolationSeverity::kError;
  std::string domain;
  std::string target;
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
