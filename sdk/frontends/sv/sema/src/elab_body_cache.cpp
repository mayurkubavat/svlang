/// @file
/// @brief Flyweight `CanonicalInstanceBody` structural hash-consing cache for identical module
/// specializations.
///
/// Invariant: only parameter/type-identical module specializations share an immutable
/// `CanonicalInstanceBody`.

// =============================================================================
// elab_body_cache.cpp — Flyweight Canonical Module-Body Cache Implementation
// =============================================================================

#include "elab_body_cache.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <functional>
#include <string_view>
#include <type_traits>
#include <utility>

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

void HashConstValue(uint64_t& seed, const ConstValue& cv) noexcept {
  HashMixU64(seed, static_cast<uint64_t>(cv.index()));
  std::visit(
      [&]<typename T>(const T& val) {
        if constexpr (std::is_same_v<T, Logic4>) {
          HashLogic4(seed, val);
        } else if constexpr (std::is_same_v<T, std::string>) {
          HashString(seed, val);
        } else if constexpr (std::is_same_v<T, double>) {
          HashMixU64(seed, std::bit_cast<uint64_t>(val));
        } else {
          HashMixU64(seed, 0x554e4244ULL);
        }
      },
      cv);
}

void HashStructField(uint64_t& seed, const ResolvedStructField& sf) noexcept {
  HashString(seed, sf.name);
  HashMixU64(seed, static_cast<uint64_t>(sf.lsb_offset));
  HashMixU64(seed, static_cast<uint64_t>(sf.width));
  const uint64_t flags = (sf.is_signed ? 1ULL : 0ULL) | (sf.is_packed ? 2ULL : 0ULL) |
                         (sf.four_state ? 4ULL : 0ULL) | (sf.is_real ? 8ULL : 0ULL) |
                         (sf.is_shortreal ? 16ULL : 0ULL) | (sf.is_string ? 32ULL : 0ULL) |
                         (sf.is_void ? 64ULL : 0ULL) | (sf.is_union ? 128ULL : 0ULL);
  HashMixU64(seed, flags);
  HashMixU64(seed, static_cast<uint64_t>(sf.tag_index));
  HashMixU64(seed, static_cast<uint64_t>(sf.packed_elem_width));
  HashMixU64(seed, static_cast<uint64_t>(sf.packed_dims.size()));
  for (const auto& [hi, lo] : sf.packed_dims) {
    HashMixU64(seed, (static_cast<uint64_t>(static_cast<uint32_t>(hi)) << 32u) |
                         static_cast<uint64_t>(static_cast<uint32_t>(lo)));
  }
  HashMixU64(seed, static_cast<uint64_t>(sf.sub_fields.size()));
  for (const ResolvedStructField& sub : sf.sub_fields) {
    HashStructField(seed, sub);
  }
  HashMixU64(seed, static_cast<uint64_t>(sf.unpacked_dims.size()));
  for (const ResolvedUnpackedDim& d : sf.unpacked_dims) {
    HashMixU64(seed, static_cast<uint64_t>(d.kind));
    HashMixU64(seed, static_cast<uint64_t>(static_cast<uint32_t>(d.left)));
    HashMixU64(seed, static_cast<uint64_t>(static_cast<uint32_t>(d.right)));
    HashMixU64(seed, static_cast<uint64_t>(d.count));
    HashString(seed, d.assoc_key_type);
  }
}

