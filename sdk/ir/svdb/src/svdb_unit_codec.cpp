/// @file
/// @brief Binary codecs for `.svdb` v3 `kPreprocessedUnit` (`PreprocessedUnitBlob`) and
///        `kInterfaceSummary` (`ReducedInterfaceSummary`) sections.

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/base/format.hpp"
#include "sv/db/svdb.hpp"
#include "sv/syntax/interface_summary.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/protect.hpp"
#include "sv/syntax/source.hpp"
#include "sv/syntax/token.hpp"
#include "svdb_internal.hpp"

namespace sv::db {

namespace {

constexpr uint32_t kPreprocessedBlobVersion = 1u;
constexpr uint32_t kInterfaceSummaryBlobVersionV1 = 1u;
constexpr uint32_t kInterfaceSummaryBlobVersion = 2u;
constexpr size_t kPreprocessedHeaderBytes = 32u;

constexpr uint16_t kTokFlagAtLineStart = 1u << 0u;
constexpr uint16_t kTokFlagTripleQuoted = 1u << 1u;
constexpr uint16_t kTokValidFlagsMask = kTokFlagAtLineStart | kTokFlagTripleQuoted;

/// 16-byte aligned POD token layout stored contiguously in `kPreprocessedUnit`.
struct alignas(16) PackedToken {
  uint16_t kind = 0;
  uint16_t flags = 0;
  uint32_t file_id = 0;
  uint32_t line = 0;
  uint32_t column = 0;
  uint32_t text_offset = 0;
  uint32_t text_len = 0;
  uint32_t expansion_file = 0;
  uint32_t expansion_line = 0;
};

static_assert(sizeof(PackedToken) == 32u, "PackedToken must be 32 bytes");
static_assert(alignof(PackedToken) == 16u, "PackedToken must be 16-byte aligned");
static_assert(std::is_trivially_copyable_v<PackedToken>, "PackedToken must be POD");

[[nodiscard]] Status CheckU32Count(size_t count, std::string_view what) {
  if (count > std::numeric_limits<uint32_t>::max()) {
    return std::unexpected(Error::Make(ErrorCode::kResourceLimit,
                                       sv::Format(".svdb {} count exceeds 32-bit limit", what)));
  }
  return OkStatus();
}

class UnitWriter {
 public:
  void Reserve(size_t n) { buf_.reserve(n); }
  [[nodiscard]] size_t Size() const noexcept { return buf_.size(); }

  void U8(uint8_t v) { buf_.push_back(v); }
  void Bool(bool v) { U8(v ? 1u : 0u); }

  void U16(uint16_t v) {
    const auto u = static_cast<uint32_t>(v);
    buf_.push_back(static_cast<uint8_t>(u & 0xffu));
    buf_.push_back(static_cast<uint8_t>((u >> 8u) & 0xffu));
  }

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

  void PatchU32(size_t offset, uint32_t v) noexcept {
    for (size_t i = 0; i < 4u; ++i) {
      buf_[offset + i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xffu);
    }
  }

  void Bytes(std::span<const uint8_t> data) { buf_.insert(buf_.end(), data.begin(), data.end()); }

  void PackedTok(const PackedToken& pt) {
    U16(pt.kind);
    U16(pt.flags);
    U32(pt.file_id);
    U32(pt.line);
    U32(pt.column);
    U32(pt.text_offset);
    U32(pt.text_len);
    U32(pt.expansion_file);
    U32(pt.expansion_line);
  }

  Status Str(std::string_view s) {
    SV_RETURN_IF_ERROR(CheckU32Count(s.size(), "unit string"));
    U32(static_cast<uint32_t>(s.size()));
    if (!s.empty()) {
      const auto* ptr = reinterpret_cast<const uint8_t*>(s.data());
      buf_.insert(buf_.end(), ptr, ptr + s.size());
    }
    return OkStatus();
  }

  Status StrVec(const std::vector<std::string>& items) {
    SV_RETURN_IF_ERROR(CheckU32Count(items.size(), "unit string vector"));
    U32(static_cast<uint32_t>(items.size()));
    for (const std::string& s : items) {
      SV_RETURN_IF_ERROR(Str(s));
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

  Status DiagSpan(const DiagnosticSpan& span) {
    U32(span.file_id);
    SV_RETURN_IF_ERROR(Str(span.file_path));
    U32(span.line);
    U32(span.column);
    U32(span.length);
    U32(span.end_line);
    U32(span.end_column);
    SV_RETURN_IF_ERROR(Str(span.label));
    return OkStatus();
  }

  [[nodiscard]] std::vector<uint8_t>& Data() noexcept { return buf_; }

 private:
  std::vector<uint8_t> buf_;
};

class UnitReader {
 public:
  explicit UnitReader(std::span<const uint8_t> data) noexcept : data_(data) {}

  [[nodiscard]] size_t Remaining() const noexcept { return data_.size() - pos_; }
  [[nodiscard]] size_t Position() const noexcept { return pos_; }

  [[nodiscard]] Status CheckCount(uint32_t count, size_t min_elem_bytes,
                                  std::string_view what) const {
    if (min_elem_bytes == 0u) {
      return OkStatus();
    }
    if (static_cast<size_t>(count) > Remaining() / min_elem_bytes) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo,
                      sv::Format(".svdb unit truncated or corrupt {} count ({})", what, count)));
    }
    return OkStatus();
  }

  [[nodiscard]] Result<uint8_t> U8() {
    if (Remaining() < 1u) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated .svdb unit stream (u8)"));
    }
    return data_[pos_++];
  }

