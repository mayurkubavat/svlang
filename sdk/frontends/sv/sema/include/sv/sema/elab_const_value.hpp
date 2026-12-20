/// @file
/// @brief Aggregate Compile-Time Constant Values
///
///
/// Recursive Tagged Algebraic Value Hierarchy for IEEE 1800-2023 compile-time
/// constant evaluation (§6.20, §7.2–§7.10, §11.2.1):
///
///   - Scalar leaves: `Logic4`, `std::string`, IEEE-754 `double`, `UnboundedConst` (`$`)
///   - `StructValue`: ordered named fields for unpacked structs (and nested structs)
///   - `UnionValue`: active field name + value for unpacked unions
///   - `ArrayValue`: multidimensional unpacked arrays, dynamic arrays, and queues
///   - `AssocValue`: associative arrays keyed by canonical stringified key
///
/// `AggregateConstValue` provides strict value semantics (deep copy on copy,
/// O(1) move, structural equality, deterministic hashing) while maintaining full
/// source compatibility with scalar `ConstValue` via `FromConstValue` / `ToConstValue`.

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "sv/base/error.hpp"
#include "sv/base/logic4.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/source.hpp"

namespace sv::sema {

/// Sentinel compile-time constant representing unbounded `$` (`parameter int P = $;`, §6.20.2.1).
struct UnboundedConst {
  /// Equality comparison operator.
  constexpr bool operator==(const UnboundedConst&) const noexcept = default;
};

/// Scalar compile-time parameter value (`Logic4`, `std::string`, IEEE-754 `double`, or `$`).
using ConstValue = std::variant<Logic4, std::string, double, UnboundedConst>;

struct StructValue;
struct UnionValue;
struct ArrayValue;
struct AssocValue;

/// Recursive tagged algebraic compile-time constant value supporting scalars,
/// unpacked structs/unions, multidimensional unpacked arrays/queues, and associative arrays.
struct AggregateConstValue {
  /// Enumeration `Kind`.
  enum class Kind : uint8_t {
    kLogic,
    kString,
    kDouble,
    kUnbounded,
    kStruct,
    kUnion,
    kArray,
    kAssoc,
  };

  /// Type alias `Storage`.
  using Storage = std::variant<Logic4, std::string, double, UnboundedConst,
                               std::unique_ptr<StructValue>, std::unique_ptr<UnionValue>,
                               std::unique_ptr<ArrayValue>, std::unique_ptr<AssocValue>>;

  /// Storage.
  Storage storage;

  AggregateConstValue();
  ~AggregateConstValue();
  /// Constructs a `AggregateConstValue` instance.
  AggregateConstValue(const AggregateConstValue& other);
  /// Overloaded `=` operator.
  AggregateConstValue& operator=(const AggregateConstValue& other);
  /// Constructs a `AggregateConstValue` instance.
  AggregateConstValue(AggregateConstValue&& other) noexcept;
  /// Overloaded `=` operator.
  AggregateConstValue& operator=(AggregateConstValue&& other) noexcept;

  /// Constructs a `AggregateConstValue` instance.
  explicit AggregateConstValue(Logic4 v);
  /// Constructs a `AggregateConstValue` instance.
  explicit AggregateConstValue(std::string v);
  /// Constructs a `AggregateConstValue` instance.
  explicit AggregateConstValue(double v);
  /// Constructs a `AggregateConstValue` instance.
  explicit AggregateConstValue(UnboundedConst v);
  /// Constructs a `AggregateConstValue` instance.
  explicit AggregateConstValue(StructValue v);
  /// Constructs a `AggregateConstValue` instance.
  explicit AggregateConstValue(UnionValue v);
  /// Constructs a `AggregateConstValue` instance.
  explicit AggregateConstValue(ArrayValue v);
  /// Constructs a `AggregateConstValue` instance.
  explicit AggregateConstValue(AssocValue v);

  /// Make logic.
  [[nodiscard]] static AggregateConstValue MakeLogic(Logic4 v);
  /// Make string.
  [[nodiscard]] static AggregateConstValue MakeString(std::string v);
  /// Make double.
  [[nodiscard]] static AggregateConstValue MakeDouble(double v);
  /// Make unbounded.
  [[nodiscard]] static AggregateConstValue MakeUnbounded();
  /// Make struct.
  [[nodiscard]] static AggregateConstValue MakeStruct(StructValue v);
  /// Make union.
  [[nodiscard]] static AggregateConstValue MakeUnion(UnionValue v);
  /// Make array.
  [[nodiscard]] static AggregateConstValue MakeArray(ArrayValue v);
  /// Make assoc.
  [[nodiscard]] static AggregateConstValue MakeAssoc(AssocValue v);

