/// @file
/// @brief Aggregate constant value (`AggregateConstValue`) packing, unpacking, and formatting
/// helpers.
///
/// Invariant: bit-exact IEEE 1800-2023 packed/unpacked layout conversions.

// =============================================================================
// elab_const_value.cpp — Aggregate Compile-Time Constant Value Implementation
// =============================================================================

#include "sv/sema/elab_const_value.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "elab_eval.hpp"
#include "sv/base/format.hpp"
#include "sv/sema/elab.hpp"

namespace sv::sema {

namespace {

constexpr uint64_t kHashBasis = 0xcbf29ce484222325ULL;

constexpr void HashMixU64(uint64_t& seed, uint64_t value) noexcept {
  value ^= value >> 30u;
  value *= 0xbf58476d1ce4e5b9ULL;
  value ^= value >> 27u;
  value *= 0x94d049bb133111ebULL;
  value ^= value >> 31u;
  seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6u) + (seed >> 2u);
}

void HashString(uint64_t& seed, std::string_view s) noexcept {
  HashMixU64(seed, static_cast<uint64_t>(s.size()));
  uint64_t h = kHashBasis;
  for (const char ch : s) {
    h ^= static_cast<uint64_t>(static_cast<unsigned char>(ch));
    h *= 0x100000001b3ULL;
  }
  HashMixU64(seed, h);
}

void HashLogic4(uint64_t& seed, const Logic4& val) noexcept {
  HashMixU64(seed, static_cast<uint64_t>(val.Width()));
  HashMixU64(seed, val.IsSigned() ? 1ULL : 0ULL);
  for (const uint32_t w : val.ValWords()) {
    HashMixU64(seed, static_cast<uint64_t>(w));
  }
  for (const uint32_t w : val.XzWords()) {
    HashMixU64(seed, static_cast<uint64_t>(w));
  }
}

void HashAggregateInto(uint64_t& seed, const AggregateConstValue& val) noexcept {
  HashMixU64(seed, static_cast<uint64_t>(val.GetKind()));
  std::visit(
      [&]<typename T>(const T& item) {
        if constexpr (std::is_same_v<T, Logic4>) {
          HashLogic4(seed, item);
        } else if constexpr (std::is_same_v<T, std::string>) {
          HashString(seed, item);
        } else if constexpr (std::is_same_v<T, double>) {
          HashMixU64(seed, std::bit_cast<uint64_t>(item));
        } else if constexpr (std::is_same_v<T, UnboundedConst>) {
          HashMixU64(seed, 0x554e4244ULL);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<StructValue>>) {
          if (item != nullptr) {
            HashString(seed, item->type_name);
            HashMixU64(seed, static_cast<uint64_t>(item->fields.size()));
            for (const auto& [fname, fval] : item->fields) {
              HashString(seed, fname);
              HashAggregateInto(seed, fval);
            }
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<UnionValue>>) {
          if (item != nullptr) {
            HashString(seed, item->type_name);
            HashString(seed, item->active_field);
            HashAggregateInto(seed, item->value);
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ArrayValue>>) {
          if (item != nullptr) {
            HashMixU64(seed, static_cast<uint64_t>(static_cast<uint32_t>(item->left_bound)));
            HashMixU64(seed, static_cast<uint64_t>(static_cast<uint32_t>(item->right_bound)));
            HashMixU64(seed, (item->is_queue ? 1ULL : 0ULL) | (item->is_dynamic ? 2ULL : 0ULL));
            HashMixU64(seed, static_cast<uint64_t>(item->elements.size()));
            for (const AggregateConstValue& elem : item->elements) {
              HashAggregateInto(seed, elem);
            }
          }
        } else if constexpr (std::is_same_v<T, std::unique_ptr<AssocValue>>) {
          if (item != nullptr) {
            HashString(seed, item->key_type);
            HashMixU64(seed, static_cast<uint64_t>(item->entries.size()));
            for (const auto& [k, v] : item->entries) {
              HashString(seed, k);
              HashAggregateInto(seed, v);
            }
          }
        }
      },
      val.storage);
}

[[nodiscard]] AggregateConstValue::Storage CloneStorage(const AggregateConstValue::Storage& src) {
  return std::visit(
      []<typename T>(const T& item) -> AggregateConstValue::Storage {
        if constexpr (std::is_same_v<T, std::unique_ptr<StructValue>>) {
          return item != nullptr ? std::make_unique<StructValue>(*item)
                                 : std::make_unique<StructValue>();
        } else if constexpr (std::is_same_v<T, std::unique_ptr<UnionValue>>) {
          return item != nullptr ? std::make_unique<UnionValue>(*item)
                                 : std::make_unique<UnionValue>();
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ArrayValue>>) {
          return item != nullptr ? std::make_unique<ArrayValue>(*item)
                                 : std::make_unique<ArrayValue>();
        } else if constexpr (std::is_same_v<T, std::unique_ptr<AssocValue>>) {
          return item != nullptr ? std::make_unique<AssocValue>(*item)
                                 : std::make_unique<AssocValue>();
        } else {
          return item;
        }
      },
      src);
}

[[nodiscard]] std::string CanonicalLogicKey(const Logic4& lv) {
  if (!lv.IsKnown()) {
    return lv.FormatCompactSv();
  }
  if (lv.Width() <= 64u) {
    if (lv.IsSigned()) {
      const auto wide = lv.Resize(64u, true).ToU64();
      if (wide.has_value()) {
        return std::to_string(static_cast<int64_t>(*wide));
      }
    } else if (const auto u = lv.ToU64(); u.has_value()) {
      return std::to_string(*u);
    }
  }
  return lv.FormatCompactSv();
}

}  // namespace

// =============================================================================
// AggregateConstValue Lifecycle & Accessors
// =============================================================================

AggregateConstValue::AggregateConstValue() : storage(Logic4::Zero(32u, true)) {}
AggregateConstValue::~AggregateConstValue() = default;

AggregateConstValue::AggregateConstValue(const AggregateConstValue& other)
    : storage(CloneStorage(other.storage)) {}

AggregateConstValue& AggregateConstValue::operator=(const AggregateConstValue& other) {
  if (this != &other) {
    storage = CloneStorage(other.storage);
  }
  return *this;
}

AggregateConstValue::AggregateConstValue(AggregateConstValue&& other) noexcept = default;
AggregateConstValue& AggregateConstValue::operator=(AggregateConstValue&& other) noexcept = default;

AggregateConstValue::AggregateConstValue(Logic4 v) : storage(std::move(v)) {}
AggregateConstValue::AggregateConstValue(std::string v) : storage(std::move(v)) {}
AggregateConstValue::AggregateConstValue(double v) : storage(v) {}
AggregateConstValue::AggregateConstValue(UnboundedConst v) : storage(v) {}
AggregateConstValue::AggregateConstValue(StructValue v)
    : storage(std::make_unique<StructValue>(std::move(v))) {}
AggregateConstValue::AggregateConstValue(UnionValue v)
    : storage(std::make_unique<UnionValue>(std::move(v))) {}
AggregateConstValue::AggregateConstValue(ArrayValue v)
    : storage(std::make_unique<ArrayValue>(std::move(v))) {}
AggregateConstValue::AggregateConstValue(AssocValue v)
    : storage(std::make_unique<AssocValue>(std::move(v))) {}

AggregateConstValue AggregateConstValue::MakeLogic(Logic4 v) {
  return AggregateConstValue(std::move(v));
}

AggregateConstValue AggregateConstValue::MakeString(std::string v) {
  return AggregateConstValue(std::move(v));
}

AggregateConstValue AggregateConstValue::MakeDouble(double v) {
  return AggregateConstValue(v);
}

AggregateConstValue AggregateConstValue::MakeUnbounded() {
  return AggregateConstValue(UnboundedConst{});
}

AggregateConstValue AggregateConstValue::MakeStruct(StructValue v) {
  return AggregateConstValue(std::move(v));
}

AggregateConstValue AggregateConstValue::MakeUnion(UnionValue v) {
  return AggregateConstValue(std::move(v));
}

AggregateConstValue AggregateConstValue::MakeArray(ArrayValue v) {
  return AggregateConstValue(std::move(v));
}

AggregateConstValue AggregateConstValue::MakeAssoc(AssocValue v) {
  return AggregateConstValue(std::move(v));
}

AggregateConstValue::Kind AggregateConstValue::GetKind() const noexcept {
  switch (storage.index()) {
    case 0:
      return Kind::kLogic;
    case 1:
      return Kind::kString;
    case 2:
      return Kind::kDouble;
    case 3:
      return Kind::kUnbounded;
    case 4:
      return Kind::kStruct;
    case 5:
      return Kind::kUnion;
    case 6:
      return Kind::kArray;
    case 7:
      return Kind::kAssoc;
    default:
      return Kind::kLogic;
  }
}

bool AggregateConstValue::IsScalar() const noexcept {
  return storage.index() <= 3u;
}
bool AggregateConstValue::IsLogic() const noexcept {
  return std::holds_alternative<Logic4>(storage);
}
bool AggregateConstValue::IsString() const noexcept {
  return std::holds_alternative<std::string>(storage);
}
bool AggregateConstValue::IsDouble() const noexcept {
  return std::holds_alternative<double>(storage);
}
bool AggregateConstValue::IsUnbounded() const noexcept {
  return std::holds_alternative<UnboundedConst>(storage);
}
bool AggregateConstValue::IsStruct() const noexcept {
  return std::holds_alternative<std::unique_ptr<StructValue>>(storage);
}
bool AggregateConstValue::IsUnion() const noexcept {
  return std::holds_alternative<std::unique_ptr<UnionValue>>(storage);
}
bool AggregateConstValue::IsArray() const noexcept {
  return std::holds_alternative<std::unique_ptr<ArrayValue>>(storage);
}
bool AggregateConstValue::IsAssoc() const noexcept {
  return std::holds_alternative<std::unique_ptr<AssocValue>>(storage);
}

const Logic4* AggregateConstValue::AsLogic() const noexcept {
  return std::get_if<Logic4>(&storage);
}
Logic4* AggregateConstValue::AsLogic() noexcept {
  return std::get_if<Logic4>(&storage);
}
const std::string* AggregateConstValue::AsString() const noexcept {
  return std::get_if<std::string>(&storage);
}
std::string* AggregateConstValue::AsString() noexcept {
  return std::get_if<std::string>(&storage);
}
const double* AggregateConstValue::AsDouble() const noexcept {
  return std::get_if<double>(&storage);
}
double* AggregateConstValue::AsDouble() noexcept {
  return std::get_if<double>(&storage);
}
const StructValue* AggregateConstValue::AsStruct() const noexcept {
  const auto* p = std::get_if<std::unique_ptr<StructValue>>(&storage);
  return p != nullptr ? p->get() : nullptr;
}
StructValue* AggregateConstValue::AsStruct() noexcept {
  auto* p = std::get_if<std::unique_ptr<StructValue>>(&storage);
  return p != nullptr ? p->get() : nullptr;
}
const UnionValue* AggregateConstValue::AsUnion() const noexcept {
  const auto* p = std::get_if<std::unique_ptr<UnionValue>>(&storage);
  return p != nullptr ? p->get() : nullptr;
}
UnionValue* AggregateConstValue::AsUnion() noexcept {
  auto* p = std::get_if<std::unique_ptr<UnionValue>>(&storage);
  return p != nullptr ? p->get() : nullptr;
}
const ArrayValue* AggregateConstValue::AsArray() const noexcept {
  const auto* p = std::get_if<std::unique_ptr<ArrayValue>>(&storage);
  return p != nullptr ? p->get() : nullptr;
}
ArrayValue* AggregateConstValue::AsArray() noexcept {
  auto* p = std::get_if<std::unique_ptr<ArrayValue>>(&storage);
  return p != nullptr ? p->get() : nullptr;
}
const AssocValue* AggregateConstValue::AsAssoc() const noexcept {
  const auto* p = std::get_if<std::unique_ptr<AssocValue>>(&storage);
  return p != nullptr ? p->get() : nullptr;
}
AssocValue* AggregateConstValue::AsAssoc() noexcept {
  auto* p = std::get_if<std::unique_ptr<AssocValue>>(&storage);
  return p != nullptr ? p->get() : nullptr;
}

bool AggregateConstValue::operator==(const AggregateConstValue& rhs) const noexcept {
  if (storage.index() != rhs.storage.index()) {
    return false;
  }
  return std::visit(
      [&]<typename T>(const T& lhs) -> bool {
        const auto& other = std::get<T>(rhs.storage);
        if constexpr (std::is_same_v<T, Logic4>) {
          return lhs.IsSigned() == other.IsSigned() && lhs == other;
        } else if constexpr (std::is_same_v<T, std::string>) {
          return lhs == other;
        } else if constexpr (std::is_same_v<T, double>) {
          return std::bit_cast<uint64_t>(lhs) == std::bit_cast<uint64_t>(other);
        } else if constexpr (std::is_same_v<T, UnboundedConst>) {
          return true;
        } else {
          if (lhs == nullptr || other == nullptr) {
            return lhs == other;
          }
          return *lhs == *other;
        }
      },
      storage);
}

uint64_t AggregateConstValue::Hash() const noexcept {
  uint64_t seed = kHashBasis;
  HashAggregateInto(seed, *this);
  return seed;
}

// =============================================================================
// Composite Value Methods
// =============================================================================

bool StructValue::operator==(const StructValue& rhs) const noexcept {
  return type_name == rhs.type_name && fields == rhs.fields;
}

bool UnionValue::operator==(const UnionValue& rhs) const noexcept {
  return type_name == rhs.type_name && active_field == rhs.active_field && value == rhs.value;
}

std::optional<size_t> ArrayValue::ResolveIndex(int64_t sv_index) const noexcept {
  if (elements.empty()) {
    return std::nullopt;
  }
  if (is_queue || is_dynamic || (left_bound == 0 && right_bound == -1)) {
    if (sv_index < 0 || static_cast<size_t>(sv_index) >= elements.size()) {
      return std::nullopt;
    }
    return static_cast<size_t>(sv_index);
  }
  if (left_bound <= right_bound) {
    if (sv_index < left_bound || sv_index > right_bound) {
      return std::nullopt;
    }
    const auto slot = static_cast<size_t>(sv_index - left_bound);
    return slot < elements.size() ? std::optional<size_t>(slot) : std::nullopt;
  }
  if (sv_index > left_bound || sv_index < right_bound) {
    return std::nullopt;
  }
  const auto slot = static_cast<size_t>(left_bound - sv_index);
  return slot < elements.size() ? std::optional<size_t>(slot) : std::nullopt;
}

int64_t ArrayValue::EffectiveRightBound() const noexcept {
  if (is_queue || is_dynamic || (left_bound == 0 && right_bound == -1)) {
    return elements.empty() ? -1 : static_cast<int64_t>(elements.size()) - 1;
  }
  return right_bound;
}

bool ArrayValue::operator==(const ArrayValue& rhs) const noexcept {
  return left_bound == rhs.left_bound && right_bound == rhs.right_bound &&
         is_queue == rhs.is_queue && is_dynamic == rhs.is_dynamic && elements == rhs.elements;
}

bool AssocValue::operator==(const AssocValue& rhs) const noexcept {
  return key_type == rhs.key_type && entries == rhs.entries;
}

// =============================================================================
// Conversion & Aggregate Manipulation Helpers
// =============================================================================

AggregateConstValue FromConstValue(const ConstValue& cv) {
  return std::visit(
      []<typename T>(const T& v) -> AggregateConstValue { return AggregateConstValue(v); }, cv);
}

AggregateConstValue FromConstValue(ConstValue&& cv) {
  return std::visit(
      []<typename T>(T&& v) -> AggregateConstValue {
        return AggregateConstValue(std::forward<T>(v));
      },
      std::move(cv));
}

std::optional<ConstValue> ToConstValue(const AggregateConstValue& val) {
  if (const auto* lv = val.AsLogic(); lv != nullptr) {
    return ConstValue{*lv};
  }
  if (const auto* sv = val.AsString(); sv != nullptr) {
    return ConstValue{*sv};
  }
  if (const auto* dv = val.AsDouble(); dv != nullptr) {
    return ConstValue{*dv};
  }
  if (val.IsUnbounded()) {
    return ConstValue{UnboundedConst{}};
  }
  return std::nullopt;
}

std::string CanonicalAssocKey(const AggregateConstValue& key) {
  if (const auto* sv = key.AsString(); sv != nullptr) {
    return *sv;
  }
  if (const auto* lv = key.AsLogic(); lv != nullptr) {
    return CanonicalLogicKey(*lv);
  }
  if (const auto* dv = key.AsDouble(); dv != nullptr) {
    return std::to_string(*dv);
  }
  if (key.IsUnbounded()) {
    return "$";
  }
  return sv::Format("#agg:{:x}", key.Hash());
}

std::string CanonicalAssocKey(const ConstValue& key) {
  if (const auto* sv = std::get_if<std::string>(&key); sv != nullptr) {
    return *sv;
  }
  if (const auto* lv = std::get_if<Logic4>(&key); lv != nullptr) {
    return CanonicalLogicKey(*lv);
  }
  if (const auto* dv = std::get_if<double>(&key); dv != nullptr) {
    return std::to_string(*dv);
  }
  return "$";
}

const AggregateConstValue* LookupAggregateField(const AggregateConstValue& agg,
                                                std::string_view field_name) noexcept {
  if (const auto* st = agg.AsStruct(); st != nullptr) {
    for (const auto& [name, val] : st->fields) {
      if (name == field_name) {
        return &val;
      }
    }
    return nullptr;
  }
  if (const auto* un = agg.AsUnion(); un != nullptr) {
    if (un->active_field == field_name) {
      return &un->value;
    }
    return nullptr;
  }
  return nullptr;
}

AggregateConstValue* LookupAggregateFieldMut(AggregateConstValue& agg,
                                             std::string_view field_name) noexcept {
  if (auto* st = agg.AsStruct(); st != nullptr) {
    for (auto& [name, val] : st->fields) {
      if (name == field_name) {
        return &val;
      }
    }
    return nullptr;
  }
  if (auto* un = agg.AsUnion(); un != nullptr) {
    if (un->active_field == field_name) {
      return &un->value;
    }
    return nullptr;
  }
  return nullptr;
}

bool SetAggregateField(AggregateConstValue& agg, std::string_view field_name,
                       AggregateConstValue value) {
  if (auto* st = agg.AsStruct(); st != nullptr) {
    for (auto& [name, val] : st->fields) {
      if (name == field_name) {
        val = std::move(value);
        return true;
      }
    }
    st->fields.emplace_back(std::string(field_name), std::move(value));
    return true;
  }
  if (auto* un = agg.AsUnion(); un != nullptr) {
    un->active_field = std::string(field_name);
    un->value = std::move(value);
    return true;
  }
  return false;
}

const AggregateConstValue* IndexAggregate(const AggregateConstValue& agg, int64_t index) noexcept {
  if (const auto* arr = agg.AsArray(); arr != nullptr) {
    const auto slot = arr->ResolveIndex(index);
    if (!slot.has_value()) {
      return nullptr;
    }
    return &arr->elements[*slot];
  }
  if (const auto* assoc = agg.AsAssoc(); assoc != nullptr) {
    const auto it = assoc->entries.find(std::to_string(index));
    if (it == assoc->entries.end()) {
      return nullptr;
    }
    return &it->second;
  }
  return nullptr;
}

const AggregateConstValue* IndexAggregate(const AggregateConstValue& agg,
                                          std::string_view key) noexcept {
  if (const auto* assoc = agg.AsAssoc(); assoc != nullptr) {
    const auto it = assoc->entries.find(std::string(key));
    if (it == assoc->entries.end()) {
      return nullptr;
    }
    return &it->second;
  }
  return nullptr;
}

AggregateConstValue* IndexAggregateMut(AggregateConstValue& agg, int64_t index) {
  if (auto* arr = agg.AsArray(); arr != nullptr) {
    const auto slot = arr->ResolveIndex(index);
    if (!slot.has_value()) {
      return nullptr;
    }
    return &arr->elements[*slot];
  }
  if (auto* assoc = agg.AsAssoc(); assoc != nullptr) {
    return &assoc->entries[std::to_string(index)];
  }
  return nullptr;
}

AggregateConstValue* IndexAggregateMut(AggregateConstValue& agg, std::string_view key) {
  if (auto* assoc = agg.AsAssoc(); assoc != nullptr) {
    return &assoc->entries[std::string(key)];
  }
  return nullptr;
}

Result<ArrayValue> SliceAggregateArray(const AggregateConstValue& agg, int64_t left, int64_t right,
                                       SourceLoc loc) {
  const auto* arr = agg.AsArray();
  if (arr == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "cannot slice non-array aggregate constant", loc));
  }
  ArrayValue out;
  out.left_bound = 0;
  out.is_queue = arr->is_queue;
  if (arr->elements.empty()) {
    out.right_bound = -1;
    return out;
  }
  const int64_t step = (left <= right) ? 1 : -1;
  for (int64_t idx = left;; idx += step) {
    const auto slot = arr->ResolveIndex(idx);
    if (!slot.has_value()) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      sv::Format("constant array slice index {} out of bounds", idx), loc));
    }
    out.elements.push_back(arr->elements[*slot]);
    if (idx == right) {
      break;
    }
  }
  out.right_bound = out.elements.empty() ? -1 : static_cast<int32_t>(out.elements.size()) - 1;
  return out;
}

