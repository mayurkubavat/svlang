/// @file
/// @brief Format-Neutral, Word-Level RTL Netlist IR
///
///
/// Core architectural invariants (mirroring Rust `sv-netlist`):
///   1. `Netlist::values` is topologically ordered: every operand `ValueId` in
///      `ValueNode::args` has a strictly smaller index than the consuming node.
///   2. 4-state `Logic4` constants and `four_state` metadata are preserved.
///   3. Asynchronous resets (`AsyncReset`) and constant initial values (`init`)
///      remain structural metadata separate from synchronous `State::next`.
///   4. Dense 32-bit `StrongId` handles (`ValueId`, `StateId`, `MemId`, `CheckId`)
///      work natively with O(1) `sv::SideTable<Id, V>` for external pass metadata.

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

/// Type alias `ValueId`.
using ValueId = StrongId<ValueIdTag>;
/// Type alias `StateId`.
using StateId = StrongId<StateIdTag>;
/// Type alias `MemId`.
using MemId = StrongId<MemIdTag>;
/// Type alias `CheckId`.
using CheckId = StrongId<CheckIdTag>;

/// Active clock edge polarity on flip-flops, memory writes, and clocked checks.
enum class Edge : uint8_t {
  kPosedge = 0,
  kNegedge = 1,
};

/// Edge name.
[[nodiscard]] constexpr std::string_view EdgeName(Edge e) noexcept {
  return e == Edge::kPosedge ? "posedge" : "negedge";
}

/// Clock signal and active edge governing sequential elements or checks.
struct ClockSpec {
  /// Signal.
  ValueId signal = ValueId::Invalid();
  /// Edge.
  Edge edge = Edge::kPosedge;

  /// Equality comparison operator.
  constexpr bool operator==(const ClockSpec&) const noexcept = default;
};

/// Asynchronous reset specification on a flip-flop `State`.
struct AsyncReset {
  /// Signal.
  ValueId signal = ValueId::Invalid();
  /// Active high.
  bool active_high = true;
  /// Associated value payload.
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

/// Net op name.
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
  /// Discriminator kind tag.
  ValueKind kind = ValueKind::kConst;
  /// Operator kind tag.
  NetOp op = NetOp::kAdd;
  /// Bit width.
  uint32_t width = 1;
  /// True when interpreted as signed.
  bool is_signed = false;
  /// True for 4-state (`0`/`1`/`x`/`z`) semantics; false for 2-state.
  bool four_state = true;
  /// Const val.
  Logic4 const_val = Logic4::Zero(1);
  std::vector<ValueId> args;  ///< Operands (or `[addr]` for `kMemRead`).
  uint32_t slice_lo = 0;      ///< Inclusive LSB for `NetOp::kSlice`.
  uint32_t slice_hi = 0;      ///< Inclusive MSB for `NetOp::kSlice`.
  /// State id.
  StateId state_id = StateId::Invalid();
  /// Mem id.
  MemId mem_id = MemId::Invalid();
  /// Identifier name.
  std::string name;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Flip-flop or transparent latch state element.
struct State {
  /// Identifier name.
  std::string name;
  /// Bit width.
  uint32_t width = 1;
  /// True when interpreted as signed.
  bool is_signed = false;
  /// True for 4-state (`0`/`1`/`x`/`z`) semantics; false for 2-state.
  bool four_state = true;
  /// True when inferred or declared as a level-sensitive latch.
  bool is_latch = false;
  /// Clock specification or signal reference.
  std::optional<ClockSpec> clock;
  /// Async reset.
  std::optional<AsyncReset> async_reset;
  /// Init.
  std::optional<Logic4> init;
  /// Value id.
  ValueId value_id = ValueId::Invalid();
  /// Next.
  ValueId next = ValueId::Invalid();
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Synchronous or combinational write port on a `Memory`.
struct MemWritePort {
  /// Clock specification or signal reference.
  std::optional<ClockSpec> clock;
  /// Enable predicate or control signal.
  ValueId enable = ValueId::Invalid();
  /// Addr.
  ValueId addr = ValueId::Invalid();
  /// Data.
  ValueId data = ValueId::Invalid();
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Word-level memory array (`logic [data_width-1:0] mem [0:depth-1]`).
struct Memory {
  /// Identifier name.
  std::string name;
  /// Address bus width in bits.
  uint32_t addr_width = 1;
  /// Data bus width in bits.
  uint32_t data_width = 1;
  /// Depth or capacity bound.
  uint32_t depth = 1;
  /// Writes.
  std::vector<MemWritePort> writes;
  /// Init.
  std::vector<std::optional<Logic4>> init;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Top-level module port in the lowered `Netlist`.
struct TopPort {
  /// Identifier name.
  std::string name;
  /// Port direction (`input`, `output`, `inout`, `ref`).
  syntax::PortDir dir = syntax::PortDir::kInput;
  /// Bit width.
  uint32_t width = 1;
  /// True when interpreted as signed.
  bool is_signed = false;
  /// True for 4-state (`0`/`1`/`x`/`z`) semantics; false for 2-state.
  bool four_state = true;
  /// Associated value payload.
  ValueId value = ValueId::Invalid();
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Verification property / assertion / assumption / cover obligation.
enum class CheckKind : uint8_t {
  kAssert = 0,
  kAssume = 1,
  kCover = 2,
};

/// Check kind name.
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

/// Represents `Check` (check).
struct Check {
  /// Discriminator kind tag.
  CheckKind kind = CheckKind::kAssert;
  /// Identifier name.
  std::string name;
  /// Clock specification or signal reference.
  std::optional<ClockSpec> clock;
  /// Enable predicate or control signal.
  ValueId enable = ValueId::Invalid();
  /// Condition expression.
  ValueId cond = ValueId::Invalid();
  /// Flag indicating whether is concurrent.
  bool is_concurrent = false;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Named internal wire/net for traceability and Yosys/BTOR2 symbol export.
struct NamedWire {
  /// Identifier name.
  std::string name;
  /// Associated value payload.
  ValueId value = ValueId::Invalid();
  /// Bit width.
  uint32_t width = 1;
  /// True when interpreted as signed.
  bool is_signed = false;
};

/// Format-neutral, word-level RTL netlist IR.
class Netlist {
 public:
  /// Top name.
  std::string top_name;
  /// Values.
  std::vector<ValueNode> values;
  /// States.
  std::vector<State> states;
  /// Memories.
  std::vector<Memory> memories;
  /// Port declarations.
  std::vector<TopPort> ports;
  /// Checks.
  std::vector<Check> checks;
  /// Wires.
  std::vector<NamedWire> wires;

