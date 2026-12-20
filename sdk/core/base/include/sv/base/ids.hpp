/// @file
/// @brief Strong Dense 32-Bit Index Types for Zero-Pointer-Chasing IR
///
///
/// Every dense table index across `svlang/c++` and downstream EDA consumers
/// (`sv++`, `svcc`, `systemc-lp`) is wrapped in a distinct, zero-overhead
/// `StrongId<Tag>`. Benefits:
///   1. Type safety: `SignalId` and `ProcessId` cannot be swapped accidentally.
///   2. Cache-friendly SoA & `SideTable<Id, V>` storage (compact 4-byte index).
///   3. Zero runtime overhead: trivially copyable, standard layout, `constexpr`.

#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>

namespace sv {

/// CRTP-free strong 32-bit dense index wrapper parameterized by a phantom tag.
template <typename Tag>
struct StrongId {
  /// Constant `kInvalid` (invalid).
  static constexpr uint32_t kInvalid = std::numeric_limits<uint32_t>::max();

  /// Underlying raw numeric value.
  uint32_t raw = kInvalid;

  constexpr StrongId() noexcept = default;
  /// Constructs a `StrongId` instance.
  constexpr explicit StrongId(uint32_t index) noexcept : raw(index) {}

  /// Invalid.
  [[nodiscard]] static constexpr StrongId Invalid() noexcept { return StrongId{}; }
  /// Returns `true` when is valid.
  [[nodiscard]] constexpr bool IsValid() const noexcept { return raw != kInvalid; }
  /// Index.
  [[nodiscard]] constexpr size_t Index() const noexcept { return static_cast<size_t>(raw); }

  /// Equality comparison operator.
  constexpr bool operator==(const StrongId&) const noexcept = default;
  /// Less-than ordering operator.
  constexpr auto operator<=>(const StrongId&) const noexcept = default;
};

struct FileIdTag {};
struct ScopeIdTag {};
struct SymbolIdTag {};
struct SignalIdTag {};
struct ArrayIdTag {};
struct ProcessIdTag {};
struct StmtIdTag {};
struct PartitionIdTag {};
struct ClassIdTag {};
struct ObjectIdTag {};
struct NetIdTag {};
struct DriverIdTag {};
struct NodeIdTag {};
struct ExprIdTag {};
struct TypeIdTag {};
struct EntityIdTag {};
struct LayerIdTag {};

/// 1-based source file identifier (`0` is reserved for `SourceLoc::Unknown()`).
using FileId = StrongId<FileIdTag>;
/// Dense 0-based hierarchical scope identifier (module, interface, generate block).
using ScopeId = StrongId<ScopeIdTag>;
/// Dense 0-based elaborated symbol identifier.
using SymbolId = StrongId<SymbolIdTag>;
/// Dense 0-based packed signal/net/variable identifier.
using SignalId = StrongId<SignalIdTag>;
/// Dense 0-based unpacked array identifier.
using ArrayId = StrongId<ArrayIdTag>;
/// Dense 0-based behavioral or continuous-assignment process identifier.
using ProcessId = StrongId<ProcessIdTag>;
/// Dense 0-based IR statement identifier for `file:line` write attribution.
using StmtId = StrongId<StmtIdTag>;
/// Dense 0-based write-disjoint partition identifier.
using PartitionId = StrongId<PartitionIdTag>;
/// Dense 0-based elaborated SystemVerilog `class` type identifier.
using ClassId = StrongId<ClassIdTag>;
/// Dense 0-based heap-allocated SystemVerilog class instance handle (`0` == `null`).
using ObjectId = StrongId<ObjectIdTag>;
/// Dense 0-based multi-driver resolved net (`wire`/`tri`/`tri0`/`tri1`) identifier.
using NetId = StrongId<NetIdTag>;
/// Dense 0-based driver slot index within a multi-driver resolved net.
using DriverId = StrongId<DriverIdTag>;
/// Dense 0-based syntax/IR node identifier.
using NodeId = StrongId<NodeIdTag>;
/// Dense 0-based bound expression identifier.
using ExprId = StrongId<ExprIdTag>;
/// Dense 0-based canonical type identifier.
using TypeId = StrongId<TypeIdTag>;
/// Dense 0-based universal cross-domain entity identifier (SV, UPF, SystemC, SDC, RDL).
using EntityId = StrongId<EntityIdTag>;
/// Dense 0-based overlay layer identifier within a snapshot composition stack.
using LayerId = StrongId<LayerIdTag>;
/// Monotonic incremental workspace revision counter (`0` = empty initial state).
using Revision = uint64_t;

}  // namespace sv

/// `std::hash` specialization for `std::hash< sv::StrongId< Tag > >`.
template <typename Tag>
struct std::hash<sv::StrongId<Tag>> {
  /// Overloaded `` operator.
  size_t operator()(sv::StrongId<Tag> id) const noexcept { return std::hash<uint32_t>{}(id.raw); }
};