void HashResolvedType(uint64_t& seed, const ResolvedType& rt) noexcept {
  HashMixU64(seed, static_cast<uint64_t>(rt.kind));
  HashMixU64(seed, static_cast<uint64_t>(rt.net_kind));
  HashMixU64(seed, static_cast<uint64_t>(rt.drive_strength.strength0));
  HashMixU64(seed, static_cast<uint64_t>(rt.drive_strength.strength1));
  HashMixU64(seed, static_cast<uint64_t>(rt.charge_strength));
  HashMixU64(seed, static_cast<uint64_t>(rt.width));
  HashMixU64(seed, static_cast<uint64_t>(static_cast<uint32_t>(rt.msb)));
  HashMixU64(seed, static_cast<uint64_t>(static_cast<uint32_t>(rt.lsb)));
  const uint64_t flags = (rt.is_signed ? 1ULL : 0ULL) | (rt.is_packed ? 2ULL : 0ULL) |
                         (rt.four_state ? 4ULL : 0ULL) | (rt.is_shortreal ? 8ULL : 0ULL) |
                         (rt.is_user_nettype ? 16ULL : 0ULL) | (rt.is_union ? 32ULL : 0ULL) |
                         (rt.is_tagged_union ? 64ULL : 0ULL);
  HashMixU64(seed, flags);
  HashString(seed, rt.user_nettype_name);
  HashString(seed, rt.nettype_resolve_fn);
  HashString(seed, rt.nettype_resolve_pkg);
  HashMixU64(seed, static_cast<uint64_t>(rt.tag_width));
  HashMixU64(seed, static_cast<uint64_t>(rt.tag_lsb));
  HashMixU64(seed, static_cast<uint64_t>(rt.packed_elem_width));
  HashMixU64(seed, static_cast<uint64_t>(rt.packed_dims.size()));
  for (const auto& [hi, lo] : rt.packed_dims) {
    HashMixU64(seed, (static_cast<uint64_t>(static_cast<uint32_t>(hi)) << 32u) |
                         static_cast<uint64_t>(static_cast<uint32_t>(lo)));
  }
  HashString(seed, rt.type_name);
  HashString(seed, rt.modport_name);
  HashMixU64(seed, static_cast<uint64_t>(rt.struct_fields.size()));
  for (const ResolvedStructField& sf : rt.struct_fields) {
    HashStructField(seed, sf);
  }
  HashMixU64(seed, static_cast<uint64_t>(rt.enum_members.size()));
  for (const auto& [ename, eval] : rt.enum_members) {
    HashString(seed, ename);
    HashLogic4(seed, eval);
  }
}

[[nodiscard]] bool Logic4KeyEqual(const Logic4& a, const Logic4& b) noexcept {
  return a.IsSigned() == b.IsSigned() && a == b;
}

[[nodiscard]] bool ConstValueKeyEqual(const ConstValue& a, const ConstValue& b) noexcept {
  if (a.index() != b.index()) {
    return false;
  }
  return std::visit(
      [&]<typename T>(const T& lhs) -> bool {
        const auto& rhs = std::get<T>(b);
        if constexpr (std::is_same_v<T, Logic4>) {
          return Logic4KeyEqual(lhs, rhs);
        } else if constexpr (std::is_same_v<T, std::string>) {
          return lhs == rhs;
        } else if constexpr (std::is_same_v<T, double>) {
          return std::bit_cast<uint64_t>(lhs) == std::bit_cast<uint64_t>(rhs);
        } else {
          return true;
        }
      },
      a);
}

