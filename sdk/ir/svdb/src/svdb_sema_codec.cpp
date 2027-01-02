/// @file
/// @brief Strict bounds/enum/EOF-checked binary codec for `.svdb` v3 `SectionKind::kSemaPartition`.

#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "sv/base/error.hpp"
#include "sv/base/format.hpp"
#include "sv/base/hash.hpp"
#include "sv/base/logic4.hpp"
#include "sv/db/sema_cas.hpp"
#include "sv/db/svdb.hpp"
#include "sv/sema/elab.hpp"
#include "sv/sema/elab_const_value.hpp"
#include "sv/sema/sema_partition.hpp"
#include "svdb_internal.hpp"

namespace sv::db {

namespace {

constexpr uint32_t kSemaBlobMagic = 0x53454d41u;  // "SEMA"
constexpr uint32_t kSemaBlobVersion = 1u;
constexpr uint32_t kMaxCodecDepth = 64u;

[[nodiscard]] Status CheckU32Count(size_t count, std::string_view what) {
  if (count > std::numeric_limits<uint32_t>::max()) {
    return std::unexpected(
        Error::Make(ErrorCode::kResourceLimit,
                    sv::Format(".svdb sema_partition {} count exceeds 32-bit limit", what)));
  }
  return OkStatus();
}

class SemaWriter {
 public:
  void Reserve(size_t n) { buf_.reserve(n); }
  void U8(uint8_t v) { buf_.push_back(v); }
  void Bool(bool v) { U8(v ? 1u : 0u); }

  void U32(uint32_t v) {
    for (uint32_t i = 0; i < 4u; ++i) {
      buf_.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xffu));
    }
  }
  void I32(int32_t v) { U32(static_cast<uint32_t>(v)); }

  void U64(uint64_t v) {
    for (uint32_t i = 0; i < 8u; ++i) {
      buf_.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xffu));
    }
  }
  void I64(int64_t v) { U64(static_cast<uint64_t>(v)); }
  void F64(double v) { U64(std::bit_cast<uint64_t>(v)); }

  void Bytes(std::span<const uint8_t> data) { buf_.insert(buf_.end(), data.begin(), data.end()); }

  void Hash128(const StableHash128& h) {
    U64(h.lo);
    U64(h.hi);
  }
  void Hash256(const Digest256& d) { Bytes(d.bytes); }

  Status Str(std::string_view s) {
    SV_RETURN_IF_ERROR(CheckU32Count(s.size(), "string"));
    U32(static_cast<uint32_t>(s.size()));
    if (!s.empty()) {
      const auto* ptr = reinterpret_cast<const uint8_t*>(s.data());
      buf_.insert(buf_.end(), ptr, ptr + s.size());
    }
    return OkStatus();
  }

  Status StrVec(const std::vector<std::string>& items) {
    SV_RETURN_IF_ERROR(CheckU32Count(items.size(), "string vector"));
    U32(static_cast<uint32_t>(items.size()));
    for (const std::string& s : items) {
      SV_RETURN_IF_ERROR(Str(s));
    }
    return OkStatus();
  }

  Status U32Vec(const std::vector<uint32_t>& items) {
    SV_RETURN_IF_ERROR(CheckU32Count(items.size(), "u32 vector"));
    U32(static_cast<uint32_t>(items.size()));
    for (const uint32_t v : items) {
      U32(v);
    }
    return OkStatus();
  }

  void Loc(const SourceLoc& loc) {
    U32(loc.file);
    U32(loc.line);
    U32(loc.column);
    U32(loc.expansion_file);
    U32(loc.expansion_line);
  }

  void OptTimescale(const std::optional<syntax::Timescale>& ts) {
    Bool(ts.has_value());
    if (ts.has_value()) {
      I32(ts->unit_exp);
      I32(ts->precision_exp);
    }
  }

  void Logic(const Logic4& lv) {
    const uint32_t width = lv.Width();
    const auto vw = lv.ValWords();
    const auto xw = lv.XzWords();
    U32(width);
    Bool(lv.IsSigned());
    const auto wc = static_cast<uint32_t>(vw.size());
    U32(wc);
    for (uint32_t i = 0; i < wc; ++i) {
      U32(vw[i]);
    }
    for (uint32_t i = 0; i < wc; ++i) {
      U32(i < xw.size() ? xw[i] : 0u);
    }
  }

  Status ConstVal(const sema::ConstValue& cv) {
    U8(static_cast<uint8_t>(cv.index()));
    return std::visit(
        [&]<typename T>(const T& val) -> Status {
          if constexpr (std::is_same_v<T, Logic4>) {
            Logic(val);
            return OkStatus();
          } else if constexpr (std::is_same_v<T, std::string>) {
            return Str(val);
          } else if constexpr (std::is_same_v<T, double>) {
            F64(val);
            return OkStatus();
          } else {
            return OkStatus();
          }
        },
        cv);
  }

  Status AggVal(const sema::AggregateConstValue& val, uint32_t depth = 0u) {
    if (depth > kMaxCodecDepth) {
      return std::unexpected(
          Error::Make(ErrorCode::kResourceLimit, "aggregate constant exceeds max codec depth"));
    }
    const auto kind = val.GetKind();
    U8(static_cast<uint8_t>(kind));
    switch (kind) {
      case sema::AggregateConstValue::Kind::kLogic:
        Logic(val.AsLogic() != nullptr ? *val.AsLogic() : Logic4::Zero(1, false));
        return OkStatus();
      case sema::AggregateConstValue::Kind::kString:
        return Str(val.AsString() != nullptr ? std::string_view(*val.AsString())
                                             : std::string_view{});
      case sema::AggregateConstValue::Kind::kDouble:
        F64(val.AsDouble() != nullptr ? *val.AsDouble() : 0.0);
        return OkStatus();
      case sema::AggregateConstValue::Kind::kUnbounded:
        return OkStatus();
      case sema::AggregateConstValue::Kind::kStruct: {
        const auto* sv = val.AsStruct();
        if (sv == nullptr) {
          SV_RETURN_IF_ERROR(Str({}));
          U32(0u);
          return OkStatus();
        }
        SV_RETURN_IF_ERROR(Str(sv->type_name));
        SV_RETURN_IF_ERROR(CheckU32Count(sv->fields.size(), "struct fields"));
        U32(static_cast<uint32_t>(sv->fields.size()));
        for (const auto& [fn, fv] : sv->fields) {
          SV_RETURN_IF_ERROR(Str(fn));
          SV_RETURN_IF_ERROR(AggVal(fv, depth + 1u));
        }
        return OkStatus();
      }
      case sema::AggregateConstValue::Kind::kUnion: {
        const auto* uv = val.AsUnion();
        if (uv == nullptr) {
          SV_RETURN_IF_ERROR(Str({}));
          SV_RETURN_IF_ERROR(Str({}));
          return AggVal(sema::AggregateConstValue{}, depth + 1u);
        }
        SV_RETURN_IF_ERROR(Str(uv->type_name));
        SV_RETURN_IF_ERROR(Str(uv->active_field));
        return AggVal(uv->value, depth + 1u);
      }
      case sema::AggregateConstValue::Kind::kArray: {
        const auto* av = val.AsArray();
        if (av == nullptr) {
          I32(0);
          I32(-1);
          Bool(false);
          Bool(false);
          U32(0u);
          return OkStatus();
        }
        I32(av->left_bound);
        I32(av->right_bound);
        Bool(av->is_queue);
        Bool(av->is_dynamic);
        SV_RETURN_IF_ERROR(CheckU32Count(av->elements.size(), "array elements"));
        U32(static_cast<uint32_t>(av->elements.size()));
        for (const auto& elem : av->elements) {
          SV_RETURN_IF_ERROR(AggVal(elem, depth + 1u));
        }
        return OkStatus();
      }
      case sema::AggregateConstValue::Kind::kAssoc: {
        const auto* mv = val.AsAssoc();
        if (mv == nullptr) {
          SV_RETURN_IF_ERROR(Str({}));
          U32(0u);
          return OkStatus();
        }
        SV_RETURN_IF_ERROR(Str(mv->key_type));
        SV_RETURN_IF_ERROR(CheckU32Count(mv->entries.size(), "assoc entries"));
        U32(static_cast<uint32_t>(mv->entries.size()));
        for (const auto& [k, v] : mv->entries) {
          SV_RETURN_IF_ERROR(Str(k));
          SV_RETURN_IF_ERROR(AggVal(v, depth + 1u));
        }
        return OkStatus();
      }
    }
    return OkStatus();
  }

  Status UnpackedDims(const std::vector<sema::ResolvedUnpackedDim>& dims) {
    SV_RETURN_IF_ERROR(CheckU32Count(dims.size(), "unpacked_dims"));
    U32(static_cast<uint32_t>(dims.size()));
    for (const auto& d : dims) {
      U8(static_cast<uint8_t>(d.kind));
      I32(d.left);
      I32(d.right);
      U32(d.count);
      SV_RETURN_IF_ERROR(Str(d.assoc_key_type));
    }
    return OkStatus();
  }

  Status PackedDims(const std::vector<std::pair<int32_t, int32_t>>& dims) {
    SV_RETURN_IF_ERROR(CheckU32Count(dims.size(), "packed_dims"));
    U32(static_cast<uint32_t>(dims.size()));
    for (const auto& [hi, lo] : dims) {
      I32(hi);
      I32(lo);
    }
    return OkStatus();
  }

  Status StructField(const sema::ResolvedStructField& sf, uint32_t depth = 0u) {
    if (depth > kMaxCodecDepth) {
      return std::unexpected(
          Error::Make(ErrorCode::kResourceLimit, "struct field nesting exceeds max codec depth"));
    }
    SV_RETURN_IF_ERROR(Str(sf.name));
    U32(sf.lsb_offset);
    U32(sf.width);
    const auto flags = static_cast<uint8_t>(
        (sf.is_signed ? 1u : 0u) | (sf.is_packed ? 2u : 0u) | (sf.four_state ? 4u : 0u) |
        (sf.is_real ? 8u : 0u) | (sf.is_shortreal ? 16u : 0u) | (sf.is_string ? 32u : 0u) |
        (sf.is_void ? 64u : 0u) | (sf.is_union ? 128u : 0u));
    U8(flags);
    U32(sf.tag_index);
    U32(sf.packed_elem_width);
    U64(sf.packed_elem_signed_mask);
    SV_RETURN_IF_ERROR(PackedDims(sf.packed_dims));
    SV_RETURN_IF_ERROR(UnpackedDims(sf.unpacked_dims));
    SV_RETURN_IF_ERROR(CheckU32Count(sf.sub_fields.size(), "sub_fields"));
    U32(static_cast<uint32_t>(sf.sub_fields.size()));
    for (const auto& sub : sf.sub_fields) {
      SV_RETURN_IF_ERROR(StructField(sub, depth + 1u));
    }
    return OkStatus();
  }

  Status ResType(const sema::ResolvedType& rt) {
    U8(static_cast<uint8_t>(rt.kind));
    U8(static_cast<uint8_t>(rt.net_kind));
    U8(static_cast<uint8_t>(rt.drive_strength.strength0));
    U8(static_cast<uint8_t>(rt.drive_strength.strength1));
    U8(static_cast<uint8_t>(rt.charge_strength));
    U32(rt.width);
    I32(rt.msb);
    I32(rt.lsb);
    const auto flags = static_cast<uint8_t>(
        (rt.is_signed ? 1u : 0u) | (rt.is_packed ? 2u : 0u) | (rt.four_state ? 4u : 0u) |
        (rt.is_shortreal ? 8u : 0u) | (rt.is_user_nettype ? 16u : 0u) | (rt.is_union ? 32u : 0u) |
        (rt.is_tagged_union ? 64u : 0u));
    U8(flags);
    SV_RETURN_IF_ERROR(Str(rt.user_nettype_name));
    SV_RETURN_IF_ERROR(Str(rt.nettype_resolve_fn));
    SV_RETURN_IF_ERROR(Str(rt.nettype_resolve_pkg));
    U32(rt.tag_width);
    U32(rt.tag_lsb);
    U32(rt.packed_elem_width);
    U64(rt.packed_elem_signed_mask);
    SV_RETURN_IF_ERROR(PackedDims(rt.packed_dims));
    SV_RETURN_IF_ERROR(Str(rt.type_name));
    SV_RETURN_IF_ERROR(Str(rt.modport_name));
    SV_RETURN_IF_ERROR(CheckU32Count(rt.struct_fields.size(), "struct_fields"));
    U32(static_cast<uint32_t>(rt.struct_fields.size()));
    for (const auto& sf : rt.struct_fields) {
      SV_RETURN_IF_ERROR(StructField(sf));
    }
    SV_RETURN_IF_ERROR(CheckU32Count(rt.enum_members.size(), "enum_members"));
    U32(static_cast<uint32_t>(rt.enum_members.size()));
    for (const auto& [en, ev] : rt.enum_members) {
      SV_RETURN_IF_ERROR(Str(en));
      Logic(ev);
    }
    SV_RETURN_IF_ERROR(UnpackedDims(rt.unpacked_dims));
    Hash128(rt.type_guid);
    return OkStatus();
  }

  Status NamedConstVec(const std::vector<sema::PersistedNamedConst>& v) {
    SV_RETURN_IF_ERROR(CheckU32Count(v.size(), "named_consts"));
    U32(static_cast<uint32_t>(v.size()));
    for (const auto& item : v) {
      U32(item.name_id);
      SV_RETURN_IF_ERROR(ConstVal(item.value));
    }
    return OkStatus();
  }

  Status NamedArrayConstVec(const std::vector<sema::PersistedNamedArrayConst>& v) {
    SV_RETURN_IF_ERROR(CheckU32Count(v.size(), "named_array_consts"));
    U32(static_cast<uint32_t>(v.size()));
    for (const auto& item : v) {
      U32(item.name_id);
      SV_RETURN_IF_ERROR(CheckU32Count(item.elements.size(), "array_const elements"));
      U32(static_cast<uint32_t>(item.elements.size()));
      for (const auto& el : item.elements) {
        SV_RETURN_IF_ERROR(ConstVal(el));
      }
    }
    return OkStatus();
  }

  Status NamedAggConstVec(const std::vector<sema::PersistedNamedAggregateConst>& v) {
    SV_RETURN_IF_ERROR(CheckU32Count(v.size(), "named_agg_consts"));
    U32(static_cast<uint32_t>(v.size()));
    for (const auto& item : v) {
      U32(item.name_id);
      SV_RETURN_IF_ERROR(AggVal(item.value));
    }
    return OkStatus();
  }

  Status NamedTypeVec(const std::vector<sema::PersistedNamedType>& v) {
    SV_RETURN_IF_ERROR(CheckU32Count(v.size(), "named_types"));
    U32(static_cast<uint32_t>(v.size()));
    for (const auto& item : v) {
      U32(item.name_id);
      U32(item.type_idx);
    }
    return OkStatus();
  }

  Status NamedEnumVec(const std::vector<sema::PersistedNamedEnum>& v) {
    SV_RETURN_IF_ERROR(CheckU32Count(v.size(), "named_enums"));
    U32(static_cast<uint32_t>(v.size()));
    for (const auto& item : v) {
      U32(item.name_id);
      Logic(item.value);
    }
    return OkStatus();
  }

  Status Signal(const sema::PersistedSignal& sig) {
    U32(sig.name_id);
    U8(static_cast<uint8_t>(sig.port_dir));
    U32(sig.type_idx);
    SV_RETURN_IF_ERROR(UnpackedDims(sig.unpacked_dims));
    Bool(sig.is_static);
    Bool(sig.is_untyped);
    U32(sig.gen_ctx_idx);
    Loc(sig.loc);
    return OkStatus();
  }

  Status ItemPath(const sema::AstItemPath& p) {
    SV_RETURN_IF_ERROR(CheckU32Count(p.steps.size(), "ast_path steps"));
    U32(static_cast<uint32_t>(p.steps.size()));
    for (const sema::AstPathStep& s : p.steps) {
      U8(static_cast<uint8_t>(s.kind));
      U32(s.index);
    }
    return OkStatus();
  }

  Status ItemPathVec(const std::vector<sema::AstItemPath>& v) {
    SV_RETURN_IF_ERROR(CheckU32Count(v.size(), "ast_path_vec"));
    U32(static_cast<uint32_t>(v.size()));
    for (const sema::AstItemPath& p : v) {
      SV_RETURN_IF_ERROR(ItemPath(p));
    }
    return OkStatus();
  }

  [[nodiscard]] std::vector<uint8_t>& Data() noexcept { return buf_; }

 private:
  std::vector<uint8_t> buf_;
};