size_t AggregateSize(const AggregateConstValue& agg) noexcept {
  if (const auto* arr = agg.AsArray(); arr != nullptr) {
    return arr->elements.size();
  }
  if (const auto* assoc = agg.AsAssoc(); assoc != nullptr) {
    return assoc->entries.size();
  }
  if (const auto* st = agg.AsStruct(); st != nullptr) {
    return st->fields.size();
  }
  if (const auto* sv = agg.AsString(); sv != nullptr) {
    return sv->size();
  }
  return 0u;
}

bool AssocExists(const AggregateConstValue& agg, std::string_view canonical_key) noexcept {
  const auto* assoc = agg.AsAssoc();
  if (assoc == nullptr) {
    return false;
  }
  return assoc->entries.find(std::string(canonical_key)) != assoc->entries.end();
}

bool AssocDelete(AggregateConstValue& agg, std::optional<std::string_view> canonical_key) {
  auto* assoc = agg.AsAssoc();
  if (assoc == nullptr) {
    return false;
  }
  if (!canonical_key.has_value()) {
    assoc->entries.clear();
    return true;
  }
  assoc->entries.erase(std::string(*canonical_key));
  return true;
}

bool QueuePushBack(AggregateConstValue& agg, AggregateConstValue elem) {
  auto* arr = agg.AsArray();
  if (arr == nullptr) {
    return false;
  }
  arr->elements.push_back(std::move(elem));
  arr->left_bound = 0;
  arr->right_bound = static_cast<int32_t>(arr->elements.size()) - 1;
  return true;
}

