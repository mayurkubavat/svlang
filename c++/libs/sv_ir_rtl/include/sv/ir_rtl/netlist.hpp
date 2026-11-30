// =============================================================================
// sv/ir_rtl/netlist.hpp — Format-Neutral, Word-Level RTL Netlist IR
// =============================================================================
//
// Core architectural invariants (mirroring Rust `sv-netlist`):
//   1. `Netlist::values` is topologically ordered: every operand `ValueId` in
//      `ValueNode::args` has a strictly smaller index than the consuming node.
//   2. 4-state `Logic4` constants and `four_state` metadata are preserved.
//   3. Asynchronous resets (`AsyncReset`) and constant initial values (`init`)
//      remain structural metadata separate from synchronous `State::next`.
//   4. Dense 32-bit `StrongId` handles (`ValueId`, `StateId`, `MemId`, `CheckId`)
//      work natively with O(1) `sv::SideTable<Id, V>` for external pass metadata.
// =============================================================================

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/error.hpp"
#include "sv/base/ids.hpp"
#include "sv/base/logic4.hpp"
#include "sv/syntax/ast.hpp"

namespace sv::ir_rtl {

struct ValueIdTag {};
struct StateIdTag {};
struct MemIdTag {};
struct CheckIdTag {};

using ValueId = StrongId<ValueIdTag>;
using StateId = StrongId<StateIdTag>;
using MemId = StrongId<MemIdTag>;
using CheckId = StrongId<CheckIdTag>;

/// Active clock edge polarity on flip-flops, memory writes, and clocked checks.
enum class Edge : uint8_t {
  kPosedge = 0,
  kNegedge = 1,
};

[[nodiscard]] constexpr std::string_view EdgeName(Edge e) noexcept {
  return e == Edge::kPosedge ? "posedge" : "negedge";
}

/// Clock signal and active edge governing sequential elements or checks.
struct ClockSpec {
  ValueId signal = ValueId::Invalid();
  Edge edge = Edge::kPosedge;

  constexpr bool operator==(const ClockSpec&) const noexcept = default;
};

/// Asynchronous reset specification on a flip-flop `State`.
struct AsyncReset {
  ValueId signal = ValueId::Invalid();
  bool active_high = true;
  ValueId value = ValueId::Invalid();
};

/// Word-level combinational operator tag.
enum class NetOp : uint8_t {
  kAdd = 0,
  kSub,
  kMul,
  kUDiv,
  kSDiv,
  kUMod,
  kSMod,
  kBitAnd,
  kBitOr,
  kBitXor,
  kBitNot,
  kShl,
  kLShr,
  kAShr,
  kEq,
  kNeq,
  kCaseEq,
  kCaseNeq,
  kULt,
  kULe,
  kUGt,
  kUGe,
  kSLt,
  kSLe,
  kSGt,
  kSGe,
  kMux,
  kConcat,
  kSlice,
  kZeroExt,
  kSignExt,
  kRedOr,
  kRedAnd,
  kRedXor,
  kLogNot,
  kLogAnd,
  kLogOr,
  kIsUnknown,
};

[[nodiscard]] std::string_view NetOpName(NetOp op) noexcept;

/// Discriminator for a node in `Netlist::values`.
enum class ValueKind : uint8_t {
  kConst = 0,
  kInput,
  kState,
  kOp,
  kMemRead,
  kAnySeq,
  kAnyConst,
};

/// Single SSA value node in the topologically ordered `Netlist::values` arena.
struct ValueNode {
  ValueKind kind = ValueKind::kConst;
  NetOp op = NetOp::kAdd;
  uint32_t width = 1;
  bool is_signed = false;
  bool four_state = true;
  Logic4 const_val = Logic4::Zero(1);
  std::vector<ValueId> args;  ///< Operands (or `[addr]` for `kMemRead`).
  uint32_t slice_lo = 0;      ///< Inclusive LSB for `NetOp::kSlice`.
  uint32_t slice_hi = 0;      ///< Inclusive MSB for `NetOp::kSlice`.
  StateId state_id = StateId::Invalid();
  MemId mem_id = MemId::Invalid();
  std::string name;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Flip-flop or transparent latch state element.
struct State {
  std::string name;
  uint32_t width = 1;
  bool is_signed = false;
  bool four_state = true;
  bool is_latch = false;
  std::optional<ClockSpec> clock;
  std::optional<AsyncReset> async_reset;
  std::optional<Logic4> init;
  ValueId value_id = ValueId::Invalid();
  ValueId next = ValueId::Invalid();
  SourceLoc loc = SourceLoc::Unknown();
};

/// Synchronous or combinational write port on a `Memory`.
struct MemWritePort {
  std::optional<ClockSpec> clock;
  ValueId enable = ValueId::Invalid();
  ValueId addr = ValueId::Invalid();
  ValueId data = ValueId::Invalid();
  SourceLoc loc = SourceLoc::Unknown();
};

/// Word-level memory array (`logic [data_width-1:0] mem [0:depth-1]`).
struct Memory {
  std::string name;
  uint32_t addr_width = 1;
  uint32_t data_width = 1;
  uint32_t depth = 1;
  std::vector<MemWritePort> writes;
  std::vector<std::optional<Logic4>> init;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Top-level module port in the lowered `Netlist`.
struct TopPort {
  std::string name;
  syntax::PortDir dir = syntax::PortDir::kInput;
  uint32_t width = 1;
  bool is_signed = false;
  bool four_state = true;
  ValueId value = ValueId::Invalid();
  SourceLoc loc = SourceLoc::Unknown();
};

/// Verification property / assertion / assumption / cover obligation.
enum class CheckKind : uint8_t {
  kAssert = 0,
  kAssume = 1,
  kCover = 2,
};

[[nodiscard]] constexpr std::string_view CheckKindName(CheckKind k) noexcept {
  switch (k) {
    case CheckKind::kAssert:
      return "assert";
    case CheckKind::kAssume:
      return "assume";
    case CheckKind::kCover:
      return "cover";
  }
  return "assert";
}

struct Check {
  CheckKind kind = CheckKind::kAssert;
  std::string name;
  std::optional<ClockSpec> clock;
  ValueId enable = ValueId::Invalid();
  ValueId cond = ValueId::Invalid();
  bool is_concurrent = false;
  SourceLoc loc = SourceLoc::Unknown();
};

/// Named internal wire/net for traceability and Yosys/BTOR2 symbol export.
struct NamedWire {
  std::string name;
  ValueId value = ValueId::Invalid();
  uint32_t width = 1;
  bool is_signed = false;
};

/// Format-neutral, word-level RTL netlist IR.
class Netlist {
 public:
  std::string top_name;
  std::vector<ValueNode> values;
  std::vector<State> states;
  std::vector<Memory> memories;
  std::vector<TopPort> ports;
  std::vector<Check> checks;
  std::vector<NamedWire> wires;