class SemaReader {
 public:
  explicit SemaReader(std::span<const uint8_t> data) noexcept : data_(data) {}

  [[nodiscard]] size_t Remaining() const noexcept { return data_.size() - pos_; }

  [[nodiscard]] Status CheckCount(uint32_t count, size_t min_elem_bytes,
                                  std::string_view what) const {
    if (min_elem_bytes == 0u) {
      return OkStatus();
    }
    if (static_cast<size_t>(count) > Remaining() / min_elem_bytes) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, sv::Format(".svdb sema_partition truncated {} count ({})", what, count)));
    }
    return OkStatus();
  }

  [[nodiscard]] Result<uint8_t> U8() {
    if (Remaining() < 1u) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "truncated .svdb sema_partition stream (u8)"));
    }
    return data_[pos_++];
  }

  [[nodiscard]] Result<bool> Bool() {
    SV_ASSIGN_OR_RETURN(const uint8_t b, U8());
    if (b > 1u) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb sema_partition bool ({})", b)));
    }
    return b == 1u;
  }

  [[nodiscard]] Result<uint32_t> U32() {
    if (Remaining() < 4u) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "truncated .svdb sema_partition stream (u32)"));
    }
    uint32_t v = 0;
    for (uint32_t i = 0; i < 4u; ++i) {
      v |= static_cast<uint32_t>(data_[pos_++]) << (i * 8u);
    }
    return v;
  }

  [[nodiscard]] Result<int32_t> I32() {
    SV_ASSIGN_OR_RETURN(const uint32_t raw, U32());
    return static_cast<int32_t>(raw);
  }

  [[nodiscard]] Result<uint64_t> U64() {
    if (Remaining() < 8u) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "truncated .svdb sema_partition stream (u64)"));
    }
    uint64_t v = 0;
    for (uint32_t i = 0; i < 8u; ++i) {
      v |= static_cast<uint64_t>(data_[pos_++]) << (i * 8u);
    }
    return v;
  }

  [[nodiscard]] Result<int64_t> I64() {
    SV_ASSIGN_OR_RETURN(const uint64_t raw, U64());
    return static_cast<int64_t>(raw);
  }

  [[nodiscard]] Result<double> F64() {
    SV_ASSIGN_OR_RETURN(const uint64_t raw, U64());
    return std::bit_cast<double>(raw);
  }

  [[nodiscard]] Result<StableHash128> Hash128() {
    StableHash128 h{};
    SV_ASSIGN_OR_RETURN(h.lo, U64());
    SV_ASSIGN_OR_RETURN(h.hi, U64());
    return h;
  }

  [[nodiscard]] Result<Digest256> Hash256() {
    if (Remaining() < 32u) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "truncated .svdb sema_partition Digest256"));
    }
    Digest256 d{};
    for (size_t i = 0; i < 32u; ++i) {
      d.bytes[i] = data_[pos_++];
    }
    return d;
  }

  [[nodiscard]] Result<std::string> Str() {
    SV_ASSIGN_OR_RETURN(const uint32_t n, U32());
    if (static_cast<size_t>(n) > Remaining()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "truncated .svdb sema_partition stream (str)"));
    }
    if (n == 0u) {
      return std::string{};
    }
    std::string out(reinterpret_cast<const char*>(data_.data() + pos_), n);
    pos_ += n;
    return out;
  }

  [[nodiscard]] Result<std::vector<std::string>> StrVec() {
    SV_ASSIGN_OR_RETURN(const uint32_t count, U32());
    SV_RETURN_IF_ERROR(CheckCount(count, 4u, "string list"));
    std::vector<std::string> out;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      SV_ASSIGN_OR_RETURN(std::string s, Str());
      out.push_back(std::move(s));
    }
    return out;
  }

  [[nodiscard]] Result<std::vector<uint32_t>> U32Vec() {
    SV_ASSIGN_OR_RETURN(const uint32_t count, U32());
    SV_RETURN_IF_ERROR(CheckCount(count, 4u, "u32 list"));
    std::vector<uint32_t> out;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      SV_ASSIGN_OR_RETURN(const uint32_t v, U32());
      out.push_back(v);
    }
    return out;
  }

  [[nodiscard]] Result<SourceLoc> Loc() {
    SourceLoc loc;
    SV_ASSIGN_OR_RETURN(loc.file, U32());
    SV_ASSIGN_OR_RETURN(loc.line, U32());
    SV_ASSIGN_OR_RETURN(loc.column, U32());
    SV_ASSIGN_OR_RETURN(loc.expansion_file, U32());
    SV_ASSIGN_OR_RETURN(loc.expansion_line, U32());
    return loc;
  }

  [[nodiscard]] Result<std::optional<syntax::Timescale>> OptTimescale() {
    SV_ASSIGN_OR_RETURN(const bool has, Bool());
    if (!has) {
      return std::optional<syntax::Timescale>{std::nullopt};
    }
    syntax::Timescale ts{};
    SV_ASSIGN_OR_RETURN(ts.unit_exp, I32());
    SV_ASSIGN_OR_RETURN(ts.precision_exp, I32());
    return std::optional<syntax::Timescale>{ts};
  }

  [[nodiscard]] Result<Logic4> Logic() {
    SV_ASSIGN_OR_RETURN(const uint32_t width, U32());
    SV_ASSIGN_OR_RETURN(const bool is_signed, Bool());
    SV_ASSIGN_OR_RETURN(const uint32_t wc, U32());
    if (width == 0u || static_cast<size_t>(wc) != WordCount(width)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "invalid .svdb sema_partition Logic4 width/word_count"));
    }
    SV_RETURN_IF_ERROR(CheckCount(wc, 8u, "Logic4 words"));
    std::vector<uint32_t> vw;
    std::vector<uint32_t> xw;
    vw.reserve(wc);
    xw.reserve(wc);
    for (uint32_t i = 0; i < wc; ++i) {
      SV_ASSIGN_OR_RETURN(const uint32_t w, U32());
      vw.push_back(w);
    }
    for (uint32_t i = 0; i < wc; ++i) {
      SV_ASSIGN_OR_RETURN(const uint32_t w, U32());
      xw.push_back(w);
    }
    return Logic4::FromPlanes(width, is_signed, std::move(vw), std::move(xw));
  }

  [[nodiscard]] Result<sema::ConstValue> ConstVal() {
    SV_ASSIGN_OR_RETURN(const uint8_t tag, U8());
    switch (tag) {
      case 0u: {
        SV_ASSIGN_OR_RETURN(Logic4 lv, Logic());
        return sema::ConstValue{std::move(lv)};
      }
      case 1u: {
        SV_ASSIGN_OR_RETURN(std::string s, Str());
        return sema::ConstValue{std::move(s)};
      }
      case 2u: {
        SV_ASSIGN_OR_RETURN(const double d, F64());
        return sema::ConstValue{d};
      }
      case 3u:
        return sema::ConstValue{sema::UnboundedConst{}};
      default:
        return std::unexpected(Error::Make(
            ErrorCode::kIo, sv::Format("invalid .svdb sema_partition ConstValue tag ({})", tag)));
    }
  }

  [[nodiscard]] Result<sema::AggregateConstValue> AggVal(uint32_t depth = 0u) {
    if (depth > kMaxCodecDepth) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, ".svdb sema_partition aggregate nesting exceeds limit"));
    }
    SV_ASSIGN_OR_RETURN(const uint8_t tag, U8());
    switch (tag) {
      case static_cast<uint8_t>(sema::AggregateConstValue::Kind::kLogic): {
        SV_ASSIGN_OR_RETURN(Logic4 lv, Logic());
        return sema::AggregateConstValue::MakeLogic(std::move(lv));
      }
      case static_cast<uint8_t>(sema::AggregateConstValue::Kind::kString): {
        SV_ASSIGN_OR_RETURN(std::string s, Str());
        return sema::AggregateConstValue::MakeString(std::move(s));
      }
      case static_cast<uint8_t>(sema::AggregateConstValue::Kind::kDouble): {
        SV_ASSIGN_OR_RETURN(const double d, F64());
        return sema::AggregateConstValue::MakeDouble(d);
      }
      case static_cast<uint8_t>(sema::AggregateConstValue::Kind::kUnbounded):
        return sema::AggregateConstValue::MakeUnbounded();
      case static_cast<uint8_t>(sema::AggregateConstValue::Kind::kStruct): {
        sema::StructValue sv;
        SV_ASSIGN_OR_RETURN(sv.type_name, Str());
        SV_ASSIGN_OR_RETURN(const uint32_t n, U32());
        SV_RETURN_IF_ERROR(CheckCount(n, 5u, "struct value fields"));
        sv.fields.reserve(n);
        for (uint32_t i = 0; i < n; ++i) {
          SV_ASSIGN_OR_RETURN(std::string fn, Str());
          SV_ASSIGN_OR_RETURN(sema::AggregateConstValue fv, AggVal(depth + 1u));
          sv.fields.emplace_back(std::move(fn), std::move(fv));
        }
        return sema::AggregateConstValue::MakeStruct(std::move(sv));
      }
      case static_cast<uint8_t>(sema::AggregateConstValue::Kind::kUnion): {
        sema::UnionValue uv;
        SV_ASSIGN_OR_RETURN(uv.type_name, Str());
        SV_ASSIGN_OR_RETURN(uv.active_field, Str());
        SV_ASSIGN_OR_RETURN(uv.value, AggVal(depth + 1u));
        return sema::AggregateConstValue::MakeUnion(std::move(uv));
      }
      case static_cast<uint8_t>(sema::AggregateConstValue::Kind::kArray): {
        sema::ArrayValue av;
        SV_ASSIGN_OR_RETURN(av.left_bound, I32());
        SV_ASSIGN_OR_RETURN(av.right_bound, I32());
        SV_ASSIGN_OR_RETURN(av.is_queue, Bool());
        SV_ASSIGN_OR_RETURN(av.is_dynamic, Bool());
        SV_ASSIGN_OR_RETURN(const uint32_t n, U32());
        SV_RETURN_IF_ERROR(CheckCount(n, 1u, "array value elements"));
        av.elements.reserve(n);
        for (uint32_t i = 0; i < n; ++i) {
          SV_ASSIGN_OR_RETURN(sema::AggregateConstValue el, AggVal(depth + 1u));
          av.elements.push_back(std::move(el));
        }
        return sema::AggregateConstValue::MakeArray(std::move(av));
      }
      case static_cast<uint8_t>(sema::AggregateConstValue::Kind::kAssoc): {
        sema::AssocValue mv;
        SV_ASSIGN_OR_RETURN(mv.key_type, Str());
        SV_ASSIGN_OR_RETURN(const uint32_t n, U32());
        SV_RETURN_IF_ERROR(CheckCount(n, 5u, "assoc value entries"));
        for (uint32_t i = 0; i < n; ++i) {
          SV_ASSIGN_OR_RETURN(std::string k, Str());
          SV_ASSIGN_OR_RETURN(sema::AggregateConstValue v, AggVal(depth + 1u));
          mv.entries.emplace(std::move(k), std::move(v));
        }
        return sema::AggregateConstValue::MakeAssoc(std::move(mv));
      }
      default:
        return std::unexpected(Error::Make(
            ErrorCode::kIo, sv::Format("invalid .svdb sema_partition AggregateKind ({})", tag)));
    }
  }

  [[nodiscard]] Result<std::vector<sema::ResolvedUnpackedDim>> UnpackedDims() {
    SV_ASSIGN_OR_RETURN(const uint32_t n, U32());
    SV_RETURN_IF_ERROR(CheckCount(n, 17u, "unpacked_dims"));
    std::vector<sema::ResolvedUnpackedDim> out;
    out.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
      sema::ResolvedUnpackedDim d;
      SV_ASSIGN_OR_RETURN(const uint8_t kraw, U8());
      if (kraw > static_cast<uint8_t>(syntax::RangeDim::Kind::kAssociative)) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, sv::Format("invalid RangeDim::Kind ({})", kraw)));
      }
      d.kind = static_cast<syntax::RangeDim::Kind>(kraw);
      SV_ASSIGN_OR_RETURN(d.left, I32());
      SV_ASSIGN_OR_RETURN(d.right, I32());
      SV_ASSIGN_OR_RETURN(d.count, U32());
      SV_ASSIGN_OR_RETURN(d.assoc_key_type, Str());
      out.push_back(std::move(d));
    }
    return out;
  }

  [[nodiscard]] Result<std::vector<std::pair<int32_t, int32_t>>> PackedDims() {
    SV_ASSIGN_OR_RETURN(const uint32_t n, U32());
    SV_RETURN_IF_ERROR(CheckCount(n, 8u, "packed_dims"));
    std::vector<std::pair<int32_t, int32_t>> out;
    out.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
      SV_ASSIGN_OR_RETURN(const int32_t hi, I32());
      SV_ASSIGN_OR_RETURN(const int32_t lo, I32());
      out.emplace_back(hi, lo);
    }
    return out;
  }

  [[nodiscard]] Result<sema::ResolvedStructField> StructField(uint32_t depth = 0u) {
    if (depth > kMaxCodecDepth) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, ".svdb sema_partition struct nesting exceeds limit"));
    }
    sema::ResolvedStructField sf;
    SV_ASSIGN_OR_RETURN(sf.name, Str());
    SV_ASSIGN_OR_RETURN(sf.lsb_offset, U32());
    SV_ASSIGN_OR_RETURN(sf.width, U32());
    SV_ASSIGN_OR_RETURN(const uint8_t flags, U8());
    sf.is_signed = (flags & 1u) != 0u;
    sf.is_packed = (flags & 2u) != 0u;
    sf.four_state = (flags & 4u) != 0u;
    sf.is_real = (flags & 8u) != 0u;
    sf.is_shortreal = (flags & 16u) != 0u;
    sf.is_string = (flags & 32u) != 0u;
    sf.is_void = (flags & 64u) != 0u;
    sf.is_union = (flags & 128u) != 0u;
    SV_ASSIGN_OR_RETURN(sf.tag_index, U32());
    SV_ASSIGN_OR_RETURN(sf.packed_elem_width, U32());
    SV_ASSIGN_OR_RETURN(sf.packed_elem_signed_mask, U64());
    SV_ASSIGN_OR_RETURN(sf.packed_dims, PackedDims());
    SV_ASSIGN_OR_RETURN(sf.unpacked_dims, UnpackedDims());
    SV_ASSIGN_OR_RETURN(const uint32_t nsub, U32());
    SV_RETURN_IF_ERROR(CheckCount(nsub, 29u, "sub_fields"));
    sf.sub_fields.reserve(nsub);
    for (uint32_t i = 0; i < nsub; ++i) {
      SV_ASSIGN_OR_RETURN(sema::ResolvedStructField sub, StructField(depth + 1u));
      sf.sub_fields.push_back(std::move(sub));
    }
    sf.default_init = nullptr;
    return sf;
  }

  [[nodiscard]] Result<sema::ResolvedType> ResType() {
    sema::ResolvedType rt;
    SV_ASSIGN_OR_RETURN(const uint8_t kind_raw, U8());
    if (kind_raw > static_cast<uint8_t>(syntax::BaseTypeKind::kVirtualInterface)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, sv::Format("invalid BaseTypeKind ({})", kind_raw)));
    }
    rt.kind = static_cast<syntax::BaseTypeKind>(kind_raw);

    SV_ASSIGN_OR_RETURN(const uint8_t net_raw, U8());
    if (net_raw > static_cast<uint8_t>(syntax::NetKind::kUserDefined)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, sv::Format("invalid NetKind ({})", net_raw)));
    }
    rt.net_kind = static_cast<syntax::NetKind>(net_raw);

    SV_ASSIGN_OR_RETURN(const uint8_t s0_raw, U8());
    SV_ASSIGN_OR_RETURN(const uint8_t s1_raw, U8());
    if (s0_raw > static_cast<uint8_t>(syntax::DriveStrength::kHighz1) ||
        s1_raw > static_cast<uint8_t>(syntax::DriveStrength::kHighz1)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid DriveStrength in ResolvedType"));
    }
    rt.drive_strength.strength0 = static_cast<syntax::DriveStrength>(s0_raw);
    rt.drive_strength.strength1 = static_cast<syntax::DriveStrength>(s1_raw);

    SV_ASSIGN_OR_RETURN(const uint8_t cs_raw, U8());
    if (cs_raw > static_cast<uint8_t>(syntax::ChargeStrength::kLarge)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid ChargeStrength in ResolvedType"));
    }
    rt.charge_strength = static_cast<syntax::ChargeStrength>(cs_raw);

    SV_ASSIGN_OR_RETURN(rt.width, U32());
    SV_ASSIGN_OR_RETURN(rt.msb, I32());
    SV_ASSIGN_OR_RETURN(rt.lsb, I32());
    SV_ASSIGN_OR_RETURN(const uint8_t flags, U8());
    if ((flags & ~0x7fu) != 0u) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid ResolvedType flags"));
    }
    rt.is_signed = (flags & 1u) != 0u;
    rt.is_packed = (flags & 2u) != 0u;
    rt.four_state = (flags & 4u) != 0u;
    rt.is_shortreal = (flags & 8u) != 0u;
    rt.is_user_nettype = (flags & 16u) != 0u;
    rt.is_union = (flags & 32u) != 0u;
    rt.is_tagged_union = (flags & 64u) != 0u;

    SV_ASSIGN_OR_RETURN(rt.user_nettype_name, Str());
    SV_ASSIGN_OR_RETURN(rt.nettype_resolve_fn, Str());
    SV_ASSIGN_OR_RETURN(rt.nettype_resolve_pkg, Str());
    SV_ASSIGN_OR_RETURN(rt.tag_width, U32());
    SV_ASSIGN_OR_RETURN(rt.tag_lsb, U32());
    SV_ASSIGN_OR_RETURN(rt.packed_elem_width, U32());
    SV_ASSIGN_OR_RETURN(rt.packed_elem_signed_mask, U64());
    SV_ASSIGN_OR_RETURN(rt.packed_dims, PackedDims());
    SV_ASSIGN_OR_RETURN(rt.type_name, Str());
    SV_ASSIGN_OR_RETURN(rt.modport_name, Str());

    SV_ASSIGN_OR_RETURN(const uint32_t nsf, U32());
    SV_RETURN_IF_ERROR(CheckCount(nsf, 29u, "struct_fields"));
    rt.struct_fields.reserve(nsf);
    for (uint32_t i = 0; i < nsf; ++i) {
      SV_ASSIGN_OR_RETURN(sema::ResolvedStructField sf, StructField());
      rt.struct_fields.push_back(std::move(sf));
    }

    SV_ASSIGN_OR_RETURN(const uint32_t nem, U32());
    SV_RETURN_IF_ERROR(CheckCount(nem, 13u, "enum_members"));
    rt.enum_members.reserve(nem);
    for (uint32_t i = 0; i < nem; ++i) {
      SV_ASSIGN_OR_RETURN(std::string en, Str());
      SV_ASSIGN_OR_RETURN(Logic4 ev, Logic());
      rt.enum_members.emplace_back(std::move(en), std::move(ev));
    }

    SV_ASSIGN_OR_RETURN(rt.unpacked_dims, UnpackedDims());
    SV_ASSIGN_OR_RETURN(rt.type_guid, Hash128());
    return rt;
  }

  [[nodiscard]] Result<std::vector<sema::PersistedNamedConst>> NamedConstVec() {
    SV_ASSIGN_OR_RETURN(const uint32_t n, U32());
    SV_RETURN_IF_ERROR(CheckCount(n, 5u, "named_consts"));
    std::vector<sema::PersistedNamedConst> out;
    out.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
      sema::PersistedNamedConst item;
      SV_ASSIGN_OR_RETURN(item.name_id, U32());
      SV_ASSIGN_OR_RETURN(item.value, ConstVal());
      out.push_back(std::move(item));
    }
    return out;
  }

  [[nodiscard]] Result<std::vector<sema::PersistedNamedArrayConst>> NamedArrayConstVec() {
    SV_ASSIGN_OR_RETURN(const uint32_t n, U32());
    SV_RETURN_IF_ERROR(CheckCount(n, 8u, "named_array_consts"));
    std::vector<sema::PersistedNamedArrayConst> out;
    out.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
      sema::PersistedNamedArrayConst item;
      SV_ASSIGN_OR_RETURN(item.name_id, U32());
      SV_ASSIGN_OR_RETURN(const uint32_t nel, U32());
      SV_RETURN_IF_ERROR(CheckCount(nel, 1u, "array_const elements"));
      item.elements.reserve(nel);
      for (uint32_t j = 0; j < nel; ++j) {
        SV_ASSIGN_OR_RETURN(sema::ConstValue cv, ConstVal());
        item.elements.push_back(std::move(cv));
      }
      out.push_back(std::move(item));
    }
    return out;
  }

  [[nodiscard]] Result<std::vector<sema::PersistedNamedAggregateConst>> NamedAggConstVec() {
    SV_ASSIGN_OR_RETURN(const uint32_t n, U32());
    SV_RETURN_IF_ERROR(CheckCount(n, 5u, "named_agg_consts"));
    std::vector<sema::PersistedNamedAggregateConst> out;
    out.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
      sema::PersistedNamedAggregateConst item;
      SV_ASSIGN_OR_RETURN(item.name_id, U32());
      SV_ASSIGN_OR_RETURN(item.value, AggVal());
      out.push_back(std::move(item));
    }
    return out;
  }

  [[nodiscard]] Result<std::vector<sema::PersistedNamedType>> NamedTypeVec() {
    SV_ASSIGN_OR_RETURN(const uint32_t n, U32());
    SV_RETURN_IF_ERROR(CheckCount(n, 8u, "named_types"));
    std::vector<sema::PersistedNamedType> out;
    out.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
      sema::PersistedNamedType item;
      SV_ASSIGN_OR_RETURN(item.name_id, U32());
      SV_ASSIGN_OR_RETURN(item.type_idx, U32());
      out.push_back(item);
    }
    return out;
  }

  [[nodiscard]] Result<std::vector<sema::PersistedNamedEnum>> NamedEnumVec() {
    SV_ASSIGN_OR_RETURN(const uint32_t n, U32());
    SV_RETURN_IF_ERROR(CheckCount(n, 13u, "named_enums"));
    std::vector<sema::PersistedNamedEnum> out;
    out.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
      sema::PersistedNamedEnum item;
      SV_ASSIGN_OR_RETURN(item.name_id, U32());
      SV_ASSIGN_OR_RETURN(item.value, Logic());
      out.push_back(std::move(item));
    }
    return out;
  }

  [[nodiscard]] Result<sema::PersistedSignal> Signal() {
    sema::PersistedSignal sig;
    SV_ASSIGN_OR_RETURN(sig.name_id, U32());
    SV_ASSIGN_OR_RETURN(const uint8_t dir_raw, U8());
    if (dir_raw > static_cast<uint8_t>(syntax::PortDir::kRef)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, sv::Format("invalid PortDir ({})", dir_raw)));
    }
    sig.port_dir = static_cast<syntax::PortDir>(dir_raw);
    SV_ASSIGN_OR_RETURN(sig.type_idx, U32());
    SV_ASSIGN_OR_RETURN(sig.unpacked_dims, UnpackedDims());
    SV_ASSIGN_OR_RETURN(sig.is_static, Bool());
    SV_ASSIGN_OR_RETURN(sig.is_untyped, Bool());
    SV_ASSIGN_OR_RETURN(sig.gen_ctx_idx, U32());
    SV_ASSIGN_OR_RETURN(sig.loc, Loc());
    return sig;
  }

  [[nodiscard]] Result<sema::AstItemPath> ItemPath() {
    SV_ASSIGN_OR_RETURN(const uint32_t n, U32());
    SV_RETURN_IF_ERROR(CheckCount(n, 5u, "ast_path steps"));
    sema::AstItemPath p;
    p.steps.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
      SV_ASSIGN_OR_RETURN(const uint8_t kraw, U8());
      if (kraw > static_cast<uint8_t>(sema::AstPathStepKind::kGenForBody)) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, sv::Format("invalid AstPathStepKind ({})", kraw)));
      }
      SV_ASSIGN_OR_RETURN(const uint32_t idx, U32());
      p.steps.push_back(
          sema::AstPathStep{.kind = static_cast<sema::AstPathStepKind>(kraw), .index = idx});
    }
    return p;
  }

  [[nodiscard]] Result<std::vector<sema::AstItemPath>> ItemPathVec() {
    SV_ASSIGN_OR_RETURN(const uint32_t n, U32());
    SV_RETURN_IF_ERROR(CheckCount(n, 4u, "ast_path_vec"));
    std::vector<sema::AstItemPath> out;
    out.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
      SV_ASSIGN_OR_RETURN(sema::AstItemPath p, ItemPath());
      out.push_back(std::move(p));
    }
    return out;
  }

  [[nodiscard]] Status ExpectEof() const {
    if (Remaining() != 0u) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo,
          sv::Format(".svdb sema_partition section has {} trailing byte(s)", Remaining())));
    }
    return OkStatus();
  }

 private:
  std::span<const uint8_t> data_;
  size_t pos_ = 0;
};

}  // namespace