  /// Add const.
  [[nodiscard]] ValueId AddConst(Logic4 val, SourceLoc loc = SourceLoc::Unknown());
  /// Add const u64.
  [[nodiscard]] ValueId AddConstU64(uint32_t width, uint64_t val, bool is_signed = false,
                                    SourceLoc loc = SourceLoc::Unknown());
  /// Add input.
  [[nodiscard]] ValueId AddInput(std::string name, uint32_t width, bool is_signed = false,
                                 bool four_state = true, SourceLoc loc = SourceLoc::Unknown());
  /// Add any.
  [[nodiscard]] ValueId AddAny(ValueKind kind, std::string name, uint32_t width,
                               bool is_signed = false, SourceLoc loc = SourceLoc::Unknown());
  /// Add state.
  [[nodiscard]] StateId AddState(std::string name, uint32_t width, bool is_signed = false,
                                 bool four_state = true, SourceLoc loc = SourceLoc::Unknown());
  /// Add memory.
  [[nodiscard]] MemId AddMemory(std::string name, uint32_t addr_width, uint32_t data_width,
                                uint32_t depth, SourceLoc loc = SourceLoc::Unknown());
  /// Add mem read.
  [[nodiscard]] ValueId AddMemRead(MemId mem, ValueId addr, SourceLoc loc = SourceLoc::Unknown());
  /// Add op.
  [[nodiscard]] ValueId AddOp(NetOp op, uint32_t width, bool is_signed, std::vector<ValueId> args,
                              SourceLoc loc = SourceLoc::Unknown());
  /// Add slice.
  [[nodiscard]] ValueId AddSlice(ValueId src, uint32_t hi, uint32_t lo,
                                 SourceLoc loc = SourceLoc::Unknown());
  /// Add concat.
  [[nodiscard]] ValueId AddConcat(std::vector<ValueId> parts_msb_first,
                                  SourceLoc loc = SourceLoc::Unknown());
  /// Add mux.
  [[nodiscard]] ValueId AddMux(ValueId sel, ValueId when_true, ValueId when_false,
                               SourceLoc loc = SourceLoc::Unknown());
  /// Resize.
  [[nodiscard]] ValueId Resize(ValueId src, uint32_t target_width, bool sign_extend = false,
                               SourceLoc loc = SourceLoc::Unknown());
  /// To bool.
  [[nodiscard]] ValueId ToBool(ValueId src, SourceLoc loc = SourceLoc::Unknown());

  /// Verifies topological ordering and ID/width invariants across all nodes.
  [[nodiscard]] Status VerifyTopology() const;
};

}  // namespace sv::ir_rtl