  [[nodiscard]] ValueId AddConst(Logic4 val, SourceLoc loc = SourceLoc::Unknown());
  [[nodiscard]] ValueId AddConstU64(uint32_t width, uint64_t val, bool is_signed = false,
                                    SourceLoc loc = SourceLoc::Unknown());
  [[nodiscard]] ValueId AddInput(std::string name, uint32_t width, bool is_signed = false,
                                 bool four_state = true, SourceLoc loc = SourceLoc::Unknown());
  [[nodiscard]] ValueId AddAny(ValueKind kind, std::string name, uint32_t width,
                               bool is_signed = false, SourceLoc loc = SourceLoc::Unknown());
  [[nodiscard]] StateId AddState(std::string name, uint32_t width, bool is_signed = false,
                                 bool four_state = true, SourceLoc loc = SourceLoc::Unknown());
  [[nodiscard]] MemId AddMemory(std::string name, uint32_t addr_width, uint32_t data_width,
                                uint32_t depth, SourceLoc loc = SourceLoc::Unknown());
  [[nodiscard]] ValueId AddMemRead(MemId mem, ValueId addr, SourceLoc loc = SourceLoc::Unknown());
  [[nodiscard]] ValueId AddOp(NetOp op, uint32_t width, bool is_signed, std::vector<ValueId> args,
                              SourceLoc loc = SourceLoc::Unknown());
  [[nodiscard]] ValueId AddSlice(ValueId src, uint32_t hi, uint32_t lo,
                                 SourceLoc loc = SourceLoc::Unknown());
  [[nodiscard]] ValueId AddConcat(std::vector<ValueId> parts_msb_first,
                                  SourceLoc loc = SourceLoc::Unknown());
  [[nodiscard]] ValueId AddMux(ValueId sel, ValueId when_true, ValueId when_false,
                               SourceLoc loc = SourceLoc::Unknown());
  [[nodiscard]] ValueId Resize(ValueId src, uint32_t target_width, bool sign_extend = false,
                               SourceLoc loc = SourceLoc::Unknown());
  [[nodiscard]] ValueId ToBool(ValueId src, SourceLoc loc = SourceLoc::Unknown());

  /// Verifies topological ordering and ID/width invariants across all nodes.
  [[nodiscard]] Status VerifyTopology() const;
};

}  // namespace sv::ir_rtl