  [[nodiscard]] Result<bool> Bool() {
    SV_ASSIGN_OR_RETURN(const uint8_t b, U8());
    if (b > 1u) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb unit boolean byte ({})", b)));
    }
    return b == 1u;
  }

  [[nodiscard]] Result<uint16_t> U16() {
    if (Remaining() < 2u) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated .svdb unit stream (u16)"));
    }
    const uint16_t v =
        static_cast<uint16_t>(data_[pos_]) | static_cast<uint16_t>(data_[pos_ + 1u] << 8u);
    pos_ += 2u;
    return v;
  }

  [[nodiscard]] Result<uint32_t> U32() {
    if (Remaining() < 4u) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated .svdb unit stream (u32)"));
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
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated .svdb unit stream (u64)"));
    }
    uint64_t v = 0;
    for (uint32_t i = 0; i < 8u; ++i) {
      v |= static_cast<uint64_t>(data_[pos_++]) << (i * 8u);
    }
    return v;
  }

  [[nodiscard]] Result<PackedToken> PackedTok() {
    if (Remaining() < sizeof(PackedToken)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated .svdb PackedToken"));
    }
    PackedToken pt;
    if constexpr (std::endian::native == std::endian::little) {
      std::memcpy(&pt, data_.data() + pos_, sizeof(PackedToken));
      pos_ += sizeof(PackedToken);
    } else {
      SV_ASSIGN_OR_RETURN(pt.kind, U16());
      SV_ASSIGN_OR_RETURN(pt.flags, U16());
      SV_ASSIGN_OR_RETURN(pt.file_id, U32());
      SV_ASSIGN_OR_RETURN(pt.line, U32());
      SV_ASSIGN_OR_RETURN(pt.column, U32());
      SV_ASSIGN_OR_RETURN(pt.text_offset, U32());
      SV_ASSIGN_OR_RETURN(pt.text_len, U32());
      SV_ASSIGN_OR_RETURN(pt.expansion_file, U32());
      SV_ASSIGN_OR_RETURN(pt.expansion_line, U32());
    }
    return pt;
  }

  [[nodiscard]] Result<std::string> Str() {
    SV_ASSIGN_OR_RETURN(const uint32_t n, U32());
    if (static_cast<size_t>(n) > Remaining()) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated .svdb unit stream (str)"));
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

  [[nodiscard]] Result<SourceLoc> Loc() {
    SourceLoc loc;
    SV_ASSIGN_OR_RETURN(loc.file, U32());
    SV_ASSIGN_OR_RETURN(loc.line, U32());
    SV_ASSIGN_OR_RETURN(loc.column, U32());
    SV_ASSIGN_OR_RETURN(loc.expansion_file, U32());
    SV_ASSIGN_OR_RETURN(loc.expansion_line, U32());
    return loc;
  }

  [[nodiscard]] Result<DiagnosticSpan> DiagSpan() {
    DiagnosticSpan span;
    SV_ASSIGN_OR_RETURN(span.file_id, U32());
    SV_ASSIGN_OR_RETURN(span.file_path, Str());
    SV_ASSIGN_OR_RETURN(span.line, U32());
    SV_ASSIGN_OR_RETURN(span.column, U32());
    SV_ASSIGN_OR_RETURN(span.length, U32());
    SV_ASSIGN_OR_RETURN(span.end_line, U32());
    SV_ASSIGN_OR_RETURN(span.end_column, U32());
    SV_ASSIGN_OR_RETURN(span.label, Str());
    return span;
  }

  [[nodiscard]] Status ExpectEof(std::string_view section_name) const {
    if (Remaining() != 0u) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo,
          sv::Format(".svdb section '{}' has {} trailing byte(s)", section_name, Remaining())));
    }
    return OkStatus();
  }

 private:
  std::span<const uint8_t> data_;
  size_t pos_ = 0;
};

[[nodiscard]] Result<syntax::TokenKind> ParseTokenKind(uint16_t raw) {
  if (raw > static_cast<uint16_t>(syntax::TokenKind::kKwCross)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb TokenKind ({})", raw)));
  }
  return static_cast<syntax::TokenKind>(raw);
}

[[nodiscard]] Result<syntax::ProtectEncoding> ParseProtectEncoding(uint8_t raw) {
  if (raw > static_cast<uint8_t>(syntax::ProtectEncoding::kRaw)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb ProtectEncoding ({})", raw)));
  }
  return static_cast<syntax::ProtectEncoding>(raw);
}

[[nodiscard]] Result<syntax::ProtectErrorHandling> ParseProtectErrorHandling(uint8_t raw) {
  if (raw > static_cast<uint8_t>(syntax::ProtectErrorHandling::kPlain)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb ProtectErrorHandling ({})", raw)));
  }
  return static_cast<syntax::ProtectErrorHandling>(raw);
}

[[nodiscard]] Result<DiagnosticSeverity> ParseDiagnosticSeverity(uint8_t raw) {
  if (raw > static_cast<uint8_t>(DiagnosticSeverity::kNote)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb DiagnosticSeverity ({})", raw)));
  }
  return static_cast<DiagnosticSeverity>(raw);
}

[[nodiscard]] Result<DiagnosticCode> ParseDiagnosticCode(uint16_t raw) {
  const auto candidate = static_cast<DiagnosticCode>(raw);
  for (const DiagnosticCode known : AllDiagnosticCodes()) {
    if (known == candidate) {
      return candidate;
    }
  }
  return std::unexpected(
      Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb DiagnosticCode ({})", raw)));
}

[[nodiscard]] Status ValidateLocalFileId(uint32_t local_id,
                                         const std::unordered_set<uint32_t>& valid_ids) {
  if (local_id != 0u && !valid_ids.contains(local_id)) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, sv::Format(".svdb unit references unknown local file_id {}", local_id)));
  }
  return OkStatus();
}

[[nodiscard]] Status ValidateLocalLoc(const SourceLoc& loc,
                                      const std::unordered_set<uint32_t>& valid_ids) {
  SV_RETURN_IF_ERROR(ValidateLocalFileId(loc.file, valid_ids));
  return ValidateLocalFileId(loc.expansion_file, valid_ids);
}

[[nodiscard]] uint32_t MapFileId(uint32_t local_id,
                                 const std::unordered_map<uint32_t, uint32_t>& remap) noexcept {
  if (local_id == 0u) {
    return 0u;
  }
  const auto it = remap.find(local_id);
  return it != remap.end() ? it->second : 0u;
}

void RemapLocInPlace(SourceLoc& loc, const std::unordered_map<uint32_t, uint32_t>& remap) noexcept {
  loc.file = MapFileId(loc.file, remap);
  loc.expansion_file = MapFileId(loc.expansion_file, remap);
}

}  // namespace