  /// Get kind.
  [[nodiscard]] Kind GetKind() const noexcept;
  /// Returns `true` when is scalar.
  [[nodiscard]] bool IsScalar() const noexcept;
  /// Returns `true` when is logic.
  [[nodiscard]] bool IsLogic() const noexcept;
  /// Returns `true` when is string.
  [[nodiscard]] bool IsString() const noexcept;
  /// Returns `true` when is double.
  [[nodiscard]] bool IsDouble() const noexcept;
  /// Returns `true` when is unbounded.
  [[nodiscard]] bool IsUnbounded() const noexcept;
  /// Returns `true` when is struct.
  [[nodiscard]] bool IsStruct() const noexcept;
  /// Returns `true` when is union.
  [[nodiscard]] bool IsUnion() const noexcept;
  /// Returns `true` when is array.
  [[nodiscard]] bool IsArray() const noexcept;
  /// Returns `true` when is assoc.
  [[nodiscard]] bool IsAssoc() const noexcept;

  /// As logic.
  [[nodiscard]] const Logic4* AsLogic() const noexcept;
  /// As logic.
  [[nodiscard]] Logic4* AsLogic() noexcept;
  /// As string.
  [[nodiscard]] const std::string* AsString() const noexcept;
  /// As string.
  [[nodiscard]] std::string* AsString() noexcept;
  /// As double.
  [[nodiscard]] const double* AsDouble() const noexcept;
  /// As double.
  [[nodiscard]] double* AsDouble() noexcept;
  /// As struct.
  [[nodiscard]] const StructValue* AsStruct() const noexcept;
  /// As struct.
  [[nodiscard]] StructValue* AsStruct() noexcept;
  /// As union.
  [[nodiscard]] const UnionValue* AsUnion() const noexcept;
  /// As union.
  [[nodiscard]] UnionValue* AsUnion() noexcept;
  /// As array.
  [[nodiscard]] const ArrayValue* AsArray() const noexcept;
  /// As array.
  [[nodiscard]] ArrayValue* AsArray() noexcept;
  /// As assoc.
  [[nodiscard]] const AssocValue* AsAssoc() const noexcept;
  /// As assoc.
  [[nodiscard]] AssocValue* AsAssoc() noexcept;

  /// Equality comparison operator.
  [[nodiscard]] bool operator==(const AggregateConstValue& rhs) const noexcept;
  /// Returns `true` when hash.
  [[nodiscard]] uint64_t Hash() const noexcept;
};

/// Unpacked struct compile-time value with ordered named fields (IEEE 1800-2023 §7.2).
struct StructValue {
  /// Named typedef, enum, class, or interface identifier.
  std::string type_name;
  /// Fields.
  std::vector<std::pair<std::string, AggregateConstValue>> fields;

  /// Equality comparison operator.
  [[nodiscard]] bool operator==(const StructValue& rhs) const noexcept;
};

/// Unpacked union compile-time value tracking the active member (IEEE 1800-2023 §7.3).
struct UnionValue {
  /// Named typedef, enum, class, or interface identifier.
  std::string type_name;
  /// Active field.
  std::string active_field;
  /// Associated value payload.
  AggregateConstValue value;

  /// Equality comparison operator.
  [[nodiscard]] bool operator==(const UnionValue& rhs) const noexcept;
};

/// Unpacked fixed-size array, dynamic array, or queue compile-time value (IEEE 1800-2023
/// §7.4–§7.10).
struct ArrayValue {
  int32_t left_bound = 0;  ///< Declared left index bound (0 for `[N]`, dynamic, or queue).
  int32_t right_bound =
      -1;  ///< Declared right index bound (`left_bound + size - 1` when ascending).
  /// Flag indicating whether is queue.
  bool is_queue = false;
  /// Flag indicating whether is dynamic.
  bool is_dynamic = false;
  /// Contained element expressions or entries.
  std::vector<AggregateConstValue> elements;

  /// Maps a SystemVerilog index into a 0-based `elements` slot using declared bounds.
  [[nodiscard]] std::optional<size_t> ResolveIndex(int64_t sv_index) const noexcept;
  /// Returns the effective right bound (`elements.size() - 1` for dynamic/queue or uninitialized).
  [[nodiscard]] int64_t EffectiveRightBound() const noexcept;