bool QueuePushFront(AggregateConstValue& agg, AggregateConstValue elem) {
  auto* arr = agg.AsArray();
  if (arr == nullptr) {
    return false;
  }
  arr->elements.insert(arr->elements.begin(), std::move(elem));
  arr->left_bound = 0;
  arr->right_bound = static_cast<int32_t>(arr->elements.size()) - 1;
  return true;
}

std::optional<AggregateConstValue> QueuePopFront(AggregateConstValue& agg) {
  auto* arr = agg.AsArray();
  if (arr == nullptr || arr->elements.empty()) {
    return std::nullopt;
  }
  AggregateConstValue front = std::move(arr->elements.front());
  arr->elements.erase(arr->elements.begin());
  arr->left_bound = 0;
  arr->right_bound = arr->elements.empty() ? -1 : static_cast<int32_t>(arr->elements.size()) - 1;
  return front;
}

std::optional<AggregateConstValue> QueuePopBack(AggregateConstValue& agg) {
  auto* arr = agg.AsArray();
  if (arr == nullptr || arr->elements.empty()) {
    return std::nullopt;
  }
  AggregateConstValue back = std::move(arr->elements.back());
  arr->elements.pop_back();
  arr->left_bound = 0;
  arr->right_bound = arr->elements.empty() ? -1 : static_cast<int32_t>(arr->elements.size()) - 1;
  return back;
}