namespace detail {

Result<std::vector<uint8_t>> EncodePreprocessedUnitSection(
    const syntax::PreprocessOutput& pp, const syntax::SourceManager& sm,
    std::span<const Diagnostic> diagnostics) {
  SV_RETURN_IF_ERROR(CheckU32Count(pp.tokens.size(), "token"));

  // Build deduplicated UTF-8 string pool and packed token array.
  std::string string_pool;
  string_pool.reserve(pp.tokens.size() * 6u);
  std::unordered_map<std::string_view, uint32_t> pool_index;
  pool_index.reserve(pp.tokens.size() / 2u + 16u);

  std::vector<PackedToken> packed_tokens;
  packed_tokens.reserve(pp.tokens.size());

  for (const syntax::Token& tok : pp.tokens) {
    SV_RETURN_IF_ERROR(CheckU32Count(tok.text.size(), "token text"));
    uint32_t text_off = 0u;
    const auto text_len = static_cast<uint32_t>(tok.text.size());
    if (!tok.text.empty()) {
      const std::string_view sv(tok.text);
      const auto [it, inserted] = pool_index.emplace(sv, static_cast<uint32_t>(string_pool.size()));
      if (inserted) {
        if (string_pool.size() + sv.size() > std::numeric_limits<uint32_t>::max()) {
          return std::unexpected(Error::Make(ErrorCode::kResourceLimit,
                                             ".svdb string pool exceeds 32-bit offset limit"));
        }
        string_pool.append(sv);
      }
      text_off = it->second;
    }

    uint16_t flags = 0u;
    if (tok.at_line_start) {
      flags = static_cast<uint16_t>(flags | kTokFlagAtLineStart);
    }
    if (tok.is_triple_quoted) {
      flags = static_cast<uint16_t>(flags | kTokFlagTripleQuoted);
    }

    packed_tokens.push_back(PackedToken{
        .kind = static_cast<uint16_t>(tok.kind),
        .flags = flags,
        .file_id = tok.loc.file,
        .line = tok.loc.line,
        .column = tok.loc.column,
        .text_offset = text_off,
        .text_len = text_len,
        .expansion_file = tok.loc.expansion_file,
        .expansion_line = tok.loc.expansion_line,
    });
  }

  UnitWriter w;
  w.Reserve(kPreprocessedHeaderBytes + (packed_tokens.size() * sizeof(PackedToken)) +
            string_pool.size() + 256u);

  // 32-byte section header (placeholders patched once offsets are known).
  w.U32(kPreprocessedBlobVersion);
  w.U32(static_cast<uint32_t>(packed_tokens.size()));
  w.U32(static_cast<uint32_t>(kPreprocessedHeaderBytes));  // tokens_offset (16-byte aligned)
  w.U32(0u);                                               // string_pool_offset
  w.U32(static_cast<uint32_t>(string_pool.size()));        // string_pool_bytes
  w.U32(0u);                                               // file_table_offset
  w.U32(0u);                                               // metadata_offset
  w.U32(0u);                                               // reserved

  // Contiguous 16-byte aligned PackedToken array.
  for (const PackedToken& pt : packed_tokens) {
    w.PackedTok(pt);
  }

  // Deduplicated string pool.
  SV_RETURN_IF_ERROR(CheckU32Count(w.Size(), "unit section offset"));
  const auto string_pool_offset = static_cast<uint32_t>(w.Size());
  if (!string_pool.empty()) {
    w.Bytes(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(string_pool.data()),
                                     string_pool.size()));
  }

  // Unit file table (`local_file_id -> path`).
  SV_RETURN_IF_ERROR(CheckU32Count(w.Size(), "unit section offset"));
  const auto file_table_offset = static_cast<uint32_t>(w.Size());
  const auto& sm_files = sm.Files();
  SV_RETURN_IF_ERROR(CheckU32Count(sm_files.size(), "file table"));
  w.U32(static_cast<uint32_t>(sm_files.size()));
  for (const syntax::SourceFile& sf : sm_files) {
    w.U32(sf.id);
    SV_RETURN_IF_ERROR(w.Str(sf.path));
  }

  // Metadata tail.
  SV_RETURN_IF_ERROR(CheckU32Count(w.Size(), "unit section offset"));
  const auto metadata_offset = static_cast<uint32_t>(w.Size());

  w.I32(pp.timescale.unit_exp);
  w.I32(pp.timescale.precision_exp);
  SV_RETURN_IF_ERROR(w.Str(pp.default_nettype));

  // celldefines
  SV_RETURN_IF_ERROR(CheckU32Count(pp.celldefines.size(), "celldefine"));
  w.U32(static_cast<uint32_t>(pp.celldefines.size()));
  for (const auto& [tok_idx, in_cell] : pp.celldefines) {
    w.U64(static_cast<uint64_t>(tok_idx));
    w.Bool(in_cell);
  }

  // timescales
  SV_RETURN_IF_ERROR(CheckU32Count(pp.timescales.size(), "timescale"));
  w.U32(static_cast<uint32_t>(pp.timescales.size()));
  for (const auto& [tok_idx, ts_opt] : pp.timescales) {
    w.U64(static_cast<uint64_t>(tok_idx));
    w.Bool(ts_opt.has_value());
    if (ts_opt.has_value()) {
      w.I32(ts_opt->unit_exp);
      w.I32(ts_opt->precision_exp);
    }
  }

  // line_directives
  SV_RETURN_IF_ERROR(CheckU32Count(pp.line_directives.size(), "line_directive"));
  w.U32(static_cast<uint32_t>(pp.line_directives.size()));
  for (const syntax::LineDirectiveRecord& ld : pp.line_directives) {
    w.U64(static_cast<uint64_t>(ld.token_index));
    w.U32(ld.line);
    SV_RETURN_IF_ERROR(w.Str(ld.file));
    w.U8(ld.level);
  }