namespace detail {

Result<std::vector<uint8_t>> EncodeSemaPartitionSection(
    const sema::PersistedSemaPartition& partition) {
  SemaWriter w;
  w.Reserve(2048u);

  // Header & cryptographic identity metadata.
  w.U32(kSemaBlobMagic);
  w.U32(kSemaBlobVersion);
  w.U32(partition.version);
  w.U32(partition.flags);
  w.Hash256(partition.partition_key);
  w.Hash128(partition.own_body_hash);
  w.Hash128(partition.param_env_hash);
  w.Hash128(partition.dep_interface_hash);
  w.Hash128(partition.subtree_hash);
  SV_RETURN_IF_ERROR(w.Str(partition.module_name));
  SV_RETURN_IF_ERROR(w.Str(partition.library_name));
  SV_RETURN_IF_ERROR(w.Str(partition.full_path));
  SV_RETURN_IF_ERROR(w.Str(partition.compiler_abi_tag));

  // Deduplicated tables.
  SV_RETURN_IF_ERROR(w.StrVec(partition.strings));
  SV_RETURN_IF_ERROR(w.StrVec(partition.file_paths));

  SV_RETURN_IF_ERROR(CheckU32Count(partition.types.size(), "types"));
  w.U32(static_cast<uint32_t>(partition.types.size()));
  for (const sema::ResolvedType& rt : partition.types) {
    SV_RETURN_IF_ERROR(w.ResType(rt));
  }

  SV_RETURN_IF_ERROR(CheckU32Count(partition.unit_scopes.size(), "unit_scopes"));
  w.U32(static_cast<uint32_t>(partition.unit_scopes.size()));
  for (const sema::PersistedUnitScope& us : partition.unit_scopes) {
    SV_RETURN_IF_ERROR(w.NamedConstVec(us.params));
    SV_RETURN_IF_ERROR(w.NamedArrayConstVec(us.array_params));
    SV_RETURN_IF_ERROR(w.NamedAggConstVec(us.aggregate_params));
    SV_RETURN_IF_ERROR(w.NamedTypeVec(us.param_types));
    SV_RETURN_IF_ERROR(w.NamedTypeVec(us.typedefs));
    SV_RETURN_IF_ERROR(w.NamedEnumVec(us.enum_constants));
  }

  SV_RETURN_IF_ERROR(CheckU32Count(partition.gen_ctxs.size(), "gen_ctxs"));
  w.U32(static_cast<uint32_t>(partition.gen_ctxs.size()));
  for (const sema::PersistedGenerateContext& gc : partition.gen_ctxs) {
    w.U32(gc.prefix_id);
    SV_RETURN_IF_ERROR(w.NamedConstVec(gc.params));
    SV_RETURN_IF_ERROR(w.NamedArrayConstVec(gc.array_params));
    SV_RETURN_IF_ERROR(w.NamedAggConstVec(gc.aggregate_params));
    SV_RETURN_IF_ERROR(w.NamedTypeVec(gc.param_types));
  }

  // Canonical bodies.
  SV_RETURN_IF_ERROR(CheckU32Count(partition.bodies.size(), "bodies"));
  w.U32(static_cast<uint32_t>(partition.bodies.size()));
  for (const sema::PersistedCanonicalBody& pb : partition.bodies) {
    w.U32(pb.module_name_id);
    w.U32(pb.library_name_id);
    const auto bflags = static_cast<uint8_t>((pb.is_cell ? 1u : 0u) | (pb.is_interface ? 2u : 0u) |
                                             (pb.is_program ? 4u : 0u) | (pb.is_checker ? 8u : 0u));
    w.U8(bflags);
    w.OptTimescale(pb.timescale);
    w.Loc(pb.loc);
    w.U32(pb.unit_scope_idx);
    SV_RETURN_IF_ERROR(w.NamedConstVec(pb.params));
    SV_RETURN_IF_ERROR(w.NamedArrayConstVec(pb.array_params));
    SV_RETURN_IF_ERROR(w.NamedAggConstVec(pb.aggregate_params));
    SV_RETURN_IF_ERROR(w.NamedTypeVec(pb.param_types));
    SV_RETURN_IF_ERROR(w.NamedTypeVec(pb.typedefs));
    SV_RETURN_IF_ERROR(w.NamedEnumVec(pb.enum_constants));

    SV_RETURN_IF_ERROR(CheckU32Count(pb.ports.size(), "body.ports"));
    w.U32(static_cast<uint32_t>(pb.ports.size()));
    for (const auto& p : pb.ports) {
      SV_RETURN_IF_ERROR(w.Signal(p));
    }
    SV_RETURN_IF_ERROR(CheckU32Count(pb.signals.size(), "body.signals"));
    w.U32(static_cast<uint32_t>(pb.signals.size()));
    for (const auto& s : pb.signals) {
      SV_RETURN_IF_ERROR(w.Signal(s));
    }

    SV_RETURN_IF_ERROR(w.U32Vec(pb.assign_gen_ctx_indices));
    SV_RETURN_IF_ERROR(w.U32Vec(pb.alias_gen_ctx_indices));
    SV_RETURN_IF_ERROR(w.U32Vec(pb.process_gen_ctx_indices));
    SV_RETURN_IF_ERROR(w.U32Vec(pb.gate_gen_ctx_indices));
    SV_RETURN_IF_ERROR(w.U32Vec(pb.subprogram_gen_ctx_indices));
    SV_RETURN_IF_ERROR(w.U32Vec(pb.sva_decl_gen_ctx_indices));
    SV_RETURN_IF_ERROR(w.U32Vec(pb.concurrent_assert_gen_ctx_indices));

    SV_RETURN_IF_ERROR(CheckU32Count(pb.active_binds.size(), "active_binds"));
    w.U32(static_cast<uint32_t>(pb.active_binds.size()));
    for (const auto& ab : pb.active_binds) {
      w.U32(ab.gen_prefix_id);
      w.U32(ab.resolved_target_id);
      SV_RETURN_IF_ERROR(w.U32Vec(ab.resolved_instance_ids));
      SV_RETURN_IF_ERROR(w.NamedConstVec(ab.bind_params));
      SV_RETURN_IF_ERROR(w.NamedArrayConstVec(ab.bind_array_params));
      SV_RETURN_IF_ERROR(w.NamedAggConstVec(ab.bind_aggregate_params));
      SV_RETURN_IF_ERROR(w.NamedTypeVec(ab.bind_param_types));
    }

    SV_RETURN_IF_ERROR(CheckU32Count(pb.instance_arrays.size(), "instance_arrays"));
    w.U32(static_cast<uint32_t>(pb.instance_arrays.size()));
    for (const auto& ia : pb.instance_arrays) {
      SV_RETURN_IF_ERROR(w.Str(ia.base_name));
      w.I32(ia.left);
      w.I32(ia.right);
      w.Bool(ia.is_interface);
      SV_RETURN_IF_ERROR(w.StrVec(ia.elem_inst_names));
    }

    SV_RETURN_IF_ERROR(CheckU32Count(pb.bound_transition_bins.size(), "bound_transition_bins"));
    w.U32(static_cast<uint32_t>(pb.bound_transition_bins.size()));
    for (const auto& btb : pb.bound_transition_bins) {
      w.U32(btb.covergroup_name_id);
      w.U32(btb.coverpoint_name_id);
      w.U32(btb.bin_name_id);
      w.U8(btb.bin_kind);
      w.Bool(btb.is_wildcard);
      w.Bool(btb.fixed_array_size.has_value());
      if (btb.fixed_array_size.has_value()) {
        w.U32(*btb.fixed_array_size);
      }
      w.Loc(btb.loc);
      SV_RETURN_IF_ERROR(CheckU32Count(btb.sequences.size(), "transition sequences"));
      w.U32(static_cast<uint32_t>(btb.sequences.size()));
      for (const auto& seq : btb.sequences) {
        SV_RETURN_IF_ERROR(CheckU32Count(seq.size(), "transition steps"));
        w.U32(static_cast<uint32_t>(seq.size()));
        for (const auto& step : seq) {
          w.U8(static_cast<uint8_t>(step.repeat_kind));
          w.U32(step.min_repeat);
          w.U32(step.max_repeat);
          w.Bool(step.is_const_repeat);
          SV_RETURN_IF_ERROR(CheckU32Count(step.values.size(), "transition step values"));
          w.U32(static_cast<uint32_t>(step.values.size()));
          for (const auto& r : step.values) {
            w.I64(r.low);
            w.I64(r.high);
            w.Bool(r.is_range);
            w.Bool(r.is_open_low);
            w.Bool(r.is_open_high);
            w.Bool(r.is_const);
          }
        }
      }
    }

    SV_RETURN_IF_ERROR(CheckU32Count(pb.timing_checks.size(), "timing_checks"));
    w.U32(static_cast<uint32_t>(pb.timing_checks.size()));
    for (const auto& tc : pb.timing_checks) {
      w.U8(static_cast<uint8_t>(tc.kind));
      SV_RETURN_IF_ERROR(w.Str(tc.reference_signal));
      SV_RETURN_IF_ERROR(w.Str(tc.data_signal));
      w.Bool(tc.limit1.has_value());
      if (tc.limit1.has_value()) {
        w.F64(*tc.limit1);
      }
      w.Bool(tc.limit2.has_value());
      if (tc.limit2.has_value()) {
        w.F64(*tc.limit2);
      }
      w.Bool(tc.has_negative_limit);
      SV_RETURN_IF_ERROR(w.Str(tc.notifier));
      w.Bool(tc.notifier_valid);
      SV_RETURN_IF_ERROR(w.Str(tc.timestamp_condition));
      SV_RETURN_IF_ERROR(w.Str(tc.timecheck_condition));
      SV_RETURN_IF_ERROR(w.Str(tc.delayed_reference));
      SV_RETURN_IF_ERROR(w.Str(tc.delayed_data));
      w.Bool(tc.has_delayed_signals);
      w.Loc(tc.loc);
    }

    SV_RETURN_IF_ERROR(CheckU32Count(pb.child_specs.size(), "child_specs"));
    w.U32(static_cast<uint32_t>(pb.child_specs.size()));
    for (const auto& cs : pb.child_specs) {
      w.U32(cs.inst_name_id);
      w.U32(cs.child_module_name_id);
      w.U32(cs.child_library_name_id);
      w.U32(cs.gen_ctx_idx);
      w.Bool(cs.array_elem_index.has_value());
      if (cs.array_elem_index.has_value()) {
        w.I32(*cs.array_elem_index);
      }
      w.U32(cs.array_total_elems);
      SV_RETURN_IF_ERROR(w.NamedConstVec(cs.overrides));
      SV_RETURN_IF_ERROR(w.NamedArrayConstVec(cs.array_overrides));
      SV_RETURN_IF_ERROR(w.NamedAggConstVec(cs.aggregate_overrides));
      SV_RETURN_IF_ERROR(w.NamedTypeVec(cs.type_overrides));
    }

    SV_RETURN_IF_ERROR(CheckU32Count(pb.defparams.size(), "defparams"));
    w.U32(static_cast<uint32_t>(pb.defparams.size()));
    for (const auto& dp : pb.defparams) {
      SV_RETURN_IF_ERROR(w.Str(dp.target_path));
      SV_RETURN_IF_ERROR(w.Str(dp.gen_prefix));
      SV_RETURN_IF_ERROR(w.ConstVal(dp.value));
      w.Loc(dp.loc);
    }
  }

  // AST ordinal tables.
  SV_RETURN_IF_ERROR(CheckU32Count(partition.body_ordinals.size(), "body_ordinals"));
  w.U32(static_cast<uint32_t>(partition.body_ordinals.size()));
  for (const sema::AstOrdinalTable& ord : partition.body_ordinals) {
    SV_RETURN_IF_ERROR(w.U32Vec(ord.port_init_indices));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.signal_var_paths));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.assign_paths));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.alias_paths));
    SV_RETURN_IF_ERROR(w.ItemPath(ord.default_disable_iff_path));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.process_paths));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.gate_paths));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.subprogram_paths));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.dpi_paths));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.modport_paths));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.clocking_paths));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.bind_paths));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.active_bind_paths));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.class_paths));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.constraint_paths));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.covergroup_paths));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.sva_decl_paths));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.concurrent_assert_paths));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.specify_block_paths));
    SV_RETURN_IF_ERROR(w.ItemPathVec(ord.child_inst_paths));
    SV_RETURN_IF_ERROR(w.StrVec(ord.child_module_names));
    SV_RETURN_IF_ERROR(w.StrVec(ord.child_library_names));
  }

  // Instance tree nodes.
  SV_RETURN_IF_ERROR(CheckU32Count(partition.instance_nodes.size(), "instance_nodes"));
  w.U32(static_cast<uint32_t>(partition.instance_nodes.size()));
  for (const sema::PersistedInstanceNode& pn : partition.instance_nodes) {
    w.U32(pn.inst_name_id);
    w.U32(pn.full_path_id);
    w.U32(pn.module_name_id);
    w.U32(pn.library_name_id);
    const auto nflags = static_cast<uint8_t>((pn.is_cell ? 1u : 0u) | (pn.is_interface ? 2u : 0u) |
                                             (pn.is_program ? 4u : 0u) | (pn.is_checker ? 8u : 0u) |
                                             (pn.is_bind ? 16u : 0u));
    w.U8(nflags);
    w.OptTimescale(pn.timescale);
    w.U32(pn.body_idx);
    w.U32(pn.parent_child_spec_idx);
    w.U32(pn.gen_ctx_idx);
    w.Bool(pn.array_elem_index.has_value());
    if (pn.array_elem_index.has_value()) {
      w.I32(*pn.array_elem_index);
    }
    w.U32(pn.array_total_elems);
    w.Loc(pn.loc);

    SV_RETURN_IF_ERROR(CheckU32Count(pn.port_bindings.size(), "port_bindings"));
    w.U32(static_cast<uint32_t>(pn.port_bindings.size()));
    for (const sema::ElaboratedPortBinding& pb : pn.port_bindings) {
      SV_RETURN_IF_ERROR(w.Str(pb.port_name));
      w.U8(static_cast<uint8_t>(pb.port_dir));
      SV_RETURN_IF_ERROR(w.Str(pb.parent_signal_name));
      const auto pflags =
          static_cast<uint8_t>((pb.is_collapsed_inout ? 1u : 0u) | (pb.is_ref_alias ? 2u : 0u) |
                               (pb.is_implicit ? 4u : 0u) | (pb.is_array_scalar_fanout ? 8u : 0u));
      w.U8(pflags);
      w.Bool(pb.array_slice_lsb.has_value());
      if (pb.array_slice_lsb.has_value()) {
        w.U32(*pb.array_slice_lsb);
      }
      w.U32(pb.array_slice_width);
    }
    SV_RETURN_IF_ERROR(w.U32Vec(pn.child_node_indices));
  }

  return std::move(w.Data());
}

