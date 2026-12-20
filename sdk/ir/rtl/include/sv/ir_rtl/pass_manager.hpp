/// @file
/// @brief Concept-Based Transform Pass Pipeline for `Netlist`
///
///
/// Implements a zero-virtual-overhead C++23 concept-based `PassManager` with
/// `PreservedAnalyses` tracking (matching LLVM's new pass manager model),
/// alongside built-in RTL optimization and lowering passes:
///   - `ConstantFoldPass`
///   - `BlastMemoriesPass`
///   - `DeadCodeElimPass`
///   - `VerifyTopologyPass`

#pragma once

#include <concepts>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/error.hpp"
#include "sv/ir_rtl/netlist.hpp"

namespace sv::ir_rtl {

/// Bitmask of structural analyses preserved by an `IRPass`.
struct PreservedAnalyses {
  /// Topology.
  bool topology = true;
  /// Value ids.
  bool value_ids = true;
  /// Memories.
  bool memories = true;

  /// All.
  [[nodiscard]] static constexpr PreservedAnalyses All() noexcept { return {}; }
  /// None.
  [[nodiscard]] static constexpr PreservedAnalyses None() noexcept {
    return {.topology = false, .value_ids = false, .memories = false};
  }
  /// Intersect.
  constexpr void Intersect(const PreservedAnalyses& other) noexcept {
    topology = topology && other.topology;
    value_ids = value_ids && other.value_ids;
    memories = memories && other.memories;
  }
};

/// C++23 concept satisfied by value-struct RTL netlist passes.
template <typename Pass>
concept IRPass = requires(Pass& p, Netlist& nl) {
  { p.Name() } -> std::convertible_to<std::string_view>;
  { p.Run(nl) } -> std::same_as<Result<PreservedAnalyses>>;
};

/// Folds constant operands and trivial algebraic/mux identities in place.
struct ConstantFoldPass {
  /// Name.
  [[nodiscard]] constexpr std::string_view Name() const noexcept { return "constant-fold"; }
  /// Run.
  [[nodiscard]] Result<PreservedAnalyses> Run(Netlist& nl) const;
};

/// Expands word-level memories with `depth <= max_words` into per-word flip-flops.
struct BlastMemoriesPass {
  /// Max words.
  uint32_t max_words = 64;

  /// Name.
  [[nodiscard]] constexpr std::string_view Name() const noexcept { return "blast-memories"; }
  /// Run.
  [[nodiscard]] Result<PreservedAnalyses> Run(Netlist& nl) const;
};

/// Prunes unreachable combinational `ValueNode`s while keeping topological order.
struct DeadCodeElimPass {
  /// Name.
  [[nodiscard]] constexpr std::string_view Name() const noexcept { return "dce"; }
  /// Run.
  [[nodiscard]] Result<PreservedAnalyses> Run(Netlist& nl) const;
};

/// Verifies all topological ordering and width invariants on `Netlist`.
struct VerifyTopologyPass {
  /// Name.
  [[nodiscard]] constexpr std::string_view Name() const noexcept { return "verify-topology"; }
  /// Run.
  [[nodiscard]] Result<PreservedAnalyses> Run(Netlist& nl) const;
};

/// Executes a sequence of `IRPass` transforms, optionally verifying topology after each pass.
class PassManager {
 public:
  /// Constructs a `PassManager` instance.
  explicit PassManager(bool verify_each = false) noexcept : verify_each_(verify_each) {}

  /// Run pass.
  template <IRPass Pass>
  [[nodiscard]] Result<PreservedAnalyses> RunPass(Pass&& pass, Netlist& nl) {
    SV_ASSIGN_OR_RETURN(PreservedAnalyses preserved, pass.Run(nl));
    executed_passes_.emplace_back(pass.Name());
    if (verify_each_) {
      SV_RETURN_IF_ERROR(nl.VerifyTopology());
    }
    return preserved;
  }

  /// Run pipeline.
  template <IRPass... Passes>
  [[nodiscard]] Result<PreservedAnalyses> RunPipeline(Netlist& nl, Passes&&... passes) {
    PreservedAnalyses total = PreservedAnalyses::All();
    Status err = OkStatus();
    auto run_one = [&](auto&& pass) {
      if (!err.has_value()) {
        return;
      }
      auto res = RunPass(pass, nl);
      if (!res.has_value()) {
        err = std::unexpected(std::move(res).error());
      } else {
        total.Intersect(*res);
      }
    };
    (run_one(passes), ...);
    if (!err.has_value()) {
      return std::unexpected(std::move(err).error());
    }
    return total;
  }

  /// Executed passes.
  [[nodiscard]] const std::vector<std::string>& ExecutedPasses() const noexcept {
    return executed_passes_;
  }

 private:
  bool verify_each_ = false;
  std::vector<std::string> executed_passes_;
};

}  // namespace sv::ir_rtl