  // protected_regions
  SV_RETURN_IF_ERROR(CheckU32Count(pp.protected_regions.size(), "protected_region"));
  w.U32(static_cast<uint32_t>(pp.protected_regions.size()));
  for (const syntax::ProtectedRegionInfo& pr : pp.protected_regions) {
    w.U32(pr.file_id);
    w.U32(pr.envelope_line);
    w.U32(pr.envelope_end_line);
    w.U64(static_cast<uint64_t>(pr.token_start));
    w.U64(static_cast<uint64_t>(pr.token_end));
    SV_RETURN_IF_ERROR(w.Str(pr.key_owner));
    SV_RETURN_IF_ERROR(w.Str(pr.key_name));
    SV_RETURN_IF_ERROR(w.Str(pr.key_method));
    SV_RETURN_IF_ERROR(w.Str(pr.data_method));
    w.U8(static_cast<uint8_t>(pr.encoding));
    w.U8(static_cast<uint8_t>(pr.rights.error_handling));
    w.Bool(pr.rights.debug_allowed);
    SV_RETURN_IF_ERROR(CheckU32Count(pr.rights.viewports.size(), "protect viewport"));
    w.U32(static_cast<uint32_t>(pr.rights.viewports.size()));
    for (const auto& [obj, access] : pr.rights.viewports) {
      SV_RETURN_IF_ERROR(w.Str(obj));
      SV_RETURN_IF_ERROR(w.Str(access));
    }
    SV_RETURN_IF_ERROR(w.Str(pr.rights.decrypt_license));
    w.Bool(pr.decrypted);
  }

  // macro_defs
  SV_RETURN_IF_ERROR(CheckU32Count(pp.macro_defs.size(), "macro_def"));
  w.U32(static_cast<uint32_t>(pp.macro_defs.size()));
  for (const syntax::MacroDef& md : pp.macro_defs) {
    SV_RETURN_IF_ERROR(w.Str(md.name));
    w.Bool(md.function_like);
    SV_RETURN_IF_ERROR(w.StrVec(md.params));
    SV_RETURN_IF_ERROR(CheckU32Count(md.defaults.size(), "macro default"));
    w.U32(static_cast<uint32_t>(md.defaults.size()));
    for (const std::optional<std::string>& def_val : md.defaults) {
      w.Bool(def_val.has_value());
      if (def_val.has_value()) {
        SV_RETURN_IF_ERROR(w.Str(*def_val));
      }
    }
    SV_RETURN_IF_ERROR(w.Str(md.body));
    w.Loc(md.def_loc);
  }

  // macro_refs
  SV_RETURN_IF_ERROR(CheckU32Count(pp.macro_refs.size(), "macro_ref"));
  w.U32(static_cast<uint32_t>(pp.macro_refs.size()));
  for (const syntax::MacroRef& mr : pp.macro_refs) {
    SV_RETURN_IF_ERROR(w.Str(mr.name));
    w.Loc(mr.call_loc);
    w.Loc(mr.call_end_loc);
    w.Loc(mr.def_loc);
    SV_RETURN_IF_ERROR(w.StrVec(mr.args));
  }

  // inactive_ranges
  SV_RETURN_IF_ERROR(CheckU32Count(pp.inactive_ranges.size(), "inactive_range"));
  w.U32(static_cast<uint32_t>(pp.inactive_ranges.size()));
  for (const syntax::InactiveRange& ir : pp.inactive_ranges) {
    w.U32(ir.file_id);
    w.U32(ir.start_line);
    w.U32(ir.end_line);
    w.U32(ir.start_offset);
    w.U32(ir.end_offset);
  }

  // diagnostics
  SV_RETURN_IF_ERROR(CheckU32Count(diagnostics.size(), "diagnostic"));
  w.U32(static_cast<uint32_t>(diagnostics.size()));
  for (const Diagnostic& d : diagnostics) {
    w.U8(static_cast<uint8_t>(d.severity));
    w.U16(static_cast<uint16_t>(d.code));
    SV_RETURN_IF_ERROR(w.Str(d.message));
    SV_RETURN_IF_ERROR(w.DiagSpan(d.span));
    SV_RETURN_IF_ERROR(CheckU32Count(d.notes.size(), "diagnostic note"));
    w.U32(static_cast<uint32_t>(d.notes.size()));
    for (const DiagnosticNote& note : d.notes) {
      SV_RETURN_IF_ERROR(w.Str(note.message));
      SV_RETURN_IF_ERROR(w.DiagSpan(note.span));
    }
    SV_RETURN_IF_ERROR(w.StrVec(d.suggestions));
    w.Bool(d.promoted_from_warning);
    w.Bool(d.demoted_from_error);
  }

  w.PatchU32(12u, string_pool_offset);
  w.PatchU32(20u, file_table_offset);
  w.PatchU32(24u, metadata_offset);

  return std::move(w.Data());
}