// =============================================================================
// Public Expression Evaluation Facades
// =============================================================================

Result<AggregateConstValue> EvalAggregateConstExpr(
    const syntax::Expr& expr,
    const std::unordered_map<std::string, AggregateConstValue>& bindings) {
  detail::ElabScopeEnv env;
  for (const auto& [name, val] : bindings) {
    if (auto scalar = ToConstValue(val); scalar.has_value()) {
      env.params.emplace(name, std::move(*scalar));
    }
    env.AggregateParams().emplace(name, val);
  }
  const std::unordered_map<std::string, detail::ElabScopeEnv> empty_pkgs;
  return detail::EvalElabAggregateConst(expr, env, empty_pkgs);
}

Result<AggregateConstValue> EvalAggregateConstExpr(const syntax::Expr& expr,
                                                   const ElaboratedInstance& inst,
                                                   const ElaboratedDesign* design) {
  detail::ElabScopeEnv unit_env;
  const UnitScopeTables* us = inst.UnitScope() != nullptr
                                  ? inst.UnitScope()
                                  : (design != nullptr ? design->unit_scope.get() : nullptr);
  if (us != nullptr) {
    unit_env.params = us->params;
    if (!us->array_params.empty()) {
      unit_env.ArrayParams() = us->array_params;
    }
    for (const auto& [k, sp] : us->aggregate_params) {
      if (sp != nullptr) {
        unit_env.AggregateParams().emplace(k, *sp);
      }
    }
    if (!us->param_types.empty()) {
      unit_env.ParamTypes() = us->param_types;
    }
    if (!us->typedefs.empty()) {
      unit_env.Typedefs() = us->typedefs;
    }
    if (!us->enum_constants.empty()) {
      unit_env.Enums() = us->enum_constants;
    }
  }

  detail::ElabScopeEnv env;
  if (us != nullptr) {
    env.parent = &unit_env;
  }
  const CanonicalInstanceBody& body = inst.Body();
  env.params = body.params;
  if (!body.array_params.empty()) {
    env.ArrayParams() = body.array_params;
  }
  for (const auto& [k, sp] : body.aggregate_params) {
    if (sp != nullptr) {
      env.AggregateParams().emplace(k, *sp);
    }
  }
  if (!body.param_types.empty()) {
    env.ParamTypes() = body.param_types;
  }
  if (!body.typedefs.empty()) {
    env.Typedefs() = body.typedefs;
  }
  if (!body.enum_constants.empty()) {
    env.Enums() = body.enum_constants;
  }

  std::unordered_map<std::string, detail::ElabScopeEnv> pkg_envs;
  if (design != nullptr) {
    for (const auto& [uname, usub] : design->unit_subprograms) {
      if (usub != nullptr && !usub->is_task) {
        env.Functions().insert_or_assign(uname, usub);
      }
    }
    for (const auto& [pname, pmap] : design->package_params) {
      pkg_envs[pname].params = pmap;
    }
    for (const auto& [pname, amap] : design->package_aggregate_params) {
      for (const auto& [k, sp] : amap) {
        if (sp != nullptr) {
          pkg_envs[pname].AggregateParams().emplace(k, *sp);
        }
      }
    }
    for (const auto& [pname, emap] : design->package_enums) {
      if (!emap.empty()) {
        pkg_envs[pname].Enums() = emap;
      }
    }
    for (const auto& [pname, tmap] : design->package_typedefs) {
      if (!tmap.empty()) {
        pkg_envs[pname].Typedefs() = tmap;
      }
    }
    for (const auto& [pname, pdecl] : design->packages) {
      if (pdecl != nullptr) {
        for (const syntax::ModuleItem& item : pdecl->items) {
          if (const auto* sub = std::get_if<SubprogramDecl>(&item.node);
              sub != nullptr && !sub->is_task) {
            pkg_envs[pname].Functions().insert_or_assign(sub->name, sub);
          }
        }
      }
    }
    auto apply_import_fns = [&](const syntax::ImportDecl& imp) {
      const auto pit = pkg_envs.find(imp.package_name);
      if (pit == pkg_envs.end()) {
        return;
      }
      const auto* pr = pit->second.RareOrNull();
      if (pr == nullptr || pr->functions.empty()) {
        return;
      }
      if (imp.symbol_name == "*") {
        for (const auto& [fname, fptr] : pr->functions) {
          env.Functions().insert_or_assign(fname, fptr);
        }
      } else if (const auto fit = pr->functions.find(imp.symbol_name); fit != pr->functions.end()) {
        env.Functions().insert_or_assign(fit->first, fit->second);
      }
    };
    for (const syntax::ImportDecl& imp : design->unit_imports) {
      apply_import_fns(imp);
    }
    if (inst.decl != nullptr) {
      for (const syntax::ModuleItem& item : inst.decl->items) {
        if (const auto* imp = std::get_if<syntax::ImportDecl>(&item.node); imp != nullptr) {
          apply_import_fns(*imp);
        }
      }
    }
  }
  for (const SubprogramDecl* sub : body.subprograms) {
    if (sub != nullptr && !sub->is_task) {
      env.Functions().insert_or_assign(sub->name, sub);
    }
  }
  return detail::EvalElabAggregateConst(expr, env, pkg_envs);
}

}  // namespace sv::sema