  /// Equality comparison operator.
  [[nodiscard]] bool operator==(const ArrayValue& rhs) const noexcept;
};

/// Associative array compile-time value with canonical stringified keys (IEEE 1800-2023 §7.8).
struct AssocValue {
  /// Key type.
  std::string key_type;
  /// Table or map entries.
  std::map<std::string, AggregateConstValue> entries;

  /// Equality comparison operator.
  [[nodiscard]] bool operator==(const AssocValue& rhs) const noexcept;
};

// =============================================================================
// Conversion & Aggregate Manipulation Helpers
// =============================================================================

/// Lifts a scalar `ConstValue` into an `AggregateConstValue`.
[[nodiscard]] AggregateConstValue FromConstValue(const ConstValue& cv);
/// From const value.
[[nodiscard]] AggregateConstValue FromConstValue(ConstValue&& cv);

/// Extracts a scalar `ConstValue` if `val` holds a scalar leaf; returns `std::nullopt` otherwise.
[[nodiscard]] std::optional<ConstValue> ToConstValue(const AggregateConstValue& val);

/// Formats a scalar compile-time constant as a canonical associative-array key string.
[[nodiscard]] std::string CanonicalAssocKey(const AggregateConstValue& key);
/// Canonical assoc key.
[[nodiscard]] std::string CanonicalAssocKey(const ConstValue& key);

/// Looks up a named field inside a `StructValue` or active `UnionValue` (returns `nullptr` if
/// absent).
[[nodiscard]] const AggregateConstValue* LookupAggregateField(const AggregateConstValue& agg,
                                                              std::string_view field_name) noexcept;
/// Lookup aggregate field mut.
[[nodiscard]] AggregateConstValue* LookupAggregateFieldMut(AggregateConstValue& agg,
                                                           std::string_view field_name) noexcept;

/// Sets or updates a named field inside a `StructValue` or switches the active member of a
/// `UnionValue`.
bool SetAggregateField(AggregateConstValue& agg, std::string_view field_name,
                       AggregateConstValue value);

/// Indexes an `ArrayValue` (respecting declared bounds) or integer-keyed `AssocValue`.
[[nodiscard]] const AggregateConstValue* IndexAggregate(const AggregateConstValue& agg,
                                                        int64_t index) noexcept;
/// Looks up a string/canonical key inside an `AssocValue`.
[[nodiscard]] const AggregateConstValue* IndexAggregate(const AggregateConstValue& agg,
                                                        std::string_view key) noexcept;

/// Mutable element lookup; auto-inserts a default slot when indexing an `AssocValue`.
[[nodiscard]] AggregateConstValue* IndexAggregateMut(AggregateConstValue& agg, int64_t index);
/// Index aggregate mut.
[[nodiscard]] AggregateConstValue* IndexAggregateMut(AggregateConstValue& agg,
                                                     std::string_view key);

/// Slices an `ArrayValue` over inclusive SystemVerilog indices `[left:right]`.
[[nodiscard]] Result<ArrayValue> SliceAggregateArray(const AggregateConstValue& agg, int64_t left,
                                                     int64_t right,
                                                     SourceLoc loc = SourceLoc::Unknown());

/// Returns element/entry/field/character count for `.size()` / `.num()`.
[[nodiscard]] size_t AggregateSize(const AggregateConstValue& agg) noexcept;

/// Returns true iff `canonical_key` exists in an `AssocValue`.
[[nodiscard]] bool AssocExists(const AggregateConstValue& agg,
                               std::string_view canonical_key) noexcept;

/// Deletes a single entry (or clears all entries if `canonical_key` is `std::nullopt`) from an
/// `AssocValue`.
bool AssocDelete(AggregateConstValue& agg,
                 std::optional<std::string_view> canonical_key = std::nullopt);

/// Queue mutators (`push_back`, `push_front`, `pop_front`, `pop_back`, IEEE 1800-2023 §7.10.2).
bool QueuePushBack(AggregateConstValue& agg, AggregateConstValue elem);
/// Queue push front.
bool QueuePushFront(AggregateConstValue& agg, AggregateConstValue elem);
/// Queue pop front.
[[nodiscard]] std::optional<AggregateConstValue> QueuePopFront(AggregateConstValue& agg);
/// Queue pop back.
[[nodiscard]] std::optional<AggregateConstValue> QueuePopBack(AggregateConstValue& agg);

/// Evaluates a constant expression directly against a standalone map of named aggregate/scalar
/// bindings.
[[nodiscard]] Result<AggregateConstValue> EvalAggregateConstExpr(
    const syntax::Expr& expr, const std::unordered_map<std::string, AggregateConstValue>& bindings);

}  // namespace sv::sema