Result<syntax::PreprocessOutput> DecodePreprocessedUnitSection(
    std::span<const uint8_t> sec_bytes, syntax::SourceManager& sm,
    std::vector<Diagnostic>* out_diagnostics) {
  if (sec_bytes.size() < kPreprocessedHeaderBytes) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "truncated .svdb preprocessed_unit section header"));
  }

  UnitReader hdr(sec_bytes);
  SV_ASSIGN_OR_RETURN(const uint32_t blob_version, hdr.U32());
  SV_ASSIGN_OR_RETURN(const uint32_t token_count, hdr.U32());
  SV_ASSIGN_OR_RETURN(const uint32_t tokens_offset, hdr.U32());
  SV_ASSIGN_OR_RETURN(const uint32_t string_pool_offset, hdr.U32());
  SV_ASSIGN_OR_RETURN(const uint32_t string_pool_bytes, hdr.U32());
  SV_ASSIGN_OR_RETURN(const uint32_t file_table_offset, hdr.U32());
  SV_ASSIGN_OR_RETURN(const uint32_t metadata_offset, hdr.U32());
  SV_ASSIGN_OR_RETURN(const uint32_t reserved, hdr.U32());

  if (blob_version != kPreprocessedBlobVersion || reserved != 0u) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        sv::Format("unsupported .svdb preprocessed_unit blob version {}", blob_version)));
  }
  if (tokens_offset < kPreprocessedHeaderBytes || (tokens_offset % 16u) != 0u) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, ".svdb preprocessed_unit tokens_offset is not 16-byte aligned"));
  }

  const uint64_t tokens_bytes =
      static_cast<uint64_t>(token_count) * static_cast<uint64_t>(sizeof(PackedToken));
  if (static_cast<uint64_t>(tokens_offset) > sec_bytes.size() ||
      tokens_bytes > sec_bytes.size() - tokens_offset) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, ".svdb preprocessed_unit token array exceeds section bounds"));
  }
  const uint64_t tokens_end = static_cast<uint64_t>(tokens_offset) + tokens_bytes;
  if (string_pool_offset < tokens_end ||
      static_cast<uint64_t>(string_pool_offset) > sec_bytes.size() ||
      static_cast<uint64_t>(string_pool_bytes) > sec_bytes.size() - string_pool_offset) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, ".svdb preprocessed_unit string pool exceeds section bounds"));
  }
  const uint64_t pool_end =
      static_cast<uint64_t>(string_pool_offset) + static_cast<uint64_t>(string_pool_bytes);
  if (file_table_offset < pool_end || file_table_offset > metadata_offset ||
      metadata_offset > sec_bytes.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, ".svdb preprocessed_unit section offsets out of order"));
  }

  // Stage 1: Parse & validate file table without mutating `sm` yet.
  UnitReader ft_reader(sec_bytes.subspan(file_table_offset, metadata_offset - file_table_offset));
  SV_ASSIGN_OR_RETURN(const uint32_t file_count, ft_reader.U32());
  SV_RETURN_IF_ERROR(ft_reader.CheckCount(file_count, 8u, "file table entry"));

  std::vector<std::pair<uint32_t, std::string>> file_entries;
  file_entries.reserve(file_count);
  std::unordered_set<uint32_t> valid_local_ids;
  valid_local_ids.reserve(file_count);
  for (uint32_t i = 0; i < file_count; ++i) {
    SV_ASSIGN_OR_RETURN(const uint32_t local_id, ft_reader.U32());
    SV_ASSIGN_OR_RETURN(std::string path, ft_reader.Str());
    if (local_id == 0u) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, ".svdb preprocessed_unit file table has zero local_file_id"));
    }
    if (!valid_local_ids.insert(local_id).second) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo,
          sv::Format(".svdb preprocessed_unit file table has duplicate local_file_id {}",
                     local_id)));
    }
    file_entries.emplace_back(local_id, std::move(path));
  }
  SV_RETURN_IF_ERROR(ft_reader.ExpectEof("preprocessed_unit.file_table"));

  // Stage 2: Decode & validate tokens (preserving local IDs until final commit).
  const std::string_view pool_sv(
      reinterpret_cast<const char*>(sec_bytes.data() + string_pool_offset), string_pool_bytes);
  UnitReader tok_reader(sec_bytes.subspan(tokens_offset, static_cast<size_t>(tokens_bytes)));

  syntax::PreprocessOutput out;
  out.tokens.reserve(token_count);
  for (uint32_t i = 0; i < token_count; ++i) {
    SV_ASSIGN_OR_RETURN(const PackedToken pt, tok_reader.PackedTok());
    SV_ASSIGN_OR_RETURN(const syntax::TokenKind kind, ParseTokenKind(pt.kind));
    if ((static_cast<uint32_t>(pt.flags) & ~static_cast<uint32_t>(kTokValidFlagsMask)) != 0u) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo,
          sv::Format(".svdb preprocessed_unit token has invalid flags ({})", pt.flags)));
    }
    if (static_cast<uint64_t>(pt.text_offset) > pool_sv.size() ||
        static_cast<uint64_t>(pt.text_len) > pool_sv.size() - pt.text_offset) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, ".svdb preprocessed_unit token text slice exceeds string pool"));
    }
    SV_RETURN_IF_ERROR(ValidateLocalFileId(pt.file_id, valid_local_ids));
    SV_RETURN_IF_ERROR(ValidateLocalFileId(pt.expansion_file, valid_local_ids));

    syntax::Token tok;
    tok.kind = kind;
    tok.at_line_start = (pt.flags & kTokFlagAtLineStart) != 0u;
    tok.is_triple_quoted = (pt.flags & kTokFlagTripleQuoted) != 0u;
    tok.loc = SourceLoc{
        .file = pt.file_id,
        .line = pt.line,
        .column = pt.column,
        .expansion_file = pt.expansion_file,
        .expansion_line = pt.expansion_line,
    };
    if (pt.text_len > 0u) {
      tok.text.assign(pool_sv.data() + pt.text_offset, pt.text_len);
    }
    tok.byte_length = pt.text_len;
    out.tokens.push_back(std::move(tok));
  }

  // Stage 3: Decode & validate entire metadata tail before mutating `sm`.
  UnitReader mr(sec_bytes.subspan(metadata_offset));
  SV_ASSIGN_OR_RETURN(out.timescale.unit_exp, mr.I32());
  SV_ASSIGN_OR_RETURN(out.timescale.precision_exp, mr.I32());
  SV_ASSIGN_OR_RETURN(out.default_nettype, mr.Str());

  // celldefines
  SV_ASSIGN_OR_RETURN(const uint32_t ncell, mr.U32());
  SV_RETURN_IF_ERROR(mr.CheckCount(ncell, 9u, "celldefine"));
  out.celldefines.reserve(ncell);
  for (uint32_t i = 0; i < ncell; ++i) {
    SV_ASSIGN_OR_RETURN(const uint64_t tok_idx, mr.U64());
    SV_ASSIGN_OR_RETURN(const bool in_cell, mr.Bool());
    out.celldefines.emplace_back(static_cast<size_t>(tok_idx), in_cell);
  }

  // timescales
  SV_ASSIGN_OR_RETURN(const uint32_t nts, mr.U32());
  SV_RETURN_IF_ERROR(mr.CheckCount(nts, 9u, "timescale"));
  out.timescales.reserve(nts);
  for (uint32_t i = 0; i < nts; ++i) {
    SV_ASSIGN_OR_RETURN(const uint64_t tok_idx, mr.U64());
    SV_ASSIGN_OR_RETURN(const bool has_ts, mr.Bool());
    std::optional<syntax::Timescale> ts;
    if (has_ts) {
      syntax::Timescale val;
      SV_ASSIGN_OR_RETURN(val.unit_exp, mr.I32());
      SV_ASSIGN_OR_RETURN(val.precision_exp, mr.I32());
      ts = val;
    }
    out.timescales.emplace_back(static_cast<size_t>(tok_idx), ts);
  }

  // line_directives
  SV_ASSIGN_OR_RETURN(const uint32_t nld, mr.U32());
  SV_RETURN_IF_ERROR(mr.CheckCount(nld, 17u, "line_directive"));
  out.line_directives.reserve(nld);
  for (uint32_t i = 0; i < nld; ++i) {
    syntax::LineDirectiveRecord ld;
    SV_ASSIGN_OR_RETURN(const uint64_t tok_idx, mr.U64());
    ld.token_index = static_cast<size_t>(tok_idx);
    SV_ASSIGN_OR_RETURN(ld.line, mr.U32());
    SV_ASSIGN_OR_RETURN(ld.file, mr.Str());
    SV_ASSIGN_OR_RETURN(ld.level, mr.U8());
    out.line_directives.push_back(std::move(ld));
  }

  // protected_regions
  SV_ASSIGN_OR_RETURN(const uint32_t npr, mr.U32());
  SV_RETURN_IF_ERROR(mr.CheckCount(npr, 56u, "protected_region"));
  out.protected_regions.reserve(npr);
  for (uint32_t i = 0; i < npr; ++i) {
    syntax::ProtectedRegionInfo pr;
    SV_ASSIGN_OR_RETURN(pr.file_id, mr.U32());
    SV_RETURN_IF_ERROR(ValidateLocalFileId(pr.file_id, valid_local_ids));
    SV_ASSIGN_OR_RETURN(pr.envelope_line, mr.U32());
    SV_ASSIGN_OR_RETURN(pr.envelope_end_line, mr.U32());
    SV_ASSIGN_OR_RETURN(const uint64_t tok_start, mr.U64());
    SV_ASSIGN_OR_RETURN(const uint64_t tok_end, mr.U64());
    pr.token_start = static_cast<size_t>(tok_start);
    pr.token_end = static_cast<size_t>(tok_end);
    SV_ASSIGN_OR_RETURN(pr.key_owner, mr.Str());
    SV_ASSIGN_OR_RETURN(pr.key_name, mr.Str());
    SV_ASSIGN_OR_RETURN(pr.key_method, mr.Str());
    SV_ASSIGN_OR_RETURN(pr.data_method, mr.Str());
    SV_ASSIGN_OR_RETURN(const uint8_t enc_raw, mr.U8());
    SV_ASSIGN_OR_RETURN(pr.encoding, ParseProtectEncoding(enc_raw));
    SV_ASSIGN_OR_RETURN(const uint8_t eh_raw, mr.U8());
    SV_ASSIGN_OR_RETURN(pr.rights.error_handling, ParseProtectErrorHandling(eh_raw));
    SV_ASSIGN_OR_RETURN(pr.rights.debug_allowed, mr.Bool());
    SV_ASSIGN_OR_RETURN(const uint32_t nvp, mr.U32());
    SV_RETURN_IF_ERROR(mr.CheckCount(nvp, 8u, "protect viewport"));
    pr.rights.viewports.reserve(nvp);
    for (uint32_t j = 0; j < nvp; ++j) {
      SV_ASSIGN_OR_RETURN(std::string obj, mr.Str());
      SV_ASSIGN_OR_RETURN(std::string access, mr.Str());
      pr.rights.viewports.emplace_back(std::move(obj), std::move(access));
    }
    SV_ASSIGN_OR_RETURN(pr.rights.decrypt_license, mr.Str());
    SV_ASSIGN_OR_RETURN(pr.decrypted, mr.Bool());
    out.protected_regions.push_back(std::move(pr));
  }

  // macro_defs
  SV_ASSIGN_OR_RETURN(const uint32_t nmd, mr.U32());
  SV_RETURN_IF_ERROR(mr.CheckCount(nmd, 37u, "macro_def"));
  out.macro_defs.reserve(nmd);
  for (uint32_t i = 0; i < nmd; ++i) {
    syntax::MacroDef md;
    SV_ASSIGN_OR_RETURN(md.name, mr.Str());
    SV_ASSIGN_OR_RETURN(md.function_like, mr.Bool());
    SV_ASSIGN_OR_RETURN(md.params, mr.StrVec());
    SV_ASSIGN_OR_RETURN(const uint32_t ndef, mr.U32());
    SV_RETURN_IF_ERROR(mr.CheckCount(ndef, 1u, "macro default"));
    md.defaults.reserve(ndef);
    for (uint32_t j = 0; j < ndef; ++j) {
      SV_ASSIGN_OR_RETURN(const bool has_def, mr.Bool());
      if (has_def) {
        SV_ASSIGN_OR_RETURN(std::string val, mr.Str());
        md.defaults.emplace_back(std::move(val));
      } else {
        md.defaults.emplace_back(std::nullopt);
      }
    }
    SV_ASSIGN_OR_RETURN(md.body, mr.Str());
    SV_ASSIGN_OR_RETURN(md.def_loc, mr.Loc());
    SV_RETURN_IF_ERROR(ValidateLocalLoc(md.def_loc, valid_local_ids));
    out.macro_defs.push_back(std::move(md));
  }

  // macro_refs
  SV_ASSIGN_OR_RETURN(const uint32_t nmr, mr.U32());
  SV_RETURN_IF_ERROR(mr.CheckCount(nmr, 68u, "macro_ref"));
  out.macro_refs.reserve(nmr);
  for (uint32_t i = 0; i < nmr; ++i) {
    syntax::MacroRef mref;
    SV_ASSIGN_OR_RETURN(mref.name, mr.Str());
    SV_ASSIGN_OR_RETURN(mref.call_loc, mr.Loc());
    SV_RETURN_IF_ERROR(ValidateLocalLoc(mref.call_loc, valid_local_ids));
    SV_ASSIGN_OR_RETURN(mref.call_end_loc, mr.Loc());
    SV_RETURN_IF_ERROR(ValidateLocalLoc(mref.call_end_loc, valid_local_ids));
    SV_ASSIGN_OR_RETURN(mref.def_loc, mr.Loc());
    SV_RETURN_IF_ERROR(ValidateLocalLoc(mref.def_loc, valid_local_ids));
    SV_ASSIGN_OR_RETURN(mref.args, mr.StrVec());
    out.macro_refs.push_back(std::move(mref));
  }

  // inactive_ranges
  SV_ASSIGN_OR_RETURN(const uint32_t nir, mr.U32());
  SV_RETURN_IF_ERROR(mr.CheckCount(nir, 20u, "inactive_range"));
  out.inactive_ranges.reserve(nir);
  for (uint32_t i = 0; i < nir; ++i) {
    syntax::InactiveRange ir;
    SV_ASSIGN_OR_RETURN(ir.file_id, mr.U32());
    SV_RETURN_IF_ERROR(ValidateLocalFileId(ir.file_id, valid_local_ids));
    SV_ASSIGN_OR_RETURN(ir.start_line, mr.U32());
    SV_ASSIGN_OR_RETURN(ir.end_line, mr.U32());
    SV_ASSIGN_OR_RETURN(ir.start_offset, mr.U32());
    SV_ASSIGN_OR_RETURN(ir.end_offset, mr.U32());
    out.inactive_ranges.push_back(ir);
  }

  // diagnostics
  SV_ASSIGN_OR_RETURN(const uint32_t ndiag, mr.U32());
  SV_RETURN_IF_ERROR(mr.CheckCount(ndiag, 41u, "diagnostic"));
  std::vector<Diagnostic> decoded_diags;
  if (out_diagnostics != nullptr) {
    decoded_diags.reserve(ndiag);
  }
  for (uint32_t i = 0; i < ndiag; ++i) {
    Diagnostic d;
    SV_ASSIGN_OR_RETURN(const uint8_t sev_raw, mr.U8());
    SV_ASSIGN_OR_RETURN(d.severity, ParseDiagnosticSeverity(sev_raw));
    SV_ASSIGN_OR_RETURN(const uint16_t code_raw, mr.U16());
    SV_ASSIGN_OR_RETURN(d.code, ParseDiagnosticCode(code_raw));
    SV_ASSIGN_OR_RETURN(d.message, mr.Str());
    SV_ASSIGN_OR_RETURN(d.span, mr.DiagSpan());
    SV_RETURN_IF_ERROR(ValidateLocalFileId(d.span.file_id, valid_local_ids));

    SV_ASSIGN_OR_RETURN(const uint32_t nnotes, mr.U32());
    SV_RETURN_IF_ERROR(mr.CheckCount(nnotes, 32u, "diagnostic note"));
    d.notes.reserve(nnotes);
    for (uint32_t j = 0; j < nnotes; ++j) {
      DiagnosticNote note;
      SV_ASSIGN_OR_RETURN(note.message, mr.Str());
      SV_ASSIGN_OR_RETURN(note.span, mr.DiagSpan());
      SV_RETURN_IF_ERROR(ValidateLocalFileId(note.span.file_id, valid_local_ids));
      d.notes.push_back(std::move(note));
    }
    SV_ASSIGN_OR_RETURN(d.suggestions, mr.StrVec());
    SV_ASSIGN_OR_RETURN(d.promoted_from_warning, mr.Bool());
    SV_ASSIGN_OR_RETURN(d.demoted_from_error, mr.Bool());
    if (out_diagnostics != nullptr) {
      decoded_diags.push_back(std::move(d));
    }
  }

  SV_RETURN_IF_ERROR(mr.ExpectEof("preprocessed_unit"));

  // Stage 4: Validation succeeded completely — commit files into `sm` and remap IDs.
  std::unordered_map<std::string, uint32_t> existing_paths;
  existing_paths.reserve(sm.Files().size() + file_entries.size());
  for (const syntax::SourceFile& sf : sm.Files()) {
    existing_paths.try_emplace(sf.path, sf.id);
  }

  std::unordered_map<uint32_t, uint32_t> file_remap;
  file_remap.reserve(file_entries.size());
  for (auto& [local_id, path] : file_entries) {
    uint32_t mapped_id = 0u;
    if (const auto it = existing_paths.find(path); it != existing_paths.end()) {
      mapped_id = it->second;
    } else {
      mapped_id = sm.AddBuffer(path, {});
      existing_paths.emplace(std::move(path), mapped_id);
    }
    file_remap.emplace(local_id, mapped_id);
  }

  for (syntax::Token& tok : out.tokens) {
    RemapLocInPlace(tok.loc, file_remap);
  }
  for (syntax::ProtectedRegionInfo& pr : out.protected_regions) {
    pr.file_id = MapFileId(pr.file_id, file_remap);
  }
  for (syntax::MacroDef& md : out.macro_defs) {
    RemapLocInPlace(md.def_loc, file_remap);
  }
  for (syntax::MacroRef& mref : out.macro_refs) {
    RemapLocInPlace(mref.call_loc, file_remap);
    RemapLocInPlace(mref.call_end_loc, file_remap);
    RemapLocInPlace(mref.def_loc, file_remap);
  }
  for (syntax::InactiveRange& ir : out.inactive_ranges) {
    ir.file_id = MapFileId(ir.file_id, file_remap);
  }
  if (out_diagnostics != nullptr) {
    for (Diagnostic& d : decoded_diags) {
      d.span.file_id = MapFileId(d.span.file_id, file_remap);
      for (DiagnosticNote& note : d.notes) {
        note.span.file_id = MapFileId(note.span.file_id, file_remap);
      }
    }
    *out_diagnostics = std::move(decoded_diags);
  }

  return out;
}