Result<sema::PersistedSemaPartition> DecodeSemaPartitionSection(
    std::span<const uint8_t> sec_bytes) {
  SemaReader r(sec_bytes);
  SV_ASSIGN_OR_RETURN(const uint32_t magic, r.U32());
  SV_ASSIGN_OR_RETURN(const uint32_t blob_ver, r.U32());
  if (magic != kSemaBlobMagic || blob_ver != kSemaBlobVersion) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, ".svdb sema_partition header magic or version mismatch"));
  }

  sema::PersistedSemaPartition out;
  SV_ASSIGN_OR_RETURN(out.version, r.U32());
  if (out.version != sema::kSemaPartitionFormatVersion) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, sv::Format("unsupported PersistedSemaPartition version {}", out.version)));
  }
  SV_ASSIGN_OR_RETURN(out.flags, r.U32());
  if ((out.flags & ~sema::kAllKnownSemaPartitionFlags) != 0u) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        sv::Format("unknown reserved bits in PersistedSemaPartition flags ({})", out.flags)));
  }
  SV_ASSIGN_OR_RETURN(out.partition_key, r.Hash256());
  SV_ASSIGN_OR_RETURN(out.own_body_hash, r.Hash128());
  SV_ASSIGN_OR_RETURN(out.param_env_hash, r.Hash128());
  SV_ASSIGN_OR_RETURN(out.dep_interface_hash, r.Hash128());
  SV_ASSIGN_OR_RETURN(out.subtree_hash, r.Hash128());
  SV_ASSIGN_OR_RETURN(out.module_name, r.Str());
  SV_ASSIGN_OR_RETURN(out.library_name, r.Str());
  SV_ASSIGN_OR_RETURN(out.full_path, r.Str());
  SV_ASSIGN_OR_RETURN(out.compiler_abi_tag, r.Str());

  SV_ASSIGN_OR_RETURN(out.strings, r.StrVec());
  SV_ASSIGN_OR_RETURN(out.file_paths, r.StrVec());

  SV_ASSIGN_OR_RETURN(const uint32_t ntypes, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(ntypes, 60u, "types"));
  out.types.reserve(ntypes);
  for (uint32_t i = 0; i < ntypes; ++i) {
    SV_ASSIGN_OR_RETURN(sema::ResolvedType rt, r.ResType());
    out.types.push_back(std::move(rt));
  }

  SV_ASSIGN_OR_RETURN(const uint32_t nus, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nus, 24u, "unit_scopes"));
  out.unit_scopes.reserve(nus);
  for (uint32_t i = 0; i < nus; ++i) {
    sema::PersistedUnitScope us;
    SV_ASSIGN_OR_RETURN(us.params, r.NamedConstVec());
    SV_ASSIGN_OR_RETURN(us.array_params, r.NamedArrayConstVec());
    SV_ASSIGN_OR_RETURN(us.aggregate_params, r.NamedAggConstVec());
    SV_ASSIGN_OR_RETURN(us.param_types, r.NamedTypeVec());
    SV_ASSIGN_OR_RETURN(us.typedefs, r.NamedTypeVec());
    SV_ASSIGN_OR_RETURN(us.enum_constants, r.NamedEnumVec());
    out.unit_scopes.push_back(std::move(us));
  }

  SV_ASSIGN_OR_RETURN(const uint32_t ngc, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(ngc, 20u, "gen_ctxs"));
  out.gen_ctxs.reserve(ngc);
  for (uint32_t i = 0; i < ngc; ++i) {
    sema::PersistedGenerateContext gc;
    SV_ASSIGN_OR_RETURN(gc.prefix_id, r.U32());
    SV_ASSIGN_OR_RETURN(gc.params, r.NamedConstVec());
    SV_ASSIGN_OR_RETURN(gc.array_params, r.NamedArrayConstVec());
    SV_ASSIGN_OR_RETURN(gc.aggregate_params, r.NamedAggConstVec());
    SV_ASSIGN_OR_RETURN(gc.param_types, r.NamedTypeVec());
    out.gen_ctxs.push_back(std::move(gc));
  }

  SV_ASSIGN_OR_RETURN(const uint32_t nbodies, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nbodies, 96u, "bodies"));
  out.bodies.reserve(nbodies);
  for (uint32_t i = 0; i < nbodies; ++i) {
    sema::PersistedCanonicalBody pb;
    SV_ASSIGN_OR_RETURN(pb.module_name_id, r.U32());
    SV_ASSIGN_OR_RETURN(pb.library_name_id, r.U32());
    SV_ASSIGN_OR_RETURN(const uint8_t bflags, r.U8());
    if ((bflags & ~0x0fu) != 0u) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid PersistedCanonicalBody flags"));
    }
    pb.is_cell = (bflags & 1u) != 0u;
    pb.is_interface = (bflags & 2u) != 0u;
    pb.is_program = (bflags & 4u) != 0u;
    pb.is_checker = (bflags & 8u) != 0u;
    SV_ASSIGN_OR_RETURN(pb.timescale, r.OptTimescale());
    SV_ASSIGN_OR_RETURN(pb.loc, r.Loc());
    SV_ASSIGN_OR_RETURN(pb.unit_scope_idx, r.U32());
    SV_ASSIGN_OR_RETURN(pb.params, r.NamedConstVec());
    SV_ASSIGN_OR_RETURN(pb.array_params, r.NamedArrayConstVec());
    SV_ASSIGN_OR_RETURN(pb.aggregate_params, r.NamedAggConstVec());
    SV_ASSIGN_OR_RETURN(pb.param_types, r.NamedTypeVec());
    SV_ASSIGN_OR_RETURN(pb.typedefs, r.NamedTypeVec());
    SV_ASSIGN_OR_RETURN(pb.enum_constants, r.NamedEnumVec());

    SV_ASSIGN_OR_RETURN(const uint32_t nports, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(nports, 39u, "body.ports"));
    pb.ports.reserve(nports);
    for (uint32_t j = 0; j < nports; ++j) {
      SV_ASSIGN_OR_RETURN(sema::PersistedSignal sig, r.Signal());
      pb.ports.push_back(std::move(sig));
    }

    SV_ASSIGN_OR_RETURN(const uint32_t nsigs, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(nsigs, 39u, "body.signals"));
    pb.signals.reserve(nsigs);
    for (uint32_t j = 0; j < nsigs; ++j) {
      SV_ASSIGN_OR_RETURN(sema::PersistedSignal sig, r.Signal());
      pb.signals.push_back(std::move(sig));
    }

    SV_ASSIGN_OR_RETURN(pb.assign_gen_ctx_indices, r.U32Vec());
    SV_ASSIGN_OR_RETURN(pb.alias_gen_ctx_indices, r.U32Vec());
    SV_ASSIGN_OR_RETURN(pb.process_gen_ctx_indices, r.U32Vec());
    SV_ASSIGN_OR_RETURN(pb.gate_gen_ctx_indices, r.U32Vec());
    SV_ASSIGN_OR_RETURN(pb.subprogram_gen_ctx_indices, r.U32Vec());
    SV_ASSIGN_OR_RETURN(pb.sva_decl_gen_ctx_indices, r.U32Vec());
    SV_ASSIGN_OR_RETURN(pb.concurrent_assert_gen_ctx_indices, r.U32Vec());

    SV_ASSIGN_OR_RETURN(const uint32_t nab, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(nab, 28u, "active_binds"));
    pb.active_binds.reserve(nab);
    for (uint32_t j = 0; j < nab; ++j) {
      sema::PersistedActiveBind ab;
      SV_ASSIGN_OR_RETURN(ab.gen_prefix_id, r.U32());
      SV_ASSIGN_OR_RETURN(ab.resolved_target_id, r.U32());
      SV_ASSIGN_OR_RETURN(ab.resolved_instance_ids, r.U32Vec());
      SV_ASSIGN_OR_RETURN(ab.bind_params, r.NamedConstVec());
      SV_ASSIGN_OR_RETURN(ab.bind_array_params, r.NamedArrayConstVec());
      SV_ASSIGN_OR_RETURN(ab.bind_aggregate_params, r.NamedAggConstVec());
      SV_ASSIGN_OR_RETURN(ab.bind_param_types, r.NamedTypeVec());
      pb.active_binds.push_back(std::move(ab));
    }

    SV_ASSIGN_OR_RETURN(const uint32_t nia, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(nia, 17u, "instance_arrays"));
    pb.instance_arrays.reserve(nia);
    for (uint32_t j = 0; j < nia; ++j) {
      sema::InstanceArrayInfo ia;
      SV_ASSIGN_OR_RETURN(ia.base_name, r.Str());
      SV_ASSIGN_OR_RETURN(ia.left, r.I32());
      SV_ASSIGN_OR_RETURN(ia.right, r.I32());
      SV_ASSIGN_OR_RETURN(ia.is_interface, r.Bool());
      SV_ASSIGN_OR_RETURN(ia.elem_inst_names, r.StrVec());
      pb.instance_arrays.push_back(std::move(ia));
    }

    SV_ASSIGN_OR_RETURN(const uint32_t nbtb, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(nbtb, 39u, "bound_transition_bins"));
    pb.bound_transition_bins.reserve(nbtb);
    for (uint32_t j = 0; j < nbtb; ++j) {
      sema::PersistedBoundTransitionBin btb;
      SV_ASSIGN_OR_RETURN(btb.covergroup_name_id, r.U32());
      SV_ASSIGN_OR_RETURN(btb.coverpoint_name_id, r.U32());
      SV_ASSIGN_OR_RETURN(btb.bin_name_id, r.U32());
      SV_ASSIGN_OR_RETURN(btb.bin_kind, r.U8());
      SV_ASSIGN_OR_RETURN(btb.is_wildcard, r.Bool());
      SV_ASSIGN_OR_RETURN(const bool has_fas, r.Bool());
      if (has_fas) {
        SV_ASSIGN_OR_RETURN(const uint32_t fas, r.U32());
        btb.fixed_array_size = fas;
      }
      SV_ASSIGN_OR_RETURN(btb.loc, r.Loc());
      SV_ASSIGN_OR_RETURN(const uint32_t nseq, r.U32());
      SV_RETURN_IF_ERROR(r.CheckCount(nseq, 4u, "transition sequences"));
      btb.sequences.reserve(nseq);
      for (uint32_t s = 0; s < nseq; ++s) {
        SV_ASSIGN_OR_RETURN(const uint32_t nsteps, r.U32());
        SV_RETURN_IF_ERROR(r.CheckCount(nsteps, 14u, "transition steps"));
        std::vector<sema::PersistedBoundTransStep> seq;
        seq.reserve(nsteps);
        for (uint32_t k = 0; k < nsteps; ++k) {
          sema::PersistedBoundTransStep step;
          SV_ASSIGN_OR_RETURN(const uint8_t rk_raw, r.U8());
          if (rk_raw > static_cast<uint8_t>(sema::TransRepeatKind::kNonConsecutive)) {
            return std::unexpected(
                Error::Make(ErrorCode::kIo, sv::Format("invalid TransRepeatKind ({})", rk_raw)));
          }
          step.repeat_kind = static_cast<sema::TransRepeatKind>(rk_raw);
          SV_ASSIGN_OR_RETURN(step.min_repeat, r.U32());
          SV_ASSIGN_OR_RETURN(step.max_repeat, r.U32());
          SV_ASSIGN_OR_RETURN(step.is_const_repeat, r.Bool());
          SV_ASSIGN_OR_RETURN(const uint32_t nvals, r.U32());
          SV_RETURN_IF_ERROR(r.CheckCount(nvals, 20u, "transition values"));
          step.values.reserve(nvals);
          for (uint32_t vi = 0; vi < nvals; ++vi) {
            sema::PersistedBoundBinRange br;
            SV_ASSIGN_OR_RETURN(br.low, r.I64());
            SV_ASSIGN_OR_RETURN(br.high, r.I64());
            SV_ASSIGN_OR_RETURN(br.is_range, r.Bool());
            SV_ASSIGN_OR_RETURN(br.is_open_low, r.Bool());
            SV_ASSIGN_OR_RETURN(br.is_open_high, r.Bool());
            SV_ASSIGN_OR_RETURN(br.is_const, r.Bool());
            step.values.push_back(br);
          }
          seq.push_back(std::move(step));
        }
        btb.sequences.push_back(std::move(seq));
      }
      pb.bound_transition_bins.push_back(std::move(btb));
    }

    SV_ASSIGN_OR_RETURN(const uint32_t ntc, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(ntc, 48u, "timing_checks"));
    pb.timing_checks.reserve(ntc);
    for (uint32_t j = 0; j < ntc; ++j) {
      sema::ElaboratedTimingCheck tc;
      SV_ASSIGN_OR_RETURN(const uint8_t tk_raw, r.U8());
      if (tk_raw > static_cast<uint8_t>(syntax::TimingCheckKind::kNochange)) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, sv::Format("invalid TimingCheckKind ({})", tk_raw)));
      }
      tc.kind = static_cast<syntax::TimingCheckKind>(tk_raw);
      SV_ASSIGN_OR_RETURN(tc.reference_signal, r.Str());
      SV_ASSIGN_OR_RETURN(tc.data_signal, r.Str());
      SV_ASSIGN_OR_RETURN(const bool has_l1, r.Bool());
      if (has_l1) {
        SV_ASSIGN_OR_RETURN(const double l1, r.F64());
        tc.limit1 = l1;
      }
      SV_ASSIGN_OR_RETURN(const bool has_l2, r.Bool());
      if (has_l2) {
        SV_ASSIGN_OR_RETURN(const double l2, r.F64());
        tc.limit2 = l2;
      }
      SV_ASSIGN_OR_RETURN(tc.has_negative_limit, r.Bool());
      SV_ASSIGN_OR_RETURN(tc.notifier, r.Str());
      SV_ASSIGN_OR_RETURN(tc.notifier_valid, r.Bool());
      SV_ASSIGN_OR_RETURN(tc.timestamp_condition, r.Str());
      SV_ASSIGN_OR_RETURN(tc.timecheck_condition, r.Str());
      SV_ASSIGN_OR_RETURN(tc.delayed_reference, r.Str());
      SV_ASSIGN_OR_RETURN(tc.delayed_data, r.Str());
      SV_ASSIGN_OR_RETURN(tc.has_delayed_signals, r.Bool());
      SV_ASSIGN_OR_RETURN(tc.loc, r.Loc());
      pb.timing_checks.push_back(std::move(tc));
    }

    SV_ASSIGN_OR_RETURN(const uint32_t ncs, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(ncs, 37u, "child_specs"));
    pb.child_specs.reserve(ncs);
    for (uint32_t j = 0; j < ncs; ++j) {
      sema::PersistedChildSpec cs;
      SV_ASSIGN_OR_RETURN(cs.inst_name_id, r.U32());
      SV_ASSIGN_OR_RETURN(cs.child_module_name_id, r.U32());
      SV_ASSIGN_OR_RETURN(cs.child_library_name_id, r.U32());
      SV_ASSIGN_OR_RETURN(cs.gen_ctx_idx, r.U32());
      SV_ASSIGN_OR_RETURN(const bool has_aei, r.Bool());
      if (has_aei) {
        SV_ASSIGN_OR_RETURN(const int32_t aei, r.I32());
        cs.array_elem_index = aei;
      }
      SV_ASSIGN_OR_RETURN(cs.array_total_elems, r.U32());
      SV_ASSIGN_OR_RETURN(cs.overrides, r.NamedConstVec());
      SV_ASSIGN_OR_RETURN(cs.array_overrides, r.NamedArrayConstVec());
      SV_ASSIGN_OR_RETURN(cs.aggregate_overrides, r.NamedAggConstVec());
      SV_ASSIGN_OR_RETURN(cs.type_overrides, r.NamedTypeVec());
      pb.child_specs.push_back(std::move(cs));
    }

    SV_ASSIGN_OR_RETURN(const uint32_t ndp, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(ndp, 29u, "defparams"));
    pb.defparams.reserve(ndp);
    for (uint32_t j = 0; j < ndp; ++j) {
      sema::CanonicalDefparam dp;
      SV_ASSIGN_OR_RETURN(dp.target_path, r.Str());
      SV_ASSIGN_OR_RETURN(dp.gen_prefix, r.Str());
      SV_ASSIGN_OR_RETURN(dp.value, r.ConstVal());
      SV_ASSIGN_OR_RETURN(dp.loc, r.Loc());
      pb.defparams.push_back(std::move(dp));
    }

    out.bodies.push_back(std::move(pb));
  }

  SV_ASSIGN_OR_RETURN(const uint32_t nord, r.U32());
  if (nord != nbodies) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, ".svdb sema_partition body_ordinals count != bodies count"));
  }
  out.body_ordinals.reserve(nord);
  for (uint32_t i = 0; i < nord; ++i) {
    sema::AstOrdinalTable ord;
    SV_ASSIGN_OR_RETURN(ord.port_init_indices, r.U32Vec());
    SV_ASSIGN_OR_RETURN(ord.signal_var_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.assign_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.alias_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.default_disable_iff_path, r.ItemPath());
    SV_ASSIGN_OR_RETURN(ord.process_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.gate_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.subprogram_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.dpi_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.modport_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.clocking_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.bind_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.active_bind_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.class_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.constraint_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.covergroup_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.sva_decl_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.concurrent_assert_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.specify_block_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.child_inst_paths, r.ItemPathVec());
    SV_ASSIGN_OR_RETURN(ord.child_module_names, r.StrVec());
    SV_ASSIGN_OR_RETURN(ord.child_library_names, r.StrVec());
    out.body_ordinals.push_back(std::move(ord));
  }

  SV_ASSIGN_OR_RETURN(const uint32_t nnodes, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nnodes, 63u, "instance_nodes"));
  out.instance_nodes.reserve(nnodes);
  for (uint32_t i = 0; i < nnodes; ++i) {
    sema::PersistedInstanceNode pn;
    SV_ASSIGN_OR_RETURN(pn.inst_name_id, r.U32());
    SV_ASSIGN_OR_RETURN(pn.full_path_id, r.U32());
    SV_ASSIGN_OR_RETURN(pn.module_name_id, r.U32());
    SV_ASSIGN_OR_RETURN(pn.library_name_id, r.U32());
    SV_ASSIGN_OR_RETURN(const uint8_t nflags, r.U8());
    if ((nflags & ~0x1fu) != 0u) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid PersistedInstanceNode flags"));
    }
    pn.is_cell = (nflags & 1u) != 0u;
    pn.is_interface = (nflags & 2u) != 0u;
    pn.is_program = (nflags & 4u) != 0u;
    pn.is_checker = (nflags & 8u) != 0u;
    pn.is_bind = (nflags & 16u) != 0u;
    SV_ASSIGN_OR_RETURN(pn.timescale, r.OptTimescale());
    SV_ASSIGN_OR_RETURN(pn.body_idx, r.U32());
    SV_ASSIGN_OR_RETURN(pn.parent_child_spec_idx, r.U32());
    SV_ASSIGN_OR_RETURN(pn.gen_ctx_idx, r.U32());
    SV_ASSIGN_OR_RETURN(const bool has_aei, r.Bool());
    if (has_aei) {
      SV_ASSIGN_OR_RETURN(const int32_t aei, r.I32());
      pn.array_elem_index = aei;
    }
    SV_ASSIGN_OR_RETURN(pn.array_total_elems, r.U32());
    SV_ASSIGN_OR_RETURN(pn.loc, r.Loc());

    SV_ASSIGN_OR_RETURN(const uint32_t npb, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(npb, 15u, "port_bindings"));
    pn.port_bindings.reserve(npb);
    for (uint32_t j = 0; j < npb; ++j) {
      sema::ElaboratedPortBinding pb;
      SV_ASSIGN_OR_RETURN(pb.port_name, r.Str());
      SV_ASSIGN_OR_RETURN(const uint8_t pdir_raw, r.U8());
      if (pdir_raw > static_cast<uint8_t>(syntax::PortDir::kRef)) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, sv::Format("invalid binding PortDir ({})", pdir_raw)));
      }
      pb.port_dir = static_cast<syntax::PortDir>(pdir_raw);
      SV_ASSIGN_OR_RETURN(pb.parent_signal_name, r.Str());
      SV_ASSIGN_OR_RETURN(const uint8_t pflags, r.U8());
      if ((pflags & ~0x0fu) != 0u) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "invalid port_binding flags"));
      }
      pb.is_collapsed_inout = (pflags & 1u) != 0u;
      pb.is_ref_alias = (pflags & 2u) != 0u;
      pb.is_implicit = (pflags & 4u) != 0u;
      pb.is_array_scalar_fanout = (pflags & 8u) != 0u;
      SV_ASSIGN_OR_RETURN(const bool has_lsb, r.Bool());
      if (has_lsb) {
        SV_ASSIGN_OR_RETURN(const uint32_t lsb, r.U32());
        pb.array_slice_lsb = lsb;
      }
      SV_ASSIGN_OR_RETURN(pb.array_slice_width, r.U32());
      pn.port_bindings.push_back(std::move(pb));
    }

    SV_ASSIGN_OR_RETURN(pn.child_node_indices, r.U32Vec());
    out.instance_nodes.push_back(std::move(pn));
  }

  SV_RETURN_IF_ERROR(r.ExpectEof());
  return out;
}

}  // namespace detail

