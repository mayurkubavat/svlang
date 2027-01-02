/// @file
/// @brief Canonical 128-bit BLAKE3 Type & Class Specialization GUID implementation.

#include "sv/sema/type_guid.hpp"

#include <bit>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "sv/base/hash.hpp"

namespace sv::sema {

namespace {

constexpr std::string_view kAggConstDomain = "sv.sema.agg_const.v1";
constexpr std::string_view kTypeGuidDomain = "sv.sema.type_guid.v1";
constexpr std::string_view kPackedArrayTypeGuidDomain = "sv.sema.type_guid.packed_array.v1";
constexpr std::string_view kUnpackedArrayTypeGuidDomain = "sv.sema.type_guid.unpacked_array.v1";
constexpr std::string_view kStructuralTypeGuidDomain = "sv.sema.type_guid.structural.v1";
constexpr std::string_view kSignalTypeGuidDomain = "sv.sema.signal_type_guid.v1";
constexpr std::string_view kClassGuidDomain = "sv.sema.class_guid.v1";
constexpr std::string_view kClassDeclGuidDomain = "sv.sema.class_decl_guid.v1";

void HashBool(Blake3Hasher& h, bool v) noexcept {
  h.UpdateU8(v ? 1u : 0u);
}

void HashI32(Blake3Hasher& h, int32_t v) noexcept {
  h.UpdateU32(static_cast<uint32_t>(v));
}

void HashStable128(Blake3Hasher& h, const StableHash128& v) noexcept {
  h.UpdateU64(v.lo);
  h.UpdateU64(v.hi);
}

void HashLogic4(Blake3Hasher& h, const Logic4& val) noexcept {
  h.UpdateU32(val.Width());
  HashBool(h, val.IsSigned());
  const auto val_words = val.ValWords();
  const auto xz_words = val.XzWords();
  h.UpdateU64(static_cast<uint64_t>(val_words.size()));
  for (const uint32_t w : val_words) {
    h.UpdateU32(w);
  }
  h.UpdateU64(static_cast<uint64_t>(xz_words.size()));
  for (const uint32_t w : xz_words) {
    h.UpdateU32(w);
  }
}

void HashUnpackedDims(Blake3Hasher& h, std::span<const ResolvedUnpackedDim> dims) noexcept {
  h.UpdateU64(static_cast<uint64_t>(dims.size()));
  for (const ResolvedUnpackedDim& d : dims) {
    h.UpdateU8(static_cast<uint8_t>(d.kind));
    HashI32(h, d.left);
    HashI32(h, d.right);
    h.UpdateU32(d.count);
    h.UpdateLengthPrefixed(d.assoc_key_type);
  }
}

void HashPackedDims(Blake3Hasher& h, std::span<const std::pair<int32_t, int32_t>> dims) noexcept {
  h.UpdateU64(static_cast<uint64_t>(dims.size()));
  for (const auto& [hi, lo] : dims) {
    HashI32(h, hi);
    HashI32(h, lo);
  }
}

[[nodiscard]] bool IsSimpleIntegralKind(BaseTypeKind kind) noexcept {
  switch (kind) {
    case BaseTypeKind::kLogic:
    case BaseTypeKind::kBit:
    case BaseTypeKind::kInt:
    case BaseTypeKind::kInteger:
    case BaseTypeKind::kShortint:
    case BaseTypeKind::kLongint:
    case BaseTypeKind::kByte:
    case BaseTypeKind::kTime:
      return true;
    default:
      return false;
  }
}

void HashNormalizedPackedDims(Blake3Hasher& h, const ResolvedType& rt,
                              bool include_enum_as_integral) noexcept {
  // IEEE 1800-2023 §6.22.1(c): predefined simple integral vectors (`byte`, `shortint`, `int`,
  // `longint`, `integer`, `time`) match explicit `bit`/`logic` vectors with identical width,
  // signedness, 2-state/4-state, and `[msb:lsb]` bounds.
  const bool simple_integral =
      IsSimpleIntegralKind(rt.kind) || (include_enum_as_integral && rt.kind == BaseTypeKind::kEnum);
  if (simple_integral && rt.packed_dims.empty() && rt.width > 1u) {
    const std::pair<int32_t, int32_t> canonical_dim{rt.msb, rt.lsb};
    HashPackedDims(h, std::span<const std::pair<int32_t, int32_t>>(&canonical_dim, 1u));
    return;
  }
  HashPackedDims(h, rt.packed_dims);
}

void HashStructField(Blake3Hasher& h, const ResolvedStructField& sf, bool include_names) noexcept {
  if (include_names) {
    h.UpdateLengthPrefixed(sf.name);
  }
  h.UpdateU32(sf.lsb_offset);
  h.UpdateU32(sf.width);
  const auto flags = static_cast<uint8_t>((sf.is_signed ? 1u : 0u) | (sf.is_packed ? 2u : 0u) |
                                          (sf.four_state ? 4u : 0u) | (sf.is_real ? 8u : 0u) |
                                          (sf.is_shortreal ? 16u : 0u) | (sf.is_string ? 32u : 0u) |
                                          (sf.is_void ? 64u : 0u) | (sf.is_union ? 128u : 0u));
  h.UpdateU8(flags);
  h.UpdateU32(sf.tag_index);
  h.UpdateU32(sf.packed_elem_width);
  h.UpdateU64(sf.packed_elem_signed_mask);
  HashPackedDims(h, sf.packed_dims);
  HashUnpackedDims(h, sf.unpacked_dims);
  h.UpdateU64(static_cast<uint64_t>(sf.sub_fields.size()));
  for (const ResolvedStructField& sub : sf.sub_fields) {
    HashStructField(h, sub, include_names);
  }
}

[[nodiscard]] uint8_t StructuralKindTag(BaseTypeKind kind) noexcept {
  switch (kind) {
    case BaseTypeKind::kLogic:
    case BaseTypeKind::kBit:
    case BaseTypeKind::kInt:
    case BaseTypeKind::kInteger:
    case BaseTypeKind::kShortint:
    case BaseTypeKind::kLongint:
    case BaseTypeKind::kByte:
    case BaseTypeKind::kTime:
    case BaseTypeKind::kEnum:
      return 1u;  // integral bit-vector layout
    case BaseTypeKind::kReal:
      return 2u;
    case BaseTypeKind::kString:
      return 3u;
    case BaseTypeKind::kEvent:
      return 4u;
    case BaseTypeKind::kChandle:
      return 5u;
    case BaseTypeKind::kVoid:
      return 6u;
    case BaseTypeKind::kStructPacked:
      return 7u;
    case BaseTypeKind::kUnionPacked:
      return 8u;
    case BaseTypeKind::kUnionTagged:
      return 9u;
    case BaseTypeKind::kNamed:
      return 10u;
    case BaseTypeKind::kVirtualInterface:
      return 11u;
  }
  return 0u;
}

void HashAggregateRec(Blake3Hasher& h, const AggregateConstValue& val) noexcept {
  const auto kind = val.GetKind();
  h.UpdateU8(static_cast<uint8_t>(kind));
  switch (kind) {
    case AggregateConstValue::Kind::kLogic:
      if (const Logic4* lv = val.AsLogic(); lv != nullptr) {
        HashLogic4(h, *lv);
      }
      break;
    case AggregateConstValue::Kind::kString:
      if (const std::string* s = val.AsString(); s != nullptr) {
        h.UpdateLengthPrefixed(*s);
      }
      break;
    case AggregateConstValue::Kind::kDouble:
      if (const double* d = val.AsDouble(); d != nullptr) {
        h.UpdateU64(std::bit_cast<uint64_t>(*d));
      }
      break;
    case AggregateConstValue::Kind::kUnbounded:
      break;
    case AggregateConstValue::Kind::kStruct:
      if (const StructValue* sv = val.AsStruct(); sv != nullptr) {
        h.UpdateLengthPrefixed(sv->type_name);
        h.UpdateU64(static_cast<uint64_t>(sv->fields.size()));
        for (const auto& [fname, fval] : sv->fields) {
          h.UpdateLengthPrefixed(fname);
          HashAggregateRec(h, fval);
        }
      }
      break;
    case AggregateConstValue::Kind::kUnion:
      if (const UnionValue* uv = val.AsUnion(); uv != nullptr) {
        h.UpdateLengthPrefixed(uv->type_name);
        h.UpdateLengthPrefixed(uv->active_field);
        HashAggregateRec(h, uv->value);
      }
      break;
    case AggregateConstValue::Kind::kArray:
      if (const ArrayValue* av = val.AsArray(); av != nullptr) {
        HashI32(h, av->left_bound);
        HashI32(h, av->right_bound);
        HashBool(h, av->is_queue);
        HashBool(h, av->is_dynamic);
        h.UpdateU64(static_cast<uint64_t>(av->elements.size()));
        for (const AggregateConstValue& elem : av->elements) {
          HashAggregateRec(h, elem);
        }
      }
      break;
    case AggregateConstValue::Kind::kAssoc:
      if (const AssocValue* mv = val.AsAssoc(); mv != nullptr) {
        h.UpdateLengthPrefixed(mv->key_type);
        h.UpdateU64(static_cast<uint64_t>(mv->entries.size()));
        for (const auto& [k, v] : mv->entries) {
          h.UpdateLengthPrefixed(k);
          HashAggregateRec(h, v);
        }
      }
      break;
  }
}

void HashAstDataTypeShape(Blake3Hasher& h, const syntax::DataType& dt) noexcept;

void HashAstRangeDim(Blake3Hasher& h, const syntax::RangeDim& d) noexcept {
  h.UpdateU8(static_cast<uint8_t>(d.kind));
  h.UpdateLengthPrefixed(d.assoc_key_type);
  HashBool(h, d.msb != nullptr);
  HashBool(h, d.lsb != nullptr);
}

void HashAstClassParamArgs(Blake3Hasher& h, std::span<const syntax::ClassParamArg> args) noexcept {
  h.UpdateU64(static_cast<uint64_t>(args.size()));
  for (const syntax::ClassParamArg& a : args) {
    h.UpdateLengthPrefixed(a.param_name);
    HashBool(h, a.is_type);
    HashBool(h, a.type_val != nullptr);
    if (a.type_val != nullptr) {
      HashAstDataTypeShape(h, *a.type_val);
    }
    HashBool(h, a.expr_val != nullptr);
  }
}

void HashAstDataTypeShape(Blake3Hasher& h, const syntax::DataType& dt) noexcept {
  h.UpdateU8(static_cast<uint8_t>(dt.kind));
  h.UpdateU8(static_cast<uint8_t>(dt.net_kind));
  const auto flags = static_cast<uint8_t>(
      (dt.is_packed ? 1u : 0u) | (dt.is_signed ? 2u : 0u) | (dt.explicit_unsigned ? 4u : 0u) |
      (dt.is_shortreal ? 8u : 0u) | (dt.is_realtime ? 16u : 0u) | (dt.is_type_op ? 32u : 0u));
  h.UpdateU8(flags);
  h.UpdateLengthPrefixed(dt.package_name);
  h.UpdateLengthPrefixed(dt.type_name);
  h.UpdateLengthPrefixed(dt.modport_name);
  h.UpdateU64(static_cast<uint64_t>(dt.scope_segments.size()));
  for (const syntax::ScopeSegment& seg : dt.scope_segments) {
    h.UpdateLengthPrefixed(seg.name);
    HashAstClassParamArgs(h, seg.param_args);
  }
  HashAstClassParamArgs(h, dt.class_param_args);
  h.UpdateU64(static_cast<uint64_t>(dt.packed_dims.size()));
  for (const syntax::RangeDim& d : dt.packed_dims) {
    HashAstRangeDim(h, d);
  }
}

void HashClassDeclRec(Blake3Hasher& h, const ClassDecl& cls,
                      std::string_view declaring_scope) noexcept {
  h.UpdateLengthPrefixed(declaring_scope);
  h.UpdateLengthPrefixed(cls.name);
  h.UpdateLengthPrefixed(cls.base_name);
  HashAstClassParamArgs(h, cls.base_param_args);
  const auto flags = static_cast<uint8_t>(
      (cls.is_virtual ? 1u : 0u) | (cls.is_interface_class ? 2u : 0u) |
      (cls.override_specs.is_initial ? 4u : 0u) | (cls.override_specs.is_extends ? 8u : 0u) |
      (cls.override_specs.is_final ? 16u : 0u));
  h.UpdateU8(flags);

  h.UpdateU64(static_cast<uint64_t>(cls.extra_bases.size()));
  for (const syntax::ClassBaseRef& b : cls.extra_bases) {
    h.UpdateLengthPrefixed(b.name);
    HashAstClassParamArgs(h, b.param_args);
  }
  h.UpdateU64(static_cast<uint64_t>(cls.implements_list.size()));
  for (const syntax::ClassBaseRef& impl : cls.implements_list) {
    h.UpdateLengthPrefixed(impl.name);
    HashAstClassParamArgs(h, impl.param_args);
  }

  auto hash_params = [&](std::span<const syntax::ParamDecl> params) {
    h.UpdateU64(static_cast<uint64_t>(params.size()));
    for (const syntax::ParamDecl& p : params) {
      const auto pflags =
          static_cast<uint8_t>((p.is_localparam ? 1u : 0u) | (p.is_type_param ? 2u : 0u) |
                               (p.has_default_type ? 4u : 0u));
      h.UpdateU8(pflags);
      h.UpdateU8(static_cast<uint8_t>(p.type_restriction));
      h.UpdateLengthPrefixed(p.name);
      HashAstDataTypeShape(h, p.type);
    }
  };
  hash_params(cls.params);
  hash_params(cls.local_params);

  h.UpdateU64(static_cast<uint64_t>(cls.typedefs.size()));
  for (const syntax::TypedefDecl& td : cls.typedefs) {
    h.UpdateLengthPrefixed(td.name);
    HashAstDataTypeShape(h, td.type);
  }

  h.UpdateU64(static_cast<uint64_t>(cls.fields.size()));
  for (const syntax::VarDecl& f : cls.fields) {
    h.UpdateLengthPrefixed(f.name);
    const auto fflags = static_cast<uint8_t>((f.is_static ? 1u : 0u) | (f.is_const ? 2u : 0u) |
                                             (f.is_local ? 4u : 0u) | (f.is_protected ? 8u : 0u) |
                                             (f.is_localparam ? 16u : 0u));
    h.UpdateU8(fflags);
    h.UpdateU8(static_cast<uint8_t>(f.rand_qual));
    HashAstDataTypeShape(h, f.type);
    h.UpdateU64(static_cast<uint64_t>(f.unpacked_dims.size()));
    for (const syntax::RangeDim& ud : f.unpacked_dims) {
      HashAstRangeDim(h, ud);
    }
  }

  h.UpdateU64(static_cast<uint64_t>(cls.methods.size()));
  for (const SubprogramDecl& m : cls.methods) {
    h.UpdateLengthPrefixed(m.name);
    const uint32_t mflags = (m.is_task ? 1u : 0u) | (m.is_virtual ? 2u : 0u) |
                            (m.is_static ? 4u : 0u) | (m.is_extern ? 8u : 0u) |
                            (m.is_pure ? 16u : 0u) | (m.is_local ? 32u : 0u) |
                            (m.is_protected ? 64u : 0u);
    h.UpdateU32(mflags);
    HashAstDataTypeShape(h, m.return_type);
    h.UpdateU64(static_cast<uint64_t>(m.args.size()));
    for (const syntax::SubprogramArg& arg : m.args) {
      h.UpdateU8(static_cast<uint8_t>(arg.dir));
      HashBool(h, arg.is_const);
      h.UpdateLengthPrefixed(arg.name);
      HashAstDataTypeShape(h, arg.type);
    }
  }

  h.UpdateU64(static_cast<uint64_t>(cls.nested_classes.size()));
  for (const ClassDecl& nested : cls.nested_classes) {
    HashClassDeclRec(h, nested, cls.name);
  }
}

}  // namespace

bool IsNominalType(const ResolvedType& rt) noexcept {
  if (rt.is_user_nettype) {
    return true;
  }
  switch (rt.kind) {
    case BaseTypeKind::kEnum:
    case BaseTypeKind::kStructPacked:
    case BaseTypeKind::kUnionPacked:
    case BaseTypeKind::kUnionTagged:
    case BaseTypeKind::kNamed:
    case BaseTypeKind::kVirtualInterface:
      return true;
    default:
      return false;
  }
}

StableHash128 ComputeAggregateConstHash128(const AggregateConstValue& val) noexcept {
  Blake3Hasher h = Blake3Hasher::WithDomain(kAggConstDomain);
  HashAggregateRec(h, val);
  return h.Finalize128();
}

TypeGUID ComputeTypeGUID(const ResolvedType& rt, std::string_view canonical_scope) noexcept {
  Blake3Hasher h = Blake3Hasher::WithDomain(kTypeGuidDomain);
  const bool nominal = IsNominalType(rt);
  HashBool(h, nominal);

  if (nominal) {
    h.UpdateU8(static_cast<uint8_t>(rt.kind));
    h.UpdateLengthPrefixed(canonical_scope);
    h.UpdateLengthPrefixed(rt.type_name);
    h.UpdateLengthPrefixed(rt.modport_name);
    HashBool(h, rt.is_user_nettype);
    if (rt.is_user_nettype) {
      h.UpdateLengthPrefixed(rt.user_nettype_name);
      h.UpdateLengthPrefixed(rt.nettype_resolve_pkg);
      h.UpdateLengthPrefixed(rt.nettype_resolve_fn);
    }
  } else {
    // Structural types per IEEE 1800-2023 §6.22.1 ignore typedef names and declaring scope.
    h.UpdateU8(StructuralKindTag(rt.kind));
  }

  h.UpdateU32(rt.width);
  HashI32(h, rt.msb);
  HashI32(h, rt.lsb);
  const auto flags = static_cast<uint8_t>(
      (rt.is_signed ? 1u : 0u) | (rt.is_packed ? 2u : 0u) | (rt.four_state ? 4u : 0u) |
      (rt.is_shortreal ? 8u : 0u) | (rt.is_union ? 16u : 0u) | (rt.is_tagged_union ? 32u : 0u));
  h.UpdateU8(flags);
  h.UpdateU32(rt.tag_width);
  h.UpdateU32(rt.tag_lsb);
  h.UpdateU32(rt.packed_elem_width);
  h.UpdateU64(rt.packed_elem_signed_mask);
  HashNormalizedPackedDims(h, rt, /*include_enum_as_integral=*/false);
  HashUnpackedDims(h, rt.unpacked_dims);

  h.UpdateU64(static_cast<uint64_t>(rt.struct_fields.size()));
  for (const ResolvedStructField& sf : rt.struct_fields) {
    HashStructField(h, sf, /*include_names=*/true);
  }

  h.UpdateU64(static_cast<uint64_t>(rt.enum_members.size()));
  for (const auto& [ename, eval] : rt.enum_members) {
    h.UpdateLengthPrefixed(ename);
    HashLogic4(h, eval);
  }

  return h.Finalize128();
}

TypeGUID DerivePackedArrayTypeGUID(const ResolvedType& rt, const TypeGUID& base_guid,
                                   std::span<const std::pair<int32_t, int32_t>> added_packed_dims,
                                   bool base_was_nominal) noexcept {
  if (!base_was_nominal || base_guid.IsZero() || added_packed_dims.empty()) {
    return ComputeTypeGUID(rt);
  }
  TypeGUID cur = base_guid;
  for (size_t i = added_packed_dims.size(); i > 0u; --i) {
    Blake3Hasher h = Blake3Hasher::WithDomain(kPackedArrayTypeGuidDomain);
    HashStable128(h, cur);
    HashI32(h, added_packed_dims[i - 1u].first);
    HashI32(h, added_packed_dims[i - 1u].second);
    HashBool(h, (i == 1u) ? rt.is_signed : false);
    cur = h.Finalize128();
  }
  return cur;
}

TypeGUID DeriveUnpackedArrayTypeGUID(
    const ResolvedType& rt, const TypeGUID& base_guid,
    std::span<const ResolvedUnpackedDim> added_unpacked_dims) noexcept {
  if (!IsNominalType(rt) || base_guid.IsZero() || added_unpacked_dims.empty()) {
    return ComputeTypeGUID(rt);
  }
  TypeGUID cur = base_guid;
  for (size_t i = added_unpacked_dims.size(); i > 0u; --i) {
    const ResolvedUnpackedDim& d = added_unpacked_dims[i - 1u];
    Blake3Hasher h = Blake3Hasher::WithDomain(kUnpackedArrayTypeGuidDomain);
    HashStable128(h, cur);
    h.UpdateU8(static_cast<uint8_t>(d.kind));
    HashI32(h, d.left);
    HashI32(h, d.right);
    h.UpdateU32(d.count);
    h.UpdateLengthPrefixed(d.assoc_key_type);
    cur = h.Finalize128();
  }
  return cur;
}

TypeGUID ComputeStructuralTypeGUID(const ResolvedType& rt) noexcept {
  Blake3Hasher h = Blake3Hasher::WithDomain(kStructuralTypeGuidDomain);
  h.UpdateU8(StructuralKindTag(rt.kind));
  h.UpdateU32(rt.width);
  HashI32(h, rt.msb);
  HashI32(h, rt.lsb);
  const auto flags = static_cast<uint8_t>(
      (rt.is_signed ? 1u : 0u) | (rt.is_packed ? 2u : 0u) | (rt.four_state ? 4u : 0u) |
      (rt.is_shortreal ? 8u : 0u) | (rt.is_union ? 16u : 0u) | (rt.is_tagged_union ? 32u : 0u));
  h.UpdateU8(flags);
  h.UpdateU32(rt.tag_width);
  h.UpdateU32(rt.tag_lsb);
  h.UpdateU32(rt.packed_elem_width);
  h.UpdateU64(rt.packed_elem_signed_mask);
  HashNormalizedPackedDims(h, rt, /*include_enum_as_integral=*/true);
  HashUnpackedDims(h, rt.unpacked_dims);

  h.UpdateU64(static_cast<uint64_t>(rt.struct_fields.size()));
  for (const ResolvedStructField& sf : rt.struct_fields) {
    HashStructField(h, sf, /*include_names=*/false);
  }

  return h.Finalize128();
}

TypeGUID ComputeSignalTypeGUID(const ElaboratedSignal& sig,
                               std::string_view canonical_scope) noexcept {
  Blake3Hasher h = Blake3Hasher::WithDomain(kSignalTypeGuidDomain);
  h.UpdateU8(static_cast<uint8_t>(sig.port_dir));
  HashBool(h, sig.is_static);
  HashBool(h, sig.is_untyped);
  const TypeGUID tguid = (!sig.type.type_guid.IsZero() && canonical_scope.empty())
                             ? sig.type.type_guid
                             : ComputeTypeGUID(sig.type, canonical_scope);
  HashStable128(h, tguid);
  HashUnpackedDims(h, sig.unpacked_dims);
  return h.Finalize128();
}

TypeGUID ComputeClassGUID(const ClassSpecialization& spec,
                          std::string_view declaring_scope) noexcept {
  Blake3Hasher h = Blake3Hasher::WithDomain(kClassGuidDomain);
  h.UpdateLengthPrefixed(declaring_scope);
  h.UpdateLengthPrefixed(spec.base_class_name);
  h.UpdateU64(static_cast<uint64_t>(spec.args.size()));
  for (const ClassSpecArg& arg : spec.args) {
    h.UpdateLengthPrefixed(arg.param_name);
    const auto aflags = static_cast<uint8_t>((arg.is_type ? 1u : 0u) | (arg.is_string ? 2u : 0u) |
                                             (arg.is_aggregate ? 4u : 0u));
    h.UpdateU8(aflags);
    if (arg.is_type) {
      const TypeGUID tguid =
          !arg.type_val.type_guid.IsZero() ? arg.type_val.type_guid : ComputeTypeGUID(arg.type_val);
      HashStable128(h, tguid);
    } else if (arg.is_string) {
      h.UpdateLengthPrefixed(arg.string_val);
    } else if (arg.is_aggregate) {
      if (arg.aggregate_val != nullptr) {
        HashStable128(h, ComputeAggregateConstHash128(*arg.aggregate_val));
      } else {
        HashStable128(h, StableHash128{});
      }
    } else {
      HashLogic4(h, arg.value_val);
    }
  }
  return h.Finalize128();
}

TypeGUID ComputeClassDeclGUID(const ClassDecl& cls, std::string_view declaring_scope) noexcept {
  Blake3Hasher h = Blake3Hasher::WithDomain(kClassDeclGuidDomain);
  HashClassDeclRec(h, cls, declaring_scope);
  return h.Finalize128();
}

}  // namespace sv::sema