Result<std::vector<uint8_t>> EncodeInterfaceSummarySection(
    const syntax::ReducedInterfaceSummary& bmi) {
  UnitWriter w;
  w.U32(kInterfaceSummaryBlobVersion);
  w.U64(bmi.interface_hash.lo);
  w.U64(bmi.interface_hash.hi);
  SV_RETURN_IF_ERROR(w.StrVec(bmi.defined_packages));
  SV_RETURN_IF_ERROR(w.StrVec(bmi.imported_packages));
  SV_RETURN_IF_ERROR(w.StrVec(bmi.defined_units));
  SV_RETURN_IF_ERROR(w.StrVec(bmi.referenced_units));
  SV_RETURN_IF_ERROR(w.StrVec(bmi.included_files));
  w.Bool(bmi.had_errors);

  SV_RETURN_IF_ERROR(CheckU32Count(bmi.module_interface_hashes.size(), "module_interface_hashes"));
  w.U32(static_cast<uint32_t>(bmi.module_interface_hashes.size()));
  for (const auto& [name, hash] : bmi.module_interface_hashes) {
    SV_RETURN_IF_ERROR(w.Str(name));
    w.U64(hash.lo);
    w.U64(hash.hi);
  }

  SV_RETURN_IF_ERROR(
      CheckU32Count(bmi.package_interface_hashes.size(), "package_interface_hashes"));
  w.U32(static_cast<uint32_t>(bmi.package_interface_hashes.size()));
  for (const auto& [name, hash] : bmi.package_interface_hashes) {
    SV_RETURN_IF_ERROR(w.Str(name));
    w.U64(hash.lo);
    w.U64(hash.hi);
  }

  return std::move(w.Data());
}

