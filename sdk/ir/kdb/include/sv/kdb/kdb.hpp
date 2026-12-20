/// @file
/// @brief `.svkdb` v1 Compiled Knowledge DB & `informal` Artifact Bridge
///
/// Provides:
///   1. Versioned, FNV-1a checksummed `.svkdb` v1 binary persistence for
///      `sv::ir_rtl::Netlist` + optional `sv::ir_power::PowerIntent`.
///   2. Zero-FFI `informal` compiled formal artifact bundle emission
///      (`design.btor2`, `design.aag`, `design.svkdb`, `power_intent.json`,
///       `manifest.json`).
///   3. BTOR2 counterexample witness parser (`ParseBtor2Witness`) and
///      deterministic SystemVerilog/`sv++` replay testbench emitter
///      (`EmitReplayTestbench`) for closed-loop formal->simulation CEX debug.

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/error.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rtl/netlist.hpp"

namespace sv::kdb {

/// Constant `kSvkdbFormatVersion` (svkdb format version).
inline constexpr uint32_t kSvkdbFormatVersion = 1u;

/// Compiled design knowledge database snapshot (`.svkdb` v1).
struct KdbSnapshot {
  /// Binary container format version.
  uint32_t format_version = kSvkdbFormatVersion;
  /// Tool/version string that generated this artifact.
  std::string producer = "svlang/c++ 0.6.2";
  /// Netlist.
  ir_rtl::Netlist netlist;
  /// Power intent.
  std::optional<ir_power::PowerIntent> power_intent;
};

/// Serializes `snapshot` into deterministic `.svkdb` v1 binary bytes (with FNV-1a checksum).
[[nodiscard]] Result<std::vector<uint8_t>> SerializeKdb(const KdbSnapshot& snapshot);

/// Deserializes and checksum-verifies `.svkdb` v1 bytes back into a `KdbSnapshot`.
[[nodiscard]] Result<KdbSnapshot> DeserializeKdb(const std::vector<uint8_t>& bytes);

/// Convenience helpers for disk persistence.
[[nodiscard]] Status SaveKdbFile(const KdbSnapshot& snapshot, const std::filesystem::path& path);
/// Load kdb file.
[[nodiscard]] Result<KdbSnapshot> LoadKdbFile(const std::filesystem::path& path);

/// Summary of an emitted `informal` compiled formal artifact bundle directory.
struct InformalBundleResult {
  /// Btor2 path.
  std::filesystem::path btor2_path;
  /// Aiger path.
  std::filesystem::path aiger_path;
  /// Kdb path.
  std::filesystem::path kdb_path;
  /// Manifest path.
  std::filesystem::path manifest_path;
  /// Power json path.
  std::optional<std::filesystem::path> power_json_path;
};

/// Writes a self-contained formal artifact bundle (`design.btor2`, `design.aag`, `design.svkdb`,
/// optional `power_intent.json`, `manifest.json`) for zero-FFI consumption by `informal`.
[[nodiscard]] Result<InformalBundleResult> EmitInformalBundle(const KdbSnapshot& snapshot,
                                                              const std::filesystem::path& out_dir);

/// Single cycle frame parsed from a BTOR2 counterexample witness (`@k` / `#k`).
struct WitnessFrame {
  /// Cycle.
  uint32_t cycle = 0;
  std::vector<std::pair<std::string, std::string>> inputs;  ///< `(port_name, binary_bits)`
  std::vector<std::pair<std::string, std::string>> states;  ///< `(state_name, binary_bits)`
};

/// Parsed formal counterexample witness trace (BTOR2 `sat` format).
struct WitnessTrace {
  std::string property_tag;  ///< e.g. "b0"
  /// Frames.
  std::vector<WitnessFrame> frames;
};

/// Parses a standard BTOR2 witness (as emitted by `informal`, `btormc`, `pono`, `bitwuzla`)
/// and maps BTOR2 input/state indices back to signal names using `nl`.
[[nodiscard]] Result<WitnessTrace> ParseBtor2Witness(std::string_view witness_text,
                                                     const ir_rtl::Netlist& nl);

/// Emits a deterministic SystemVerilog replay testbench driving every input cycle in `trace`
/// against `nl.top_name` so an `informal` counterexample replays directly in `sv++`.
[[nodiscard]] Result<std::string> EmitReplayTestbench(const WitnessTrace& trace,
                                                      const ir_rtl::Netlist& nl);

}  // namespace sv::kdb