[[nodiscard]] bool StructFieldKeyEqual(const ResolvedStructField& a,
                                       const ResolvedStructField& b) noexcept {
  if (a.name != b.name || a.lsb_offset != b.lsb_offset || a.width != b.width ||
      a.is_signed != b.is_signed || a.is_packed != b.is_packed || a.four_state != b.four_state ||
      a.is_real != b.is_real || a.is_shortreal != b.is_shortreal || a.is_string != b.is_string ||
      a.is_void != b.is_void || a.is_union != b.is_union || a.tag_index != b.tag_index ||
      a.packed_elem_width != b.packed_elem_width || a.packed_dims != b.packed_dims ||
      a.sub_fields.size() != b.sub_fields.size() ||
      a.unpacked_dims.size() != b.unpacked_dims.size()) {
    return false;
  }
  for (size_t i = 0; i < a.sub_fields.size(); ++i) {
    if (!StructFieldKeyEqual(a.sub_fields[i], b.sub_fields[i])) {
      return false;
    }
  }
  for (size_t i = 0; i < a.unpacked_dims.size(); ++i) {
    const ResolvedUnpackedDim& da = a.unpacked_dims[i];
    const ResolvedUnpackedDim& db = b.unpacked_dims[i];
    if (da.kind != db.kind || da.left != db.left || da.right != db.right || da.count != db.count ||
        da.assoc_key_type != db.assoc_key_type) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool ResolvedTypeKeyEqual(const ResolvedType& a, const ResolvedType& b) noexcept {
  if (a.kind != b.kind || a.net_kind != b.net_kind || a.drive_strength != b.drive_strength ||
      a.charge_strength != b.charge_strength || a.width != b.width || a.msb != b.msb ||
      a.lsb != b.lsb || a.is_signed != b.is_signed || a.is_packed != b.is_packed ||
      a.four_state != b.four_state || a.is_shortreal != b.is_shortreal ||
      a.is_user_nettype != b.is_user_nettype || a.user_nettype_name != b.user_nettype_name ||
      a.nettype_resolve_fn != b.nettype_resolve_fn ||
      a.nettype_resolve_pkg != b.nettype_resolve_pkg || a.is_union != b.is_union ||
      a.is_tagged_union != b.is_tagged_union || a.tag_width != b.tag_width ||
      a.tag_lsb != b.tag_lsb || a.packed_elem_width != b.packed_elem_width ||
      a.packed_dims != b.packed_dims || a.type_name != b.type_name ||
      a.modport_name != b.modport_name || a.struct_fields.size() != b.struct_fields.size() ||
      a.enum_members.size() != b.enum_members.size()) {
    return false;
  }
  for (size_t i = 0; i < a.struct_fields.size(); ++i) {
    if (!StructFieldKeyEqual(a.struct_fields[i], b.struct_fields[i])) {
      return false;
    }
  }
  for (size_t i = 0; i < a.enum_members.size(); ++i) {
    if (a.enum_members[i].first != b.enum_members[i].first ||
        !Logic4KeyEqual(a.enum_members[i].second, b.enum_members[i].second)) {
      return false;
    }
  }
  return true;
}

}  // namespace

BodyCacheKey BodyCacheKey::Make(
    const ModuleDecl* decl, Timescale timescale,
    const std::unordered_map<std::string, ConstValue>& overrides,
    const std::unordered_map<std::string, ResolvedType>* type_overrides,
    const std::unordered_map<std::string, std::vector<ConstValue>>* array_overrides,
    const std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>>*
        aggregate_overrides) {
  BodyCacheKey key;
  key.decl = decl;
  key.timescale = timescale;

  key.params.reserve(overrides.size());
  for (const auto& [name, val] : overrides) {
    key.params.emplace_back(name, val);
  }
  std::ranges::sort(key.params, [](const auto& a, const auto& b) { return a.first < b.first; });

  if (type_overrides != nullptr && !type_overrides->empty()) {
    key.type_params.reserve(type_overrides->size());
    for (const auto& [name, rt] : *type_overrides) {
      key.type_params.emplace_back(name, rt);
    }
    std::ranges::sort(key.type_params,
                      [](const auto& a, const auto& b) { return a.first < b.first; });
  }

  if (array_overrides != nullptr && !array_overrides->empty()) {
    key.array_params.reserve(array_overrides->size());
    for (const auto& [name, elems] : *array_overrides) {
      key.array_params.emplace_back(name, elems);
    }
    std::ranges::sort(key.array_params,
                      [](const auto& a, const auto& b) { return a.first < b.first; });
  }

  if (aggregate_overrides != nullptr && !aggregate_overrides->empty()) {
    key.aggregate_params.reserve(aggregate_overrides->size());
    for (const auto& [name, agg] : *aggregate_overrides) {
      key.aggregate_params.emplace_back(name, agg);
    }
    std::ranges::sort(key.aggregate_params,
                      [](const auto& a, const auto& b) { return a.first < b.first; });
  }

  uint64_t seed = kHashBasis;
  HashMixU64(seed, static_cast<uint64_t>(std::hash<const ModuleDecl*>{}(key.decl)));
  HashMixU64(seed, static_cast<uint64_t>(static_cast<uint32_t>(key.timescale.unit_exp)));
  HashMixU64(seed, static_cast<uint64_t>(static_cast<uint32_t>(key.timescale.precision_exp)));

  HashMixU64(seed, static_cast<uint64_t>(key.params.size()));
  for (const auto& [name, val] : key.params) {
    HashString(seed, name);
    HashConstValue(seed, val);
  }

  HashMixU64(seed, static_cast<uint64_t>(key.type_params.size()));
  for (const auto& [name, rt] : key.type_params) {
    HashString(seed, name);
    HashResolvedType(seed, rt);
  }

  HashMixU64(seed, static_cast<uint64_t>(key.array_params.size()));
  for (const auto& [name, elems] : key.array_params) {
    HashString(seed, name);
    HashMixU64(seed, static_cast<uint64_t>(elems.size()));
    for (const ConstValue& elem : elems) {
      HashConstValue(seed, elem);
    }
  }

  HashMixU64(seed, static_cast<uint64_t>(key.aggregate_params.size()));
  for (const auto& [name, agg] : key.aggregate_params) {
    HashString(seed, name);
    HashMixU64(seed, agg != nullptr ? agg->Hash() : 0ULL);
  }

  key.hash = static_cast<size_t>(seed);
  return key;
}

bool BodyCacheKey::operator==(const BodyCacheKey& rhs) const noexcept {
  if (hash != rhs.hash || decl != rhs.decl || timescale != rhs.timescale ||
      params.size() != rhs.params.size() || type_params.size() != rhs.type_params.size() ||
      array_params.size() != rhs.array_params.size() ||
      aggregate_params.size() != rhs.aggregate_params.size()) {
    return false;
  }
  for (size_t i = 0; i < params.size(); ++i) {
    if (params[i].first != rhs.params[i].first ||
        !ConstValueKeyEqual(params[i].second, rhs.params[i].second)) {
      return false;
    }
  }
  for (size_t i = 0; i < type_params.size(); ++i) {
    if (type_params[i].first != rhs.type_params[i].first ||
        !ResolvedTypeKeyEqual(type_params[i].second, rhs.type_params[i].second)) {
      return false;
    }
  }
  for (size_t i = 0; i < array_params.size(); ++i) {
    if (array_params[i].first != rhs.array_params[i].first ||
        array_params[i].second.size() != rhs.array_params[i].second.size()) {
      return false;
    }
    for (size_t j = 0; j < array_params[i].second.size(); ++j) {
      if (!ConstValueKeyEqual(array_params[i].second[j], rhs.array_params[i].second[j])) {
        return false;
      }
    }
  }
  for (size_t i = 0; i < aggregate_params.size(); ++i) {
    if (aggregate_params[i].first != rhs.aggregate_params[i].first) {
      return false;
    }
    const auto& lhs_agg = aggregate_params[i].second;
    const auto& rhs_agg = rhs.aggregate_params[i].second;
    if (lhs_agg == nullptr || rhs_agg == nullptr) {
      if (lhs_agg != rhs_agg) {
        return false;
      }
    } else if (!(*lhs_agg == *rhs_agg)) {
      return false;
    }
  }
  return true;
}

std::shared_ptr<const CanonicalInstanceBody> InstanceBodyCache::Find(
    const BodyCacheKey& key) const {
  const auto it = entries_.find(key);
  if (it == entries_.end()) {
    return nullptr;
  }
  return it->second;
}

std::shared_ptr<const CanonicalInstanceBody> InstanceBodyCache::Lookup(const BodyCacheKey& key) {
  const auto it = entries_.find(key);
  if (it == entries_.end()) {
    ++misses_;
    return nullptr;
  }
  ++hits_;
  return it->second;
}

void InstanceBodyCache::Insert(BodyCacheKey key,
                               std::shared_ptr<const CanonicalInstanceBody> body) {
  entries_.insert_or_assign(std::move(key), std::move(body));
}

namespace detail {

ElaboratedInstance MaterializeInstanceFromBody(
    const std::shared_ptr<const CanonicalInstanceBody>& body, std::string inst_name,
    std::string full_path, const syntax::ModuleInstDecl* inst_ast) {
  ElaboratedInstance out;
  out.inst_name = std::move(inst_name);
  out.full_path = std::move(full_path);
  out.inst_ast = inst_ast;
  out.canonical_body = body;
  if (body == nullptr) {
    return out;
  }

  out.module_name = body->module_name;
  out.library_name = body->library_name;
  out.is_cell = body->is_cell;
  out.is_interface = body->is_interface;
  out.is_program = body->is_program;
  out.is_checker = body->is_checker;
  out.timescale = body->timescale;
  out.decl = body->decl;
  out.loc = body->loc;

  out.params = body->params;
  out.array_params = body->array_params;
  out.aggregate_params = body->aggregate_params;
  out.param_types = body->param_types;
  out.typedefs = body->typedefs;
  out.enum_constants = body->enum_constants;

  out.ports = body->ports;
  out.signals = body->signals;
  out.assigns = body->assigns;
  out.assign_gen_ctxs = body->assign_gen_ctxs;
  out.aliases = body->aliases;
  out.default_disable_iff = body->default_disable_iff;
  out.processes = body->processes;
  out.process_gen_ctxs = body->process_gen_ctxs;
  out.gates = body->gates;
  out.gate_gen_ctxs = body->gate_gen_ctxs;
  out.subprograms = body->subprograms;
  out.dpi_decls = body->dpi_decls;
  out.modports = body->modports;
  out.clockings = body->clockings;
  out.binds = body->binds;
  out.active_binds = body->active_binds;
  out.instance_arrays = body->instance_arrays;
  out.classes = body->classes;
  out.out_of_block_constraints = body->out_of_block_constraints;
  out.covergroups = body->covergroups;
  out.bound_transition_bins = body->bound_transition_bins;
  out.sva_decls = body->sva_decls;
  out.concurrent_asserts = body->concurrent_asserts;
  out.concurrent_assert_gen_ctxs = body->concurrent_assert_gen_ctxs;
  out.timing_checks = body->timing_checks;

  out.children.reserve(body->child_specs.size());
  return out;
}

}  // namespace detail

}  // namespace sv::sema