Result<syntax::ReducedInterfaceSummary> DecodeInterfaceSummarySection(
    std::span<const uint8_t> sec_bytes) {
  UnitReader r(sec_bytes);
  SV_ASSIGN_OR_RETURN(const uint32_t version, r.U32());
  if (version != kInterfaceSummaryBlobVersionV1 && version != kInterfaceSummaryBlobVersion) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo,
                    sv::Format("unsupported .svdb interface_summary blob version {}", version)));
  }
  syntax::ReducedInterfaceSummary bmi;
  SV_ASSIGN_OR_RETURN(bmi.interface_hash.lo, r.U64());
  SV_ASSIGN_OR_RETURN(bmi.interface_hash.hi, r.U64());
  SV_ASSIGN_OR_RETURN(bmi.defined_packages, r.StrVec());
  SV_ASSIGN_OR_RETURN(bmi.imported_packages, r.StrVec());
  SV_ASSIGN_OR_RETURN(bmi.defined_units, r.StrVec());
  SV_ASSIGN_OR_RETURN(bmi.referenced_units, r.StrVec());
  SV_ASSIGN_OR_RETURN(bmi.included_files, r.StrVec());
  SV_ASSIGN_OR_RETURN(bmi.had_errors, r.Bool());

  if (version >= kInterfaceSummaryBlobVersion) {
    SV_ASSIGN_OR_RETURN(const uint32_t nmods, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(nmods, 20u, "module_interface_hashes"));
    bmi.module_interface_hashes.reserve(nmods);
    std::unordered_set<std::string> seen_mods;
    seen_mods.reserve(nmods);
    for (uint32_t i = 0; i < nmods; ++i) {
      SV_ASSIGN_OR_RETURN(std::string name, r.Str());
      if (name.empty()) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "empty module key in .svdb interface_summary section"));
      }
      if (!seen_mods.insert(name).second) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo,
            sv::Format("duplicate module key '{}' in .svdb interface_summary section", name)));
      }
      StableHash128 h{};
      SV_ASSIGN_OR_RETURN(h.lo, r.U64());
      SV_ASSIGN_OR_RETURN(h.hi, r.U64());
      bmi.module_interface_hashes.emplace_back(std::move(name), h);
    }

    SV_ASSIGN_OR_RETURN(const uint32_t npkgs, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(npkgs, 20u, "package_interface_hashes"));
    bmi.package_interface_hashes.reserve(npkgs);
    std::unordered_set<std::string> seen_pkgs;
    seen_pkgs.reserve(npkgs);
    for (uint32_t i = 0; i < npkgs; ++i) {
      SV_ASSIGN_OR_RETURN(std::string name, r.Str());
      if (name.empty()) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "empty package key in .svdb interface_summary section"));
      }
      if (!seen_pkgs.insert(name).second) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo,
            sv::Format("duplicate package key '{}' in .svdb interface_summary section", name)));
      }
      StableHash128 h{};
      SV_ASSIGN_OR_RETURN(h.lo, r.U64());
      SV_ASSIGN_OR_RETURN(h.hi, r.U64());
      bmi.package_interface_hashes.emplace_back(std::move(name), h);
    }
  }

  SV_RETURN_IF_ERROR(r.ExpectEof("interface_summary"));
  return bmi;
}

}  // namespace detail