Result<sema::PersistedSemaPartition> MappedSvdbView::ReadSemaPartition() const {
  const SectionDesc* sec = FindSection(SectionKind::kSemaPartition);
  if (sec == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, ".svdb container has no sema_partition section"));
  }
  const std::span<const uint8_t> payload =
      file_.Data().subspan(static_cast<size_t>(sec->offset), static_cast<size_t>(sec->byte_length));
  if (!all_sections_verified_) {
    const uint64_t actual = detail::ComputeSectionChecksum(payload, header_.flags);
    if (actual != sec->checksum) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, ".svdb sema_partition section checksum mismatch"));
    }
  }
  return detail::DecodeSemaPartitionSection(payload);
}

Result<std::vector<uint8_t>> SerializeSemaPartitionSvdb(
    const sema::PersistedSemaPartition& partition, uint64_t source_tree_hash,
    std::string_view producer) {
  SemaWriter meta;
  SV_RETURN_IF_ERROR(meta.Str(producer));
  meta.U64(source_tree_hash);
  meta.U64(0u);  // entity_count
  meta.U64(0u);  // sidecar_count
  meta.U64(0u);  // trace_count

  SV_ASSIGN_OR_RETURN(std::vector<uint8_t> sema_bytes,
                      detail::EncodeSemaPartitionSection(partition));

  std::vector<detail::SectionPayload> sections;
  sections.reserve(2u);
  sections.push_back(
      detail::SectionPayload{.kind = SectionKind::kMetadata, .bytes = std::move(meta.Data())});
  sections.push_back(
      detail::SectionPayload{.kind = SectionKind::kSemaPartition, .bytes = std::move(sema_bytes)});
  return detail::AssembleV3Container(sections);
}

Result<sema::PersistedSemaPartition> DeserializeSemaPartitionSvdb(std::span<const uint8_t> bytes) {
  SV_ASSIGN_OR_RETURN(const std::vector<uint8_t> payload,
                      detail::ExtractValidatedSectionPayload(bytes, SectionKind::kSemaPartition));
  return detail::DecodeSemaPartitionSection(payload);
}

}  // namespace sv::db