Result<syntax::ReducedInterfaceSummary> MappedSvdbView::ReadInterfaceSummary() const {
  const SectionDesc* sec = FindSection(SectionKind::kInterfaceSummary);
  if (sec == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, ".svdb container has no interface_summary section"));
  }
  const std::span<const uint8_t> payload =
      file_.Data().subspan(static_cast<size_t>(sec->offset), static_cast<size_t>(sec->byte_length));
  if (!all_sections_verified_) {
    const uint64_t actual = detail::ComputeSectionChecksum(payload, header_.flags);
    if (actual != sec->checksum) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, ".svdb interface_summary section checksum mismatch"));
    }
  }
  return detail::DecodeInterfaceSummarySection(payload);
}

Result<syntax::PreprocessOutput> MappedSvdbView::ReadPreprocessedUnit(
    syntax::SourceManager& sm, std::vector<Diagnostic>* out_diagnostics) const {
  const SectionDesc* sec = FindSection(SectionKind::kPreprocessedUnit);
  if (sec == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, ".svdb container has no preprocessed_unit section"));
  }
  const std::span<const uint8_t> payload =
      file_.Data().subspan(static_cast<size_t>(sec->offset), static_cast<size_t>(sec->byte_length));
  if (!all_sections_verified_) {
    const uint64_t actual = detail::ComputeSectionChecksum(payload, header_.flags);
    if (actual != sec->checksum) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, ".svdb preprocessed_unit section checksum mismatch"));
    }
  }
  return detail::DecodePreprocessedUnitSection(payload, sm, out_diagnostics);
}

}  // namespace sv::db
