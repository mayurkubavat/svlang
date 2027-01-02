/// @file
/// @brief Binary `.svdb` v3 container encoder, v2/v3 decoder, validator, header inspector,
///        and zero-copy `MappedSvdbView`.

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <fstream>
#include <limits>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "sv/base/format.hpp"
#include "sv/base/hash.hpp"
#include "sv/base/json.hpp"
#include "sv/base/logic4.hpp"
#include "sv/base/mmap.hpp"
#include "sv/db/svdb.hpp"
#include "sv/spine/canonical_path.hpp"
#include "sv/spine/overlay.hpp"
#include "svdb_internal.hpp"

namespace sv::db {

namespace {

using detail::Fnv1a64Hasher;
constexpr uint32_t kMaxSectionCount = 16u;
constexpr uint32_t kMaxJsonDepth = 32u;
constexpr std::string_view kSvdbV3ContentDomain = "sv.svdb.v3.content";

[[nodiscard]] uint64_t Fnv1a64(std::span<const uint8_t> data) noexcept {
  Fnv1a64Hasher hasher;
  hasher.Update(data);
  return hasher.Finish();
}

[[nodiscard]] uint64_t ComputeHeaderChecksum(std::span<const uint8_t> header_bytes,
                                             uint32_t header_flags) noexcept {
  constexpr std::array<uint8_t, 8> kZeros{};
  if ((header_flags & kSvdbFlagBlake3) != 0u) {
    Blake3Hasher hasher;
    hasher.Update(header_bytes.subspan(0u, 48u));
    hasher.Update(kZeros);
    hasher.Update(header_bytes.subspan(56u, 8u));
    return hasher.Finalize128().lo;
  }
  Fnv1a64Hasher hasher;
  // Hash all 64 header bytes with the 8-byte header_checksum slot [48..56) zeroed.
  hasher.Update(header_bytes.subspan(0u, 48u));
  hasher.Update(kZeros);
  hasher.Update(header_bytes.subspan(56u, 8u));
  return hasher.Finish();
}

[[nodiscard]] std::string FormatHex64(uint64_t value) {
  static constexpr std::string_view kHex = "0123456789abcdef";
  std::string out(18u, '0');
  out[0] = '0';
  out[1] = 'x';
  for (size_t i = 0; i < 16u; ++i) {
    const auto shift = static_cast<uint32_t>((15u - i) * 4u);
    out[2u + i] = kHex[(value >> shift) & 0x0fULL];
  }
  return out;
}

using sv::base::EscapeJson;

class Writer {
 public:
  void Reserve(size_t n) { buf_.reserve(n); }
  void U8(uint8_t v) { buf_.push_back(v); }
  void Bool(bool v) { U8(v ? 1u : 0u); }

  void U32(uint32_t v) {
    for (uint32_t i = 0; i < 4u; ++i) {
      buf_.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xffu));
    }
  }

  void U64(uint64_t v) {
    for (uint32_t i = 0; i < 8u; ++i) {
      buf_.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xffu));
    }
  }

  void I64(int64_t v) { U64(static_cast<uint64_t>(v)); }
  void F64(double v) { U64(std::bit_cast<uint64_t>(v)); }

  void Bytes(std::span<const uint8_t> data) { buf_.insert(buf_.end(), data.begin(), data.end()); }

  Status Str(std::string_view s) {
    if (s.size() > std::numeric_limits<uint32_t>::max()) {
      return std::unexpected(Error::Make(ErrorCode::kResourceLimit,
                                         ".svdb string exceeds 32-bit length encoding limit"));
    }
    U32(static_cast<uint32_t>(s.size()));
    for (const char c : s) {
      buf_.push_back(static_cast<uint8_t>(static_cast<unsigned char>(c)));
    }
    return OkStatus();
  }

  Status StrVec(const std::vector<std::string>& items) {
    if (items.size() > std::numeric_limits<uint32_t>::max()) {
      return std::unexpected(Error::Make(ErrorCode::kResourceLimit,
                                         ".svdb string vector exceeds 32-bit length limit"));
    }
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

  void Logic(const Logic4& lv) {
    const uint32_t width = lv.Width();
    const auto val_words = lv.ValWords();
    const auto xz_words = lv.XzWords();
    U32(width);
    Bool(lv.IsSigned());
    const auto word_count = static_cast<uint32_t>(val_words.size());
    U32(word_count);
    for (uint32_t i = 0; i < word_count; ++i) {
      U32(val_words[i]);
    }
    for (uint32_t i = 0; i < word_count; ++i) {
      U32(i < xz_words.size() ? xz_words[i] : 0u);
    }
  }

  Status ByteVec(std::span<const uint8_t> data) {
    if (data.size() > std::numeric_limits<uint32_t>::max()) {
      return std::unexpected(Error::Make(ErrorCode::kResourceLimit,
                                         ".svdb byte blob exceeds 32-bit length encoding limit"));
    }
    U32(static_cast<uint32_t>(data.size()));
    Bytes(data);
    return OkStatus();
  }

  void Align() {
    const size_t rem = buf_.size() % kSvdbAlignment;
    if (rem != 0u) {
      buf_.insert(buf_.end(), kSvdbAlignment - rem, 0u);
    }
  }

  [[nodiscard]] std::vector<uint8_t>& Data() noexcept { return buf_; }
  [[nodiscard]] const std::vector<uint8_t>& Data() const noexcept { return buf_; }

 private:
  std::vector<uint8_t> buf_;
};

class Reader {
 public:
  explicit Reader(std::span<const uint8_t> data) noexcept : data_(data) {}

  [[nodiscard]] size_t Remaining() const noexcept { return data_.size() - pos_; }
  [[nodiscard]] size_t Position() const noexcept { return pos_; }

  [[nodiscard]] Status CheckCount(uint32_t count, size_t min_elem_bytes,
                                  std::string_view what) const {
    if (min_elem_bytes == 0u) {
      return OkStatus();
    }
    const size_t max_possible = Remaining() / min_elem_bytes;
    if (static_cast<size_t>(count) > max_possible) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, sv::Format(".svdb truncated or corrupt {} count ({})", what, count)));
    }
    return OkStatus();
  }

  [[nodiscard]] Result<uint8_t> U8() {
    if (Remaining() < 1u) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated .svdb stream (u8)"));
    }
    return data_[pos_++];
  }

  [[nodiscard]] Result<bool> Bool() {
    SV_ASSIGN_OR_RETURN(const uint8_t b, U8());
    if (b > 1u) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb boolean byte ({})", b)));
    }
    return b == 1u;
  }

  [[nodiscard]] Result<uint32_t> U32() {
    if (Remaining() < 4u) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated .svdb stream (u32)"));
    }
    uint32_t v = 0;
    for (uint32_t i = 0; i < 4u; ++i) {
      v |= static_cast<uint32_t>(data_[pos_++]) << (i * 8u);
    }
    return v;
  }

  [[nodiscard]] Result<uint64_t> U64() {
    if (Remaining() < 8u) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated .svdb stream (u64)"));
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

  [[nodiscard]] Result<std::string> Str() {
    SV_ASSIGN_OR_RETURN(const uint32_t n, U32());
    if (static_cast<size_t>(n) > Remaining()) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated .svdb stream (str)"));
    }
    if (n == 0u) {
      return std::string{};
    }
    std::string out(n, '\0');
    for (uint32_t i = 0; i < n; ++i) {
      out[i] = static_cast<char>(data_[pos_ + i]);
    }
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

  [[nodiscard]] Result<Logic4> Logic() {
    SV_ASSIGN_OR_RETURN(const uint32_t width, U32());
    SV_ASSIGN_OR_RETURN(const bool is_signed, Bool());
    SV_ASSIGN_OR_RETURN(const uint32_t word_count, U32());
    if (width == 0u || static_cast<size_t>(word_count) != WordCount(width)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "invalid .svdb Logic4 width or word count"));
    }
    SV_RETURN_IF_ERROR(CheckCount(word_count, 8u, "Logic4 words"));
    std::vector<uint32_t> val_words;
    std::vector<uint32_t> xz_words;
    val_words.reserve(word_count);
    xz_words.reserve(word_count);
    for (uint32_t i = 0; i < word_count; ++i) {
      SV_ASSIGN_OR_RETURN(const uint32_t w, U32());
      val_words.push_back(w);
    }
    for (uint32_t i = 0; i < word_count; ++i) {
      SV_ASSIGN_OR_RETURN(const uint32_t w, U32());
      xz_words.push_back(w);
    }
    return Logic4::FromPlanes(width, is_signed, std::move(val_words), std::move(xz_words));
  }

  [[nodiscard]] Result<std::vector<uint8_t>> ByteVec() {
    SV_ASSIGN_OR_RETURN(const uint32_t n, U32());
    if (static_cast<size_t>(n) > Remaining()) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated .svdb stream (bytes)"));
    }
    std::vector<uint8_t> out(data_.begin() + static_cast<ptrdiff_t>(pos_),
                             data_.begin() + static_cast<ptrdiff_t>(pos_ + n));
    pos_ += n;
    return out;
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

// Strict enum parsers preventing UB casts from corrupted binary bytes.
[[nodiscard]] Result<SectionKind> ParseSectionKind(uint32_t raw) {
  switch (raw) {
    case 1u:
      return SectionKind::kMetadata;
    case 2u:
      return SectionKind::kDesignGraph;
    case 3u:
      return SectionKind::kOverlays;
    case 4u:
      return SectionKind::kRtlNetlist;
    case 5u:
      return SectionKind::kPowerIntent;
    case 6u:
      return SectionKind::kCausalTrace;
    case 7u:
      return SectionKind::kSidecars;
    case 8u:
      return SectionKind::kLogicalLibraries;
    case 9u:
      return SectionKind::kPreprocessedUnit;
    case 10u:
      return SectionKind::kInterfaceSummary;
    case 11u:
      return SectionKind::kSemaPartition;
    default:
      return std::unexpected(
          Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb section kind ({})", raw)));
  }
}

[[nodiscard]] Result<LibraryDepKind> ParseLibraryDepKind(uint8_t raw) {
  switch (raw) {
    case 1u:
      return LibraryDepKind::kPackageImport;
    case 2u:
      return LibraryDepKind::kCellInstantiation;
    case 3u:
      return LibraryDepKind::kIncludeFile;
    default:
      return std::unexpected(
          Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb LibraryDepKind ({})", raw)));
  }
}

[[nodiscard]] Result<spine::EntityKind> ParseEntityKind(uint8_t raw) {
  if (raw > static_cast<uint8_t>(spine::EntityKind::kCustom)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb EntityKind ({})", raw)));
  }
  return static_cast<spine::EntityKind>(raw);
}

[[nodiscard]] Result<spine::LayerPrecedence> ParseLayerPrecedence(uint8_t raw) {
  if (raw > static_cast<uint8_t>(spine::LayerPrecedence::kWhatIfOverride)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb LayerPrecedence ({})", raw)));
  }
  return static_cast<spine::LayerPrecedence>(raw);
}

[[nodiscard]] Result<ir_rtl::ValueKind> ParseValueKind(uint8_t raw) {
  if (raw > static_cast<uint8_t>(ir_rtl::ValueKind::kAnyConst)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb ValueKind ({})", raw)));
  }
  return static_cast<ir_rtl::ValueKind>(raw);
}

[[nodiscard]] Result<ir_rtl::NetOp> ParseNetOp(uint8_t raw) {
  if (raw > static_cast<uint8_t>(ir_rtl::NetOp::kIsUnknown)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb NetOp ({})", raw)));
  }
  return static_cast<ir_rtl::NetOp>(raw);
}

[[nodiscard]] Result<ir_rtl::Edge> ParseEdge(uint8_t raw) {
  if (raw > static_cast<uint8_t>(ir_rtl::Edge::kNegedge)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb Edge ({})", raw)));
  }
  return static_cast<ir_rtl::Edge>(raw);
}

[[nodiscard]] Result<syntax::PortDir> ParsePortDir(uint8_t raw) {
  if (raw > static_cast<uint8_t>(syntax::PortDir::kRef)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb PortDir ({})", raw)));
  }
  return static_cast<syntax::PortDir>(raw);
}

[[nodiscard]] Result<ir_rtl::CheckKind> ParseCheckKind(uint8_t raw) {
  if (raw > static_cast<uint8_t>(ir_rtl::CheckKind::kCover)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb CheckKind ({})", raw)));
  }
  return static_cast<ir_rtl::CheckKind>(raw);
}

[[nodiscard]] Result<ir_power::ClampValue> ParseClampValue(uint8_t raw) {
  if (raw > static_cast<uint8_t>(ir_power::ClampValue::kAny)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb ClampValue ({})", raw)));
  }
  return static_cast<ir_power::ClampValue>(raw);
}

[[nodiscard]] Result<ir_power::IsolationSense> ParseIsolationSense(uint8_t raw) {
  if (raw > static_cast<uint8_t>(ir_power::IsolationSense::kLow)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb IsolationSense ({})", raw)));
  }
  return static_cast<ir_power::IsolationSense>(raw);
}

[[nodiscard]] Result<ir_power::PowerStateKind> ParsePowerStateKind(uint8_t raw) {
  if (raw > static_cast<uint8_t>(ir_power::PowerStateKind::kPartialOn)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb PowerStateKind ({})", raw)));
  }
  return static_cast<ir_power::PowerStateKind>(raw);
}

// Lightweight RFC 8259 JSON key extractor for `OverlayRegistry::DumpEntityOverlaysJson`.
// Extracts every `(schema, property)` pair so we can query `ExplainValueSource`
// and preserve full typed `OverlayValue` variants plus shadowed opinion provenance.
class OverlayJsonKeyScanner {
 public:
  explicit OverlayJsonKeyScanner(std::string_view json) noexcept : json_(json) {}

  [[nodiscard]] Result<std::vector<std::pair<std::string, std::string>>> ExtractSchemaProperties() {
    std::vector<std::pair<std::string, std::string>> pairs;
    SkipWs();
    SV_RETURN_IF_ERROR(ExpectChar('{'));
    SkipWs();
    if (ConsumeChar('}')) {
      return pairs;
    }
    while (true) {
      SkipWs();
      SV_ASSIGN_OR_RETURN(std::string top_key, ParseString());
      SkipWs();
      SV_RETURN_IF_ERROR(ExpectChar(':'));
      SkipWs();
      if (top_key == "schemas") {
        SV_RETURN_IF_ERROR(ParseSchemasObject(pairs));
      } else {
        SV_RETURN_IF_ERROR(SkipValue(0u));
      }
      SkipWs();
      if (ConsumeChar(',')) {
        continue;
      }
      if (ConsumeChar('}')) {
        break;
      }
      return std::unexpected(Error::Make(ErrorCode::kInternal, "malformed overlay JSON object"));
    }
    return pairs;
  }

 private:
  void SkipWs() noexcept {
    while (pos_ < json_.size()) {
      const char ch = json_[pos_];
      if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
        ++pos_;
      } else {
        break;
      }
    }
  }

  [[nodiscard]] bool ConsumeChar(char expected) noexcept {
    if (pos_ < json_.size() && json_[pos_] == expected) {
      ++pos_;
      return true;
    }
    return false;
  }

  [[nodiscard]] Status ExpectChar(char expected) noexcept {
    if (!ConsumeChar(expected)) {
      return std::unexpected(Error::Make(ErrorCode::kInternal, "unexpected token in overlay JSON"));
    }
    return OkStatus();
  }

  [[nodiscard]] static int HexDigit(char c) noexcept {
    if (c >= '0' && c <= '9') {
      return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
      return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
      return 10 + (c - 'A');
    }
    return -1;
  }

  [[nodiscard]] Result<std::string> ParseString() {
    SV_RETURN_IF_ERROR(ExpectChar('"'));
    std::string out;
    while (pos_ < json_.size()) {
      const char ch = json_[pos_++];
      if (ch == '"') {
        return out;
      }
      if (ch != '\\') {
        out.push_back(ch);
        continue;
      }
      if (pos_ >= json_.size()) {
        return std::unexpected(
            Error::Make(ErrorCode::kInternal, "unterminated escape in overlay JSON string"));
      }
      const char esc = json_[pos_++];
      switch (esc) {
        case '"':
        case '\\':
        case '/':
          out.push_back(esc);
          break;
        case 'b':
          out.push_back('\b');
          break;
        case 'f':
          out.push_back('\f');
          break;
        case 'n':
          out.push_back('\n');
          break;
        case 'r':
          out.push_back('\r');
          break;
        case 't':
          out.push_back('\t');
          break;
        case 'u': {
          if (pos_ + 4u > json_.size()) {
            return std::unexpected(
                Error::Make(ErrorCode::kInternal, "truncated \\u escape in overlay JSON"));
          }
          uint32_t cp = 0;
          for (size_t i = 0; i < 4u; ++i) {
            const int d = HexDigit(json_[pos_++]);
            if (d < 0) {
              return std::unexpected(
                  Error::Make(ErrorCode::kInternal, "invalid hex digit in overlay JSON \\u"));
            }
            cp = (cp << 4u) | static_cast<uint32_t>(d);
          }
          if (cp < 0x80u) {
            out.push_back(static_cast<char>(cp));
          } else if (cp < 0x800u) {
            out.push_back(static_cast<char>(0xc0u | (cp >> 6u)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3fu)));
          } else {
            out.push_back(static_cast<char>(0xe0u | (cp >> 12u)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3fu)));
          }
          break;
        }
        default:
          return std::unexpected(
              Error::Make(ErrorCode::kInternal, "unsupported escape in overlay JSON"));
      }
    }
    return std::unexpected(Error::Make(ErrorCode::kInternal, "unterminated overlay JSON string"));
  }

  [[nodiscard]] Status ParseSchemasObject(std::vector<std::pair<std::string, std::string>>& pairs) {
    SV_RETURN_IF_ERROR(ExpectChar('{'));
    SkipWs();
    if (ConsumeChar('}')) {
      return OkStatus();
    }
    while (true) {
      SkipWs();
      SV_ASSIGN_OR_RETURN(std::string schema_name, ParseString());
      SkipWs();
      SV_RETURN_IF_ERROR(ExpectChar(':'));
      SkipWs();
      SV_RETURN_IF_ERROR(ExpectChar('{'));
      SkipWs();
      if (!ConsumeChar('}')) {
        while (true) {
          SkipWs();
          SV_ASSIGN_OR_RETURN(std::string prop_name, ParseString());
          SkipWs();
          SV_RETURN_IF_ERROR(ExpectChar(':'));
          SkipWs();
          SV_RETURN_IF_ERROR(SkipValue(0u));
          pairs.emplace_back(schema_name, std::move(prop_name));
          SkipWs();
          if (ConsumeChar(',')) {
            continue;
          }
          if (ConsumeChar('}')) {
            break;
          }
          return std::unexpected(
              Error::Make(ErrorCode::kInternal, "malformed property map in overlay JSON"));
        }
      }
      SkipWs();
      if (ConsumeChar(',')) {
        continue;
      }
      if (ConsumeChar('}')) {
        break;
      }
      return std::unexpected(
          Error::Make(ErrorCode::kInternal, "malformed schemas map in overlay JSON"));
    }
    return OkStatus();
  }

  [[nodiscard]] Status SkipValue(uint32_t depth) {
    if (depth > kMaxJsonDepth) {
      return std::unexpected(Error::Make(ErrorCode::kInternal, "overlay JSON nesting too deep"));
    }
    SkipWs();
    if (pos_ >= json_.size()) {
      return std::unexpected(Error::Make(ErrorCode::kInternal, "unexpected EOF in overlay JSON"));
    }
    const char ch = json_[pos_];
    if (ch == '"') {
      SV_ASSIGN_OR_RETURN(auto unused, ParseString());
      (void)unused;
      return OkStatus();
    }
    if (ch == '[') {
      ++pos_;
      SkipWs();
      if (ConsumeChar(']')) {
        return OkStatus();
      }
      while (true) {
        SV_RETURN_IF_ERROR(SkipValue(depth + 1u));
        SkipWs();
        if (ConsumeChar(',')) {
          continue;
        }
        if (ConsumeChar(']')) {
          return OkStatus();
        }
        return std::unexpected(
            Error::Make(ErrorCode::kInternal, "malformed array in overlay JSON"));
      }
    }
    if (ch == '{') {
      ++pos_;
      SkipWs();
      if (ConsumeChar('}')) {
        return OkStatus();
      }
      while (true) {
        SkipWs();
        SV_ASSIGN_OR_RETURN(auto unused_key, ParseString());
        (void)unused_key;
        SkipWs();
        SV_RETURN_IF_ERROR(ExpectChar(':'));
        SV_RETURN_IF_ERROR(SkipValue(depth + 1u));
        SkipWs();
        if (ConsumeChar(',')) {
          continue;
        }
        if (ConsumeChar('}')) {
          return OkStatus();
        }
        return std::unexpected(
            Error::Make(ErrorCode::kInternal, "malformed object in overlay JSON"));
      }
    }
    // Primitive literal (number, true, false, null).
    const size_t start = pos_;
    while (pos_ < json_.size()) {
      const char c = json_[pos_];
      if (c == ',' || c == ']' || c == '}' || c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        break;
      }
      ++pos_;
    }
    if (pos_ == start) {
      return std::unexpected(Error::Make(ErrorCode::kInternal, "empty primitive in overlay JSON"));
    }
    return OkStatus();
  }

  std::string_view json_;
  size_t pos_ = 0;
};

using detail::SectionPayload;

struct ParsedSectionEntry {
  SectionKind kind = SectionKind::kMetadata;
  uint32_t flags = 0;
  uint64_t offset = 0;
  uint64_t byte_length = 0;
  uint64_t checksum = 0;
};

struct MetadataPayload {
  std::string producer;
  uint64_t source_tree_hash = 0;
  uint64_t entity_count = 0;
  uint64_t sidecar_count = 0;
  uint64_t trace_count = 0;
};

struct ParsedContainer {
  uint32_t format_version = 0;
  uint32_t flags = 0;
  StableHash128 content_digest{};
  uint64_t total_bytes = 0;
  uint64_t section_table_offset = 0;
  std::vector<ParsedSectionEntry> sections;

  [[nodiscard]] const ParsedSectionEntry* Find(SectionKind kind) const noexcept {
    for (const ParsedSectionEntry& entry : sections) {
      if (entry.kind == kind) {
        return &entry;
      }
    }
    return nullptr;
  }
};

// =============================================================================
// Section Encoders
// =============================================================================

[[nodiscard]] Result<std::vector<uint8_t>> EncodeMetadata(const SvdbSnapshot& snapshot) {
  Writer w;
  SV_RETURN_IF_ERROR(w.Str(snapshot.producer));
  w.U64(snapshot.source_tree_hash);
  w.U64(static_cast<uint64_t>(snapshot.graph.EntityCount()));
  w.U64(static_cast<uint64_t>(snapshot.sidecars.size()));
  w.U64(static_cast<uint64_t>(snapshot.traces.size()));
  return std::move(w.Data());
}

[[nodiscard]] Result<std::vector<uint8_t>> EncodeDesignGraph(const spine::DesignGraph& graph) {
  Writer w;
  const size_t entity_count = graph.EntityCount();
  if (entity_count > std::numeric_limits<uint32_t>::max()) {
    return std::unexpected(
        Error::Make(ErrorCode::kResourceLimit, ".svdb entity count exceeds 32-bit limit"));
  }
  w.U32(static_cast<uint32_t>(entity_count));
  for (size_t i = 0; i < entity_count; ++i) {
    const spine::EntityRecord* rec = graph.GetEntity(EntityId(static_cast<uint32_t>(i)));
    if (rec == nullptr) {
      return std::unexpected(
          Error::Make(ErrorCode::kInternal, "null EntityRecord during .svdb serialization"));
    }
    w.U32(rec->parent.raw);
    w.U8(static_cast<uint8_t>(rec->kind));
    SV_RETURN_IF_ERROR(w.Str(rec->name));
    SV_RETURN_IF_ERROR(w.Str(rec->path.Str()));
    w.U32(rec->width);
    w.Bool(rec->is_signed);
    SV_RETURN_IF_ERROR(w.Str(rec->domain_tag));
    w.Loc(rec->loc);
  }

  // Canonicalize edge order for deterministic CAS content_digest and round-trip idempotency.
  std::vector<spine::EdgeRecord> edges = graph.Edges();
  std::ranges::sort(edges, [](const spine::EdgeRecord& a, const spine::EdgeRecord& b) {
    return std::tie(a.src.raw, a.dst.raw, a.kind) < std::tie(b.src.raw, b.dst.raw, b.kind);
  });
  const auto dup =
      std::ranges::unique(edges, [](const spine::EdgeRecord& a, const spine::EdgeRecord& b) {
        return a.src == b.src && a.dst == b.dst && a.kind == b.kind;
      });
  edges.erase(dup.begin(), dup.end());

  if (edges.size() > std::numeric_limits<uint32_t>::max()) {
    return std::unexpected(
        Error::Make(ErrorCode::kResourceLimit, ".svdb edge count exceeds 32-bit limit"));
  }
  w.U32(static_cast<uint32_t>(edges.size()));
  for (const spine::EdgeRecord& e : edges) {
    w.U32(e.src.raw);
    w.U32(e.dst.raw);
    SV_RETURN_IF_ERROR(w.Str(e.kind));
  }

  return std::move(w.Data());
}

[[nodiscard]] Status EncodeOverlayValue(Writer& w, const spine::OverlayValue& val) {
  return std::visit(
      [&w](const auto& v) -> Status {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, bool>) {
          w.U8(0u);
          w.Bool(v);
          return OkStatus();
        } else if constexpr (std::is_same_v<T, int64_t>) {
          w.U8(1u);
          w.I64(v);
          return OkStatus();
        } else if constexpr (std::is_same_v<T, uint64_t>) {
          w.U8(2u);
          w.U64(v);
          return OkStatus();
        } else if constexpr (std::is_same_v<T, double>) {
          w.U8(3u);
          w.F64(v);
          return OkStatus();
        } else if constexpr (std::is_same_v<T, std::string>) {
          w.U8(4u);
          return w.Str(v);
        } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
          w.U8(5u);
          return w.StrVec(v);
        }
      },
      val);
}

[[nodiscard]] Result<spine::OverlayValue> DecodeOverlayValue(Reader& r) {
  SV_ASSIGN_OR_RETURN(const uint8_t tag, r.U8());
  switch (tag) {
    case 0u: {
      SV_ASSIGN_OR_RETURN(const bool v, r.Bool());
      return spine::OverlayValue{v};
    }
    case 1u: {
      SV_ASSIGN_OR_RETURN(const int64_t v, r.I64());
      return spine::OverlayValue{v};
    }
    case 2u: {
      SV_ASSIGN_OR_RETURN(const uint64_t v, r.U64());
      return spine::OverlayValue{v};
    }
    case 3u: {
      SV_ASSIGN_OR_RETURN(const double v, r.F64());
      return spine::OverlayValue{v};
    }
    case 4u: {
      SV_ASSIGN_OR_RETURN(std::string v, r.Str());
      return spine::OverlayValue{std::move(v)};
    }
    case 5u: {
      SV_ASSIGN_OR_RETURN(std::vector<std::string> v, r.StrVec());
      return spine::OverlayValue{std::move(v)};
    }
    default:
      return std::unexpected(
          Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb OverlayValue tag ({})", tag)));
  }
}

[[nodiscard]] Result<std::vector<uint8_t>> EncodeOverlays(const spine::DesignGraph& graph) {
  const spine::OverlayRegistry& overlays = graph.Overlays();
  const auto& layers = overlays.Layers();
  if (layers.size() > std::numeric_limits<uint32_t>::max()) {
    return std::unexpected(
        Error::Make(ErrorCode::kResourceLimit, ".svdb overlay layer count exceeds 32-bit limit"));
  }

  Writer w;
  w.U32(static_cast<uint32_t>(layers.size()));
  for (const spine::OverlayLayer& layer : layers) {
    w.U32(layer.id.raw);
    SV_RETURN_IF_ERROR(w.Str(layer.name));
    w.U8(static_cast<uint8_t>(layer.precedence));
    SV_RETURN_IF_ERROR(w.Str(layer.source_uri));
  }

  struct FlatOpinion {
    EntityId entity = EntityId::Invalid();
    std::string schema;
    std::string property;
    spine::OverlayOpinion opinion;
  };
  std::vector<FlatOpinion> all_opinions;

  const size_t entity_count = graph.EntityCount();
  for (size_t i = 0; i < entity_count; ++i) {
    const EntityId eid(static_cast<uint32_t>(i));
    if (overlays.SchemasForEntity(eid).empty()) {
      continue;
    }
    const std::string ent_json = overlays.DumpEntityOverlaysJson(eid);
    OverlayJsonKeyScanner scanner(ent_json);
    SV_ASSIGN_OR_RETURN(auto schema_props, scanner.ExtractSchemaProperties());
    std::ranges::sort(schema_props);
    for (const auto& [schema, prop] : schema_props) {
      spine::ValueExplanation exp = overlays.ExplainValueSource(eid, schema, prop);
      std::vector<spine::OverlayOpinion> slot_ops;
      if (exp.winner.has_value()) {
        slot_ops.push_back(std::move(*exp.winner));
      }
      for (spine::OverlayOpinion& sh : exp.shadowed) {
        slot_ops.push_back(std::move(sh));
      }
      // Deterministic layer_id ascending order.
      std::ranges::sort(slot_ops,
                        [](const spine::OverlayOpinion& a, const spine::OverlayOpinion& b) {
                          return a.layer_id.raw < b.layer_id.raw;
                        });
      for (spine::OverlayOpinion& op : slot_ops) {
        all_opinions.push_back(FlatOpinion{
            .entity = eid,
            .schema = schema,
            .property = prop,
            .opinion = std::move(op),
        });
      }
    }
  }

  if (all_opinions.size() > std::numeric_limits<uint32_t>::max()) {
    return std::unexpected(
        Error::Make(ErrorCode::kResourceLimit, ".svdb overlay opinion count exceeds 32-bit limit"));
  }
  w.U32(static_cast<uint32_t>(all_opinions.size()));
  for (const FlatOpinion& item : all_opinions) {
    w.U32(item.entity.raw);
    SV_RETURN_IF_ERROR(w.Str(item.schema));
    SV_RETURN_IF_ERROR(w.Str(item.property));
    w.U32(item.opinion.layer_id.raw);
    SV_RETURN_IF_ERROR(EncodeOverlayValue(w, item.opinion.value));
    w.Loc(item.opinion.source_loc);
    SV_RETURN_IF_ERROR(w.Str(item.opinion.note));
  }

  return std::move(w.Data());
}

[[nodiscard]] Result<std::vector<uint8_t>> EncodeRtlNetlist(const ir_rtl::Netlist& nl) {
  SV_RETURN_IF_ERROR(nl.VerifyTopology());

  Writer w;
  SV_RETURN_IF_ERROR(w.Str(nl.top_name));

  // Values
  if (nl.values.size() > std::numeric_limits<uint32_t>::max()) {
    return std::unexpected(
        Error::Make(ErrorCode::kResourceLimit, ".svdb netlist values exceed 32-bit limit"));
  }
  w.U32(static_cast<uint32_t>(nl.values.size()));
  for (const ir_rtl::ValueNode& vn : nl.values) {
    w.U8(static_cast<uint8_t>(vn.kind));
    w.U8(static_cast<uint8_t>(vn.op));
    w.U32(vn.width);
    w.Bool(vn.is_signed);
    w.Bool(vn.four_state);
    w.Logic(vn.const_val);
    if (vn.args.size() > std::numeric_limits<uint32_t>::max()) {
      return std::unexpected(
          Error::Make(ErrorCode::kResourceLimit, ".svdb ValueNode args exceed 32-bit limit"));
    }
    w.U32(static_cast<uint32_t>(vn.args.size()));
    for (const ir_rtl::ValueId a : vn.args) {
      w.U32(a.raw);
    }
    w.U32(vn.slice_lo);
    w.U32(vn.slice_hi);
    w.U32(vn.state_id.raw);
    w.U32(vn.mem_id.raw);
    SV_RETURN_IF_ERROR(w.Str(vn.name));
    w.Loc(vn.loc);
  }

  // States
  w.U32(static_cast<uint32_t>(nl.states.size()));
  for (const ir_rtl::State& st : nl.states) {
    SV_RETURN_IF_ERROR(w.Str(st.name));
    w.U32(st.width);
    w.Bool(st.is_signed);
    w.Bool(st.four_state);
    w.Bool(st.is_latch);
    w.Bool(st.clock.has_value());
    if (st.clock.has_value()) {
      w.U32(st.clock->signal.raw);
      w.U8(static_cast<uint8_t>(st.clock->edge));
    }
    w.Bool(st.async_reset.has_value());
    if (st.async_reset.has_value()) {
      w.U32(st.async_reset->signal.raw);
      w.Bool(st.async_reset->active_high);
      w.U32(st.async_reset->value.raw);
    }
    w.Bool(st.init.has_value());
    if (st.init.has_value()) {
      w.Logic(*st.init);
    }
    w.U32(st.value_id.raw);
    w.U32(st.next.raw);
    w.Loc(st.loc);
  }

  // Memories
  w.U32(static_cast<uint32_t>(nl.memories.size()));
  for (const ir_rtl::Memory& mem : nl.memories) {
    SV_RETURN_IF_ERROR(w.Str(mem.name));
    w.U32(mem.addr_width);
    w.U32(mem.data_width);
    w.U32(mem.depth);
    w.U32(static_cast<uint32_t>(mem.writes.size()));
    for (const ir_rtl::MemWritePort& wp : mem.writes) {
      w.Bool(wp.clock.has_value());
      if (wp.clock.has_value()) {
        w.U32(wp.clock->signal.raw);
        w.U8(static_cast<uint8_t>(wp.clock->edge));
      }
      w.U32(wp.enable.raw);
      w.U32(wp.addr.raw);
      w.U32(wp.data.raw);
      w.Loc(wp.loc);
    }
    w.U32(static_cast<uint32_t>(mem.init.size()));
    for (const std::optional<Logic4>& entry : mem.init) {
      w.Bool(entry.has_value());
      if (entry.has_value()) {
        w.Logic(*entry);
      }
    }
    w.Loc(mem.loc);
  }

  // Ports
  w.U32(static_cast<uint32_t>(nl.ports.size()));
  for (const ir_rtl::TopPort& p : nl.ports) {
    SV_RETURN_IF_ERROR(w.Str(p.name));
    w.U8(static_cast<uint8_t>(p.dir));
    w.U32(p.width);
    w.Bool(p.is_signed);
    w.Bool(p.four_state);
    w.U32(p.value.raw);
    w.Loc(p.loc);
  }

  // Checks
  w.U32(static_cast<uint32_t>(nl.checks.size()));
  for (const ir_rtl::Check& c : nl.checks) {
    w.U8(static_cast<uint8_t>(c.kind));
    SV_RETURN_IF_ERROR(w.Str(c.name));
    w.Bool(c.clock.has_value());
    if (c.clock.has_value()) {
      w.U32(c.clock->signal.raw);
      w.U8(static_cast<uint8_t>(c.clock->edge));
    }
    w.U32(c.enable.raw);
    w.U32(c.cond.raw);
    w.Bool(c.is_concurrent);
    w.Loc(c.loc);
  }

  // Named wires
  w.U32(static_cast<uint32_t>(nl.wires.size()));
  for (const ir_rtl::NamedWire& wire : nl.wires) {
    SV_RETURN_IF_ERROR(w.Str(wire.name));
    w.U32(wire.value.raw);
    w.U32(wire.width);
    w.Bool(wire.is_signed);
  }

  return std::move(w.Data());
}

[[nodiscard]] Result<std::vector<uint8_t>> EncodePowerIntent(const ir_power::PowerIntent& pi) {
  Writer w;
  SV_RETURN_IF_ERROR(w.Str(pi.upf_version));
  SV_RETURN_IF_ERROR(w.Str(pi.top_scope));

  w.U32(static_cast<uint32_t>(pi.supply_ports.size()));
  for (const ir_power::SupplyPort& sp : pi.supply_ports) {
    SV_RETURN_IF_ERROR(w.Str(sp.name));
    SV_RETURN_IF_ERROR(w.Str(sp.scope));
    SV_RETURN_IF_ERROR(w.Str(sp.direction));
  }

  w.U32(static_cast<uint32_t>(pi.supply_nets.size()));
  for (const ir_power::SupplyNet& sn : pi.supply_nets) {
    SV_RETURN_IF_ERROR(w.Str(sn.name));
    SV_RETURN_IF_ERROR(w.Str(sn.scope));
    SV_RETURN_IF_ERROR(w.Str(sn.domain));
    SV_RETURN_IF_ERROR(w.StrVec(sn.connected_ports));
  }

  w.U32(static_cast<uint32_t>(pi.supply_sets.size()));
  for (const ir_power::SupplySet& ss : pi.supply_sets) {
    SV_RETURN_IF_ERROR(w.Str(ss.name));
    SV_RETURN_IF_ERROR(w.Str(ss.scope));
    SV_RETURN_IF_ERROR(w.Str(ss.power_net));
    SV_RETURN_IF_ERROR(w.Str(ss.ground_net));
    SV_RETURN_IF_ERROR(w.Str(ss.nwell_net));
    SV_RETURN_IF_ERROR(w.Str(ss.pwell_net));
  }

  w.U32(static_cast<uint32_t>(pi.domains.size()));
  for (const ir_power::PowerDomain& d : pi.domains) {
    SV_RETURN_IF_ERROR(w.Str(d.name));
    SV_RETURN_IF_ERROR(w.Str(d.scope));
    w.Bool(d.include_scope);
    SV_RETURN_IF_ERROR(w.StrVec(d.elements));
    SV_RETURN_IF_ERROR(w.Str(d.primary_supply_set));
    SV_RETURN_IF_ERROR(w.Str(d.primary_power_net));
    SV_RETURN_IF_ERROR(w.Str(d.primary_ground_net));
  }

  w.U32(static_cast<uint32_t>(pi.switches.size()));
  for (const ir_power::PowerSwitch& sw : pi.switches) {
    SV_RETURN_IF_ERROR(w.Str(sw.name));
    SV_RETURN_IF_ERROR(w.Str(sw.domain));
    SV_RETURN_IF_ERROR(w.Str(sw.input_supply));
    SV_RETURN_IF_ERROR(w.Str(sw.output_supply));
    SV_RETURN_IF_ERROR(w.Str(sw.control_port));
    SV_RETURN_IF_ERROR(w.Str(sw.ack_port));
    w.Bool(sw.active_high);
  }

  w.U32(static_cast<uint32_t>(pi.isolations.size()));
  for (const ir_power::IsolationRule& iso : pi.isolations) {
    SV_RETURN_IF_ERROR(w.Str(iso.name));
    SV_RETURN_IF_ERROR(w.Str(iso.domain));
    SV_RETURN_IF_ERROR(w.Str(iso.isolation_supply_set));
    SV_RETURN_IF_ERROR(w.Str(iso.isolation_power_net));
    SV_RETURN_IF_ERROR(w.Str(iso.isolation_signal));
    w.U8(static_cast<uint8_t>(iso.clamp_value));
    w.U8(static_cast<uint8_t>(iso.sense));
    SV_RETURN_IF_ERROR(w.Str(iso.location));
    SV_RETURN_IF_ERROR(w.Str(iso.applies_to));
    SV_RETURN_IF_ERROR(w.StrVec(iso.elements));
  }

  w.U32(static_cast<uint32_t>(pi.retentions.size()));
  for (const ir_power::RetentionRule& ret : pi.retentions) {
    SV_RETURN_IF_ERROR(w.Str(ret.name));
    SV_RETURN_IF_ERROR(w.Str(ret.domain));
    SV_RETURN_IF_ERROR(w.Str(ret.retention_supply_set));
    SV_RETURN_IF_ERROR(w.Str(ret.retention_power_net));
    SV_RETURN_IF_ERROR(w.Str(ret.save_signal));
    SV_RETURN_IF_ERROR(w.Str(ret.restore_signal));
    w.Bool(ret.save_active_high);
    w.Bool(ret.restore_active_high);
    SV_RETURN_IF_ERROR(w.StrVec(ret.elements));
  }

  w.U32(static_cast<uint32_t>(pi.level_shifters.size()));
  for (const ir_power::LevelShifterRule& ls : pi.level_shifters) {
    SV_RETURN_IF_ERROR(w.Str(ls.name));
    SV_RETURN_IF_ERROR(w.Str(ls.domain));
    SV_RETURN_IF_ERROR(w.Str(ls.rule));
    SV_RETURN_IF_ERROR(w.Str(ls.location));
    SV_RETURN_IF_ERROR(w.Str(ls.applies_to));
    SV_RETURN_IF_ERROR(w.StrVec(ls.elements));
  }

  w.U32(static_cast<uint32_t>(pi.power_states.size()));
  for (const ir_power::PowerState& ps : pi.power_states) {
    SV_RETURN_IF_ERROR(w.Str(ps.object_name));
    SV_RETURN_IF_ERROR(w.Str(ps.state_name));
    w.U8(static_cast<uint8_t>(ps.kind));
    w.Bool(ps.voltage_nom.has_value());
    if (ps.voltage_nom.has_value()) {
      w.F64(*ps.voltage_nom);
    }
    SV_RETURN_IF_ERROR(w.Str(ps.simstate));
  }

  w.U32(static_cast<uint32_t>(pi.psts.size()));
  for (const ir_power::PowerStateTable& pst : pi.psts) {
    SV_RETURN_IF_ERROR(w.Str(pst.name));
    SV_RETURN_IF_ERROR(w.StrVec(pst.supplies));
    w.U32(static_cast<uint32_t>(pst.rows.size()));
    for (const ir_power::PstRow& row : pst.rows) {
      SV_RETURN_IF_ERROR(w.Str(row.state_name));
      SV_RETURN_IF_ERROR(w.StrVec(row.supply_states));
    }
  }

  return std::move(w.Data());
}

[[nodiscard]] Result<std::vector<uint8_t>> EncodeCausalTraces(
    const std::vector<CausalTrace>& traces) {
  Writer w;
  if (traces.size() > std::numeric_limits<uint32_t>::max()) {
    return std::unexpected(
        Error::Make(ErrorCode::kResourceLimit, ".svdb causal trace count exceeds 32-bit limit"));
  }
  w.U32(static_cast<uint32_t>(traces.size()));
  for (const CausalTrace& tr : traces) {
    SV_RETURN_IF_ERROR(w.Str(tr.name));
    SV_RETURN_IF_ERROR(w.Str(tr.origin));
    if (tr.events.size() > std::numeric_limits<uint32_t>::max()) {
      return std::unexpected(
          Error::Make(ErrorCode::kResourceLimit, ".svdb trace event count exceeds 32-bit limit"));
    }
    w.U32(static_cast<uint32_t>(tr.events.size()));
    for (const CausalEvent& ev : tr.events) {
      w.U32(ev.entity.raw);
      w.U64(ev.time_or_cycle);
      SV_RETURN_IF_ERROR(w.Str(ev.value));
      w.U32(ev.driver_entity.raw);
      SV_RETURN_IF_ERROR(w.Str(ev.note));
    }
  }
  return std::move(w.Data());
}

[[nodiscard]] Result<std::vector<uint8_t>> EncodeSidecars(const std::vector<SidecarLink>& links) {
  Writer w;
  if (links.size() > std::numeric_limits<uint32_t>::max()) {
    return std::unexpected(
        Error::Make(ErrorCode::kResourceLimit, ".svdb sidecar count exceeds 32-bit limit"));
  }
  w.U32(static_cast<uint32_t>(links.size()));
  for (const SidecarLink& link : links) {
    SV_RETURN_IF_ERROR(w.Str(link.kind));
    SV_RETURN_IF_ERROR(w.Str(link.uri));
    SV_RETURN_IF_ERROR(w.Str(link.schema));
    w.U64(link.content_hash);
  }
  return std::move(w.Data());
}

[[nodiscard]] Result<std::vector<uint8_t>> EncodeLogicalLibraries(
    const LogicalLibraryCatalog& cat) {
  Writer w;
  SV_RETURN_IF_ERROR(w.StrVec(cat.search_order));
  if (cat.units.size() > std::numeric_limits<uint32_t>::max()) {
    return std::unexpected(
        Error::Make(ErrorCode::kResourceLimit, ".svdb logical library unit count exceeds limit"));
  }
  w.U32(static_cast<uint32_t>(cat.units.size()));
  for (const AnalyzedLibraryUnit& u : cat.units) {
    SV_RETURN_IF_ERROR(w.Str(u.library));
    SV_RETURN_IF_ERROR(w.Str(u.path));
    w.U64(u.content_hash);
    w.U64(u.interface_hash);
    w.Bool(u.is_cell);
    SV_RETURN_IF_ERROR(w.StrVec(u.include_dirs));
    SV_RETURN_IF_ERROR(w.StrVec(u.defines));
    SV_RETURN_IF_ERROR(w.StrVec(u.included_files));
    SV_RETURN_IF_ERROR(w.StrVec(u.defined_packages));
    SV_RETURN_IF_ERROR(w.StrVec(u.defined_modules));
    SV_RETURN_IF_ERROR(w.StrVec(u.defined_configs));
    SV_RETURN_IF_ERROR(w.StrVec(u.imported_packages));
    SV_RETURN_IF_ERROR(w.StrVec(u.instantiated_cells));
    SV_RETURN_IF_ERROR(w.Str(u.source_snapshot));
    w.U64(u.interface_hash_128.hi);
    SV_RETURN_IF_ERROR(w.ByteVec(u.cached_preprocessed_unit));
  }
  if (cat.dependencies.size() > std::numeric_limits<uint32_t>::max()) {
    return std::unexpected(
        Error::Make(ErrorCode::kResourceLimit, ".svdb library dependency count exceeds limit"));
  }
  w.U32(static_cast<uint32_t>(cat.dependencies.size()));
  for (const LibraryDependencyEdge& e : cat.dependencies) {
    SV_RETURN_IF_ERROR(w.Str(e.from_library));
    SV_RETURN_IF_ERROR(w.Str(e.from_path));
    SV_RETURN_IF_ERROR(w.Str(e.to_library));
    SV_RETURN_IF_ERROR(w.Str(e.to_path));
    w.U8(static_cast<uint8_t>(e.kind));
    SV_RETURN_IF_ERROR(w.Str(e.symbol));
  }
  return std::move(w.Data());
}

// =============================================================================
// Container Validation & Section Decoders
// =============================================================================

[[nodiscard]] Result<ParsedContainer> ParseAndValidateContainer(std::span<const uint8_t> bytes,
                                                                bool verify_all_sections = true) {
  if (bytes.size() < kSvdbHeaderBytes) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "invalid .svdb buffer: shorter than 64-byte header"));
  }

  const bool is_v3_magic = std::equal(kSvdbMagic.begin(), kSvdbMagic.end(), bytes.begin());
  const bool is_v2_magic = std::equal(kSvdbMagicV2.begin(), kSvdbMagicV2.end(), bytes.begin());
  if (!is_v3_magic && !is_v2_magic) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid .svdb magic header"));
  }

  Reader hdr(bytes.subspan(kSvdbMagic.size(), kSvdbHeaderBytes - kSvdbMagic.size()));
  SV_ASSIGN_OR_RETURN(const uint32_t format_version, hdr.U32());
  SV_ASSIGN_OR_RETURN(const uint32_t flags, hdr.U32());
  SV_ASSIGN_OR_RETURN(const uint32_t section_count, hdr.U32());
  SV_ASSIGN_OR_RETURN(const uint32_t reserved, hdr.U32());
  SV_ASSIGN_OR_RETURN(const uint64_t content_digest_lo, hdr.U64());
  SV_ASSIGN_OR_RETURN(const uint64_t total_bytes, hdr.U64());
  SV_ASSIGN_OR_RETURN(const uint64_t section_table_offset, hdr.U64());
  SV_ASSIGN_OR_RETURN(const uint64_t header_checksum, hdr.U64());
  SV_ASSIGN_OR_RETURN(const uint64_t header_tail, hdr.U64());

  const uint32_t expected_version = is_v3_magic ? kSvdbFormatVersion : kSvdbFormatVersionV2;
  if (format_version != expected_version) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, sv::Format("unsupported .svdb format version {}", format_version)));
  }

  const size_t required_align = is_v3_magic ? kSvdbAlignment : kSvdbAlignmentV2;
  if (is_v2_magic) {
    if (flags != 0u || reserved != 0u || header_tail != 0u) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "invalid .svdb v2 header: non-zero flags, reserved, or pad"));
    }
  } else {
    if ((flags & ~kSvdbFlagBlake3) != 0u || reserved != 0u ||
        ((flags & kSvdbFlagBlake3) == 0u && header_tail != 0u)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "invalid .svdb v3 header: unsupported flags or reserved"));
    }
  }

  const uint64_t computed_hdr_csum =
      ComputeHeaderChecksum(bytes.subspan(0u, kSvdbHeaderBytes), flags);
  if (computed_hdr_csum != header_checksum) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, sv::Format(".svdb header checksum mismatch (expected {}, got {})",
                                   FormatHex64(computed_hdr_csum), FormatHex64(header_checksum))));
  }
  if (total_bytes != static_cast<uint64_t>(bytes.size())) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, sv::Format(".svdb total_bytes mismatch (header says {}, buffer has {})",
                                   total_bytes, bytes.size())));
  }
  if (section_count == 0u || section_count > kMaxSectionCount) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svdb section_count ({})", section_count)));
  }
  if (section_table_offset < kSvdbHeaderBytes || (section_table_offset % required_align) != 0u ||
      section_table_offset > total_bytes) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid .svdb section_table_offset"));
  }
  const uint64_t table_bytes =
      static_cast<uint64_t>(section_count) * static_cast<uint64_t>(kSvdbSectionEntryBytes);
  if (table_bytes > total_bytes - section_table_offset) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated .svdb section directory"));
  }
  const uint64_t table_end = section_table_offset + table_bytes;

  ParsedContainer container;
  container.format_version = format_version;
  container.flags = flags;
  container.content_digest = StableHash128{
      .lo = content_digest_lo,
      .hi = ((flags & kSvdbFlagBlake3) != 0u) ? header_tail : 0u,
  };
  container.total_bytes = total_bytes;
  container.section_table_offset = section_table_offset;
  container.sections.reserve(section_count);

  Reader dir_reader(
      bytes.subspan(static_cast<size_t>(section_table_offset), static_cast<size_t>(table_bytes)));
  std::array<bool, kMaxSectionCount + 1u> seen_kinds{};

  for (uint32_t i = 0; i < section_count; ++i) {
    SV_ASSIGN_OR_RETURN(const uint32_t raw_kind, dir_reader.U32());
    SV_ASSIGN_OR_RETURN(const SectionKind kind, ParseSectionKind(raw_kind));
    if (seen_kinds[raw_kind]) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, sv::Format("duplicate .svdb section '{}'", SectionKindName(kind))));
    }
    seen_kinds[raw_kind] = true;

    SV_ASSIGN_OR_RETURN(const uint32_t sec_flags, dir_reader.U32());
    SV_ASSIGN_OR_RETURN(const uint64_t offset, dir_reader.U64());
    SV_ASSIGN_OR_RETURN(const uint64_t byte_length, dir_reader.U64());
    SV_ASSIGN_OR_RETURN(const uint64_t checksum, dir_reader.U64());

    if (sec_flags != 0u) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid .svdb section flags"));
    }
    if ((offset % required_align) != 0u) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, sv::Format(".svdb section '{}' offset {} is not {}-byte aligned",
                                     SectionKindName(kind), offset, required_align)));
    }
    if (offset < table_end || offset > total_bytes || byte_length > total_bytes - offset) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo,
                      sv::Format(".svdb section '{}' bounds out of range", SectionKindName(kind))));
    }

    if (verify_all_sections) {
      const std::span<const uint8_t> sec_bytes =
          bytes.subspan(static_cast<size_t>(offset), static_cast<size_t>(byte_length));
      const uint64_t actual_csum = detail::ComputeSectionChecksum(sec_bytes, flags);
      if (actual_csum != checksum) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo,
            sv::Format(".svdb section '{}' checksum mismatch (expected {}, got {})",
                       SectionKindName(kind), FormatHex64(actual_csum), FormatHex64(checksum))));
      }
    }

    container.sections.push_back(ParsedSectionEntry{
        .kind = kind,
        .flags = sec_flags,
        .offset = offset,
        .byte_length = byte_length,
        .checksum = checksum,
    });
  }

  if (container.Find(SectionKind::kMetadata) == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kIo, ".svdb missing mandatory metadata section"));
  }

  // Verify non-overlapping physical section byte ranges.
  std::vector<std::pair<uint64_t, uint64_t>> ranges;
  ranges.reserve(container.sections.size());
  for (const ParsedSectionEntry& entry : container.sections) {
    ranges.emplace_back(entry.offset, entry.byte_length);
  }
  std::ranges::sort(ranges);
  for (size_t i = 1; i < ranges.size(); ++i) {
    if (ranges[i - 1u].first + ranges[i - 1u].second > ranges[i].first) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, ".svdb contains overlapping section ranges"));
    }
  }

  if (verify_all_sections) {
    // Recompute canonical CAS content_digest across sections in SectionKind order.
    std::vector<const ParsedSectionEntry*> canonical_order;
    canonical_order.reserve(container.sections.size());
    for (const ParsedSectionEntry& entry : container.sections) {
      canonical_order.push_back(&entry);
    }
    std::ranges::sort(canonical_order,
                      [](const ParsedSectionEntry* a, const ParsedSectionEntry* b) {
                        return static_cast<uint32_t>(a->kind) < static_cast<uint32_t>(b->kind);
                      });

    if ((flags & kSvdbFlagBlake3) != 0u) {
      Blake3Hasher cas_hasher = Blake3Hasher::WithDomain(kSvdbV3ContentDomain);
      for (const ParsedSectionEntry* entry : canonical_order) {
        cas_hasher.UpdateU32(static_cast<uint32_t>(entry->kind));
        cas_hasher.UpdateU64(entry->byte_length);
        cas_hasher.Update(bytes.subspan(static_cast<size_t>(entry->offset),
                                        static_cast<size_t>(entry->byte_length)));
      }
      const StableHash128 actual_digest = cas_hasher.Finalize128();
      if (actual_digest != container.content_digest) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo, sv::Format(".svdb content_digest mismatch (expected {}, got {})",
                                       actual_digest.ToHex(), container.content_digest.ToHex())));
      }
    } else {
      Fnv1a64Hasher cas_hasher;
      for (const ParsedSectionEntry* entry : canonical_order) {
        cas_hasher.UpdateU32(static_cast<uint32_t>(entry->kind));
        cas_hasher.UpdateU64(entry->byte_length);
        cas_hasher.Update(bytes.subspan(static_cast<size_t>(entry->offset),
                                        static_cast<size_t>(entry->byte_length)));
      }
      const uint64_t actual_digest = cas_hasher.Finish();
      if (actual_digest != container.content_digest.lo) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo,
            sv::Format(".svdb content_digest mismatch (expected {}, got {})",
                       FormatHex64(actual_digest), FormatHex64(container.content_digest.lo))));
      }
    }
  }

  return container;
}

[[nodiscard]] Result<MetadataPayload> DecodeMetadata(std::span<const uint8_t> sec_bytes) {
  Reader r(sec_bytes);
  MetadataPayload meta;
  SV_ASSIGN_OR_RETURN(meta.producer, r.Str());
  SV_ASSIGN_OR_RETURN(meta.source_tree_hash, r.U64());
  SV_ASSIGN_OR_RETURN(meta.entity_count, r.U64());
  SV_ASSIGN_OR_RETURN(meta.sidecar_count, r.U64());
  SV_ASSIGN_OR_RETURN(meta.trace_count, r.U64());
  SV_RETURN_IF_ERROR(r.ExpectEof("metadata"));
  return meta;
}

[[nodiscard]] Status DecodeDesignGraph(std::span<const uint8_t> sec_bytes,
                                       spine::DesignGraph& graph) {
  Reader r(sec_bytes);
  SV_ASSIGN_OR_RETURN(const uint32_t entity_count, r.U32());
  // Minimum entity size:
  // parent(4)+kind(1)+name_len(4)+path_len(4)+width(4)+signed(1)+dom_len(4)+loc(20)=42
  SV_RETURN_IF_ERROR(r.CheckCount(entity_count, 42u, "entity"));
  for (uint32_t i = 0; i < entity_count; ++i) {
    SV_ASSIGN_OR_RETURN(const uint32_t parent_raw, r.U32());
    const EntityId parent(parent_raw);
    if (parent.IsValid() && parent.Index() >= static_cast<size_t>(i)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, ".svdb entity parent references non-preceding entity"));
    }
    SV_ASSIGN_OR_RETURN(const uint8_t kind_raw, r.U8());
    SV_ASSIGN_OR_RETURN(const spine::EntityKind kind, ParseEntityKind(kind_raw));
    SV_ASSIGN_OR_RETURN(std::string name, r.Str());
    SV_ASSIGN_OR_RETURN(std::string path_str, r.Str());
    SV_ASSIGN_OR_RETURN(const uint32_t width, r.U32());
    SV_ASSIGN_OR_RETURN(const bool is_signed, r.Bool());
    SV_ASSIGN_OR_RETURN(std::string domain_tag, r.Str());
    SV_ASSIGN_OR_RETURN(const SourceLoc loc, r.Loc());

    const EntityId added = graph.AddEntity(parent, kind, std::move(name), width, is_signed,
                                           std::move(domain_tag), loc);
    if (added.raw != i) {
      return std::unexpected(
          Error::Make(ErrorCode::kInternal, ".svdb failed to preserve dense EntityId ordering"));
    }
    if (spine::EntityRecord* rec = graph.GetEntityMutable(added);
        rec != nullptr && !path_str.empty() && rec->path.Str() != path_str) {
      rec->path = spine::CanonicalPath::Parse(path_str);
    }
  }

  SV_ASSIGN_OR_RETURN(const uint32_t edge_count, r.U32());
  // Minimum edge size: src(4)+dst(4)+kind_len(4)=12
  SV_RETURN_IF_ERROR(r.CheckCount(edge_count, 12u, "edge"));
  for (uint32_t i = 0; i < edge_count; ++i) {
    SV_ASSIGN_OR_RETURN(const uint32_t src_raw, r.U32());
    SV_ASSIGN_OR_RETURN(const uint32_t dst_raw, r.U32());
    SV_ASSIGN_OR_RETURN(std::string kind, r.Str());
    const EntityId src(src_raw);
    const EntityId dst(dst_raw);
    if (!src.IsValid() || src.Index() >= graph.EntityCount() || !dst.IsValid() ||
        dst.Index() >= graph.EntityCount() || kind.empty()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, ".svdb edge references out-of-range entity or empty kind"));
    }
    graph.AddEdge(src, dst, std::move(kind));
  }

  return r.ExpectEof("design_graph");
}

[[nodiscard]] Status DecodeOverlays(std::span<const uint8_t> sec_bytes, spine::DesignGraph& graph) {
  Reader r(sec_bytes);
  spine::OverlayRegistry& overlays = graph.Overlays();

  SV_ASSIGN_OR_RETURN(const uint32_t layer_count, r.U32());
  // Minimum layer size: id(4)+name_len(4)+prec(1)+uri_len(4)=13
  SV_RETURN_IF_ERROR(r.CheckCount(layer_count, 13u, "overlay layer"));
  for (uint32_t i = 0; i < layer_count; ++i) {
    SV_ASSIGN_OR_RETURN(const uint32_t id_raw, r.U32());
    if (id_raw != i) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, ".svdb overlay LayerId is not dense 0-based"));
    }
    SV_ASSIGN_OR_RETURN(std::string name, r.Str());
    SV_ASSIGN_OR_RETURN(const uint8_t prec_raw, r.U8());
    SV_ASSIGN_OR_RETURN(const spine::LayerPrecedence prec, ParseLayerPrecedence(prec_raw));
    SV_ASSIGN_OR_RETURN(std::string source_uri, r.Str());
    const LayerId added = overlays.AddLayer(std::move(name), prec, std::move(source_uri));
    if (added.raw != i) {
      return std::unexpected(
          Error::Make(ErrorCode::kInternal, ".svdb failed to preserve dense LayerId ordering"));
    }
  }

  SV_ASSIGN_OR_RETURN(const uint32_t opinion_count, r.U32());
  // Minimum opinion size: ent(4)+schema_len(4)+prop_len(4)+layer(4)+tag(1)+loc(20)+note_len(4)=41
  SV_RETURN_IF_ERROR(r.CheckCount(opinion_count, 41u, "overlay opinion"));
  for (uint32_t i = 0; i < opinion_count; ++i) {
    SV_ASSIGN_OR_RETURN(const uint32_t ent_raw, r.U32());
    SV_ASSIGN_OR_RETURN(std::string schema, r.Str());
    SV_ASSIGN_OR_RETURN(std::string prop, r.Str());
    SV_ASSIGN_OR_RETURN(const uint32_t layer_raw, r.U32());
    SV_ASSIGN_OR_RETURN(spine::OverlayValue val, DecodeOverlayValue(r));
    SV_ASSIGN_OR_RETURN(const SourceLoc loc, r.Loc());
    SV_ASSIGN_OR_RETURN(std::string note, r.Str());

    const EntityId entity(ent_raw);
    const LayerId layer_id(layer_raw);
    if (!entity.IsValid() || entity.Index() >= graph.EntityCount() || !layer_id.IsValid() ||
        layer_id.Index() >= overlays.LayerCount() || schema.empty() || prop.empty()) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, ".svdb overlay opinion references invalid entity, layer, or key"));
    }
    overlays.ApplyOpinion(layer_id, entity, schema, prop, std::move(val), loc, std::move(note));
  }

  return r.ExpectEof("overlays");
}

[[nodiscard]] Result<ir_rtl::Netlist> DecodeRtlNetlist(std::span<const uint8_t> sec_bytes) {
  Reader r(sec_bytes);
  ir_rtl::Netlist nl;
  SV_ASSIGN_OR_RETURN(nl.top_name, r.Str());

  // Values
  SV_ASSIGN_OR_RETURN(const uint32_t nvals, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nvals, 40u, "netlist value"));
  nl.values.reserve(nvals);
  for (uint32_t i = 0; i < nvals; ++i) {
    ir_rtl::ValueNode vn;
    SV_ASSIGN_OR_RETURN(const uint8_t k_raw, r.U8());
    SV_ASSIGN_OR_RETURN(const uint8_t op_raw, r.U8());
    SV_ASSIGN_OR_RETURN(vn.kind, ParseValueKind(k_raw));
    SV_ASSIGN_OR_RETURN(vn.op, ParseNetOp(op_raw));
    SV_ASSIGN_OR_RETURN(vn.width, r.U32());
    SV_ASSIGN_OR_RETURN(vn.is_signed, r.Bool());
    SV_ASSIGN_OR_RETURN(vn.four_state, r.Bool());
    SV_ASSIGN_OR_RETURN(vn.const_val, r.Logic());
    SV_ASSIGN_OR_RETURN(const uint32_t nargs, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(nargs, 4u, "ValueNode arg"));
    vn.args.reserve(nargs);
    for (uint32_t a = 0; a < nargs; ++a) {
      SV_ASSIGN_OR_RETURN(const uint32_t raw, r.U32());
      vn.args.emplace_back(raw);
    }
    SV_ASSIGN_OR_RETURN(vn.slice_lo, r.U32());
    SV_ASSIGN_OR_RETURN(vn.slice_hi, r.U32());
    SV_ASSIGN_OR_RETURN(vn.state_id.raw, r.U32());
    SV_ASSIGN_OR_RETURN(vn.mem_id.raw, r.U32());
    SV_ASSIGN_OR_RETURN(vn.name, r.Str());
    SV_ASSIGN_OR_RETURN(vn.loc, r.Loc());
    nl.values.push_back(std::move(vn));
  }

  // States
  SV_ASSIGN_OR_RETURN(const uint32_t nstates, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nstates, 40u, "netlist state"));
  nl.states.reserve(nstates);
  for (uint32_t i = 0; i < nstates; ++i) {
    ir_rtl::State st;
    SV_ASSIGN_OR_RETURN(st.name, r.Str());
    SV_ASSIGN_OR_RETURN(st.width, r.U32());
    SV_ASSIGN_OR_RETURN(st.is_signed, r.Bool());
    SV_ASSIGN_OR_RETURN(st.four_state, r.Bool());
    SV_ASSIGN_OR_RETURN(st.is_latch, r.Bool());
    SV_ASSIGN_OR_RETURN(const bool has_clk, r.Bool());
    if (has_clk) {
      SV_ASSIGN_OR_RETURN(const uint32_t csig, r.U32());
      SV_ASSIGN_OR_RETURN(const uint8_t cedge_raw, r.U8());
      SV_ASSIGN_OR_RETURN(const ir_rtl::Edge cedge, ParseEdge(cedge_raw));
      st.clock = ir_rtl::ClockSpec{.signal = ir_rtl::ValueId(csig), .edge = cedge};
    }
    SV_ASSIGN_OR_RETURN(const bool has_arst, r.Bool());
    if (has_arst) {
      SV_ASSIGN_OR_RETURN(const uint32_t rsig, r.U32());
      SV_ASSIGN_OR_RETURN(const bool ah, r.Bool());
      SV_ASSIGN_OR_RETURN(const uint32_t rval, r.U32());
      st.async_reset = ir_rtl::AsyncReset{
          .signal = ir_rtl::ValueId(rsig), .active_high = ah, .value = ir_rtl::ValueId(rval)};
    }
    SV_ASSIGN_OR_RETURN(const bool has_init, r.Bool());
    if (has_init) {
      SV_ASSIGN_OR_RETURN(st.init, r.Logic());
    }
    SV_ASSIGN_OR_RETURN(st.value_id.raw, r.U32());
    SV_ASSIGN_OR_RETURN(st.next.raw, r.U32());
    SV_ASSIGN_OR_RETURN(st.loc, r.Loc());
    nl.states.push_back(std::move(st));
  }

  // Memories
  SV_ASSIGN_OR_RETURN(const uint32_t nmems, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nmems, 40u, "netlist memory"));
  nl.memories.reserve(nmems);
  for (uint32_t i = 0; i < nmems; ++i) {
    ir_rtl::Memory mem;
    SV_ASSIGN_OR_RETURN(mem.name, r.Str());
    SV_ASSIGN_OR_RETURN(mem.addr_width, r.U32());
    SV_ASSIGN_OR_RETURN(mem.data_width, r.U32());
    SV_ASSIGN_OR_RETURN(mem.depth, r.U32());
    SV_ASSIGN_OR_RETURN(const uint32_t nw, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(nw, 33u, "memory write port"));
    mem.writes.reserve(nw);
    for (uint32_t j = 0; j < nw; ++j) {
      ir_rtl::MemWritePort wp;
      SV_ASSIGN_OR_RETURN(const bool has_clk, r.Bool());
      if (has_clk) {
        SV_ASSIGN_OR_RETURN(const uint32_t csig, r.U32());
        SV_ASSIGN_OR_RETURN(const uint8_t cedge_raw, r.U8());
        SV_ASSIGN_OR_RETURN(const ir_rtl::Edge cedge, ParseEdge(cedge_raw));
        wp.clock = ir_rtl::ClockSpec{.signal = ir_rtl::ValueId(csig), .edge = cedge};
      }
      SV_ASSIGN_OR_RETURN(wp.enable.raw, r.U32());
      SV_ASSIGN_OR_RETURN(wp.addr.raw, r.U32());
      SV_ASSIGN_OR_RETURN(wp.data.raw, r.U32());
      SV_ASSIGN_OR_RETURN(wp.loc, r.Loc());
      mem.writes.push_back(wp);
    }
    SV_ASSIGN_OR_RETURN(const uint32_t ninit, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(ninit, 1u, "memory init"));
    mem.init.reserve(ninit);
    for (uint32_t j = 0; j < ninit; ++j) {
      SV_ASSIGN_OR_RETURN(const bool has_val, r.Bool());
      if (has_val) {
        SV_ASSIGN_OR_RETURN(Logic4 lv, r.Logic());
        mem.init.emplace_back(std::move(lv));
      } else {
        mem.init.emplace_back(std::nullopt);
      }
    }
    SV_ASSIGN_OR_RETURN(mem.loc, r.Loc());
    nl.memories.push_back(std::move(mem));
  }

  // Ports
  SV_ASSIGN_OR_RETURN(const uint32_t nports, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nports, 35u, "netlist port"));
  nl.ports.reserve(nports);
  for (uint32_t i = 0; i < nports; ++i) {
    ir_rtl::TopPort p;
    SV_ASSIGN_OR_RETURN(p.name, r.Str());
    SV_ASSIGN_OR_RETURN(const uint8_t dir_raw, r.U8());
    SV_ASSIGN_OR_RETURN(p.dir, ParsePortDir(dir_raw));
    SV_ASSIGN_OR_RETURN(p.width, r.U32());
    SV_ASSIGN_OR_RETURN(p.is_signed, r.Bool());
    SV_ASSIGN_OR_RETURN(p.four_state, r.Bool());
    SV_ASSIGN_OR_RETURN(p.value.raw, r.U32());
    SV_ASSIGN_OR_RETURN(p.loc, r.Loc());
    nl.ports.push_back(std::move(p));
  }

  // Checks
  SV_ASSIGN_OR_RETURN(const uint32_t nchecks, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nchecks, 35u, "netlist check"));
  nl.checks.reserve(nchecks);
  for (uint32_t i = 0; i < nchecks; ++i) {
    ir_rtl::Check c;
    SV_ASSIGN_OR_RETURN(const uint8_t kind_raw, r.U8());
    SV_ASSIGN_OR_RETURN(c.kind, ParseCheckKind(kind_raw));
    SV_ASSIGN_OR_RETURN(c.name, r.Str());
    SV_ASSIGN_OR_RETURN(const bool has_clk, r.Bool());
    if (has_clk) {
      SV_ASSIGN_OR_RETURN(const uint32_t csig, r.U32());
      SV_ASSIGN_OR_RETURN(const uint8_t cedge_raw, r.U8());
      SV_ASSIGN_OR_RETURN(const ir_rtl::Edge cedge, ParseEdge(cedge_raw));
      c.clock = ir_rtl::ClockSpec{.signal = ir_rtl::ValueId(csig), .edge = cedge};
    }
    SV_ASSIGN_OR_RETURN(c.enable.raw, r.U32());
    SV_ASSIGN_OR_RETURN(c.cond.raw, r.U32());
    SV_ASSIGN_OR_RETURN(c.is_concurrent, r.Bool());
    SV_ASSIGN_OR_RETURN(c.loc, r.Loc());
    nl.checks.push_back(std::move(c));
  }

  // Named wires
  SV_ASSIGN_OR_RETURN(const uint32_t nwires, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nwires, 13u, "netlist wire"));
  nl.wires.reserve(nwires);
  for (uint32_t i = 0; i < nwires; ++i) {
    ir_rtl::NamedWire wire;
    SV_ASSIGN_OR_RETURN(wire.name, r.Str());
    SV_ASSIGN_OR_RETURN(wire.value.raw, r.U32());
    SV_ASSIGN_OR_RETURN(wire.width, r.U32());
    SV_ASSIGN_OR_RETURN(wire.is_signed, r.Bool());
    nl.wires.push_back(std::move(wire));
  }

  SV_RETURN_IF_ERROR(r.ExpectEof("rtl_netlist"));
  SV_RETURN_IF_ERROR(nl.VerifyTopology());
  return nl;
}

[[nodiscard]] Result<ir_power::PowerIntent> DecodePowerIntent(std::span<const uint8_t> sec_bytes) {
  Reader r(sec_bytes);
  ir_power::PowerIntent pi;
  SV_ASSIGN_OR_RETURN(pi.upf_version, r.Str());
  SV_ASSIGN_OR_RETURN(pi.top_scope, r.Str());

  SV_ASSIGN_OR_RETURN(const uint32_t nsp, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nsp, 12u, "supply_port"));
  pi.supply_ports.reserve(nsp);
  for (uint32_t i = 0; i < nsp; ++i) {
    ir_power::SupplyPort sp;
    SV_ASSIGN_OR_RETURN(sp.name, r.Str());
    SV_ASSIGN_OR_RETURN(sp.scope, r.Str());
    SV_ASSIGN_OR_RETURN(sp.direction, r.Str());
    pi.supply_ports.push_back(std::move(sp));
  }

  SV_ASSIGN_OR_RETURN(const uint32_t nsn, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nsn, 16u, "supply_net"));
  pi.supply_nets.reserve(nsn);
  for (uint32_t i = 0; i < nsn; ++i) {
    ir_power::SupplyNet sn;
    SV_ASSIGN_OR_RETURN(sn.name, r.Str());
    SV_ASSIGN_OR_RETURN(sn.scope, r.Str());
    SV_ASSIGN_OR_RETURN(sn.domain, r.Str());
    SV_ASSIGN_OR_RETURN(sn.connected_ports, r.StrVec());
    pi.supply_nets.push_back(std::move(sn));
  }

  SV_ASSIGN_OR_RETURN(const uint32_t nss, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nss, 24u, "supply_set"));
  pi.supply_sets.reserve(nss);
  for (uint32_t i = 0; i < nss; ++i) {
    ir_power::SupplySet ss;
    SV_ASSIGN_OR_RETURN(ss.name, r.Str());
    SV_ASSIGN_OR_RETURN(ss.scope, r.Str());
    SV_ASSIGN_OR_RETURN(ss.power_net, r.Str());
    SV_ASSIGN_OR_RETURN(ss.ground_net, r.Str());
    SV_ASSIGN_OR_RETURN(ss.nwell_net, r.Str());
    SV_ASSIGN_OR_RETURN(ss.pwell_net, r.Str());
    pi.supply_sets.push_back(std::move(ss));
  }

  SV_ASSIGN_OR_RETURN(const uint32_t nd, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nd, 25u, "power_domain"));
  pi.domains.reserve(nd);
  for (uint32_t i = 0; i < nd; ++i) {
    ir_power::PowerDomain d;
    SV_ASSIGN_OR_RETURN(d.name, r.Str());
    SV_ASSIGN_OR_RETURN(d.scope, r.Str());
    SV_ASSIGN_OR_RETURN(d.include_scope, r.Bool());
    SV_ASSIGN_OR_RETURN(d.elements, r.StrVec());
    SV_ASSIGN_OR_RETURN(d.primary_supply_set, r.Str());
    SV_ASSIGN_OR_RETURN(d.primary_power_net, r.Str());
    SV_ASSIGN_OR_RETURN(d.primary_ground_net, r.Str());
    pi.domains.push_back(std::move(d));
  }

  SV_ASSIGN_OR_RETURN(const uint32_t nsw, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nsw, 25u, "power_switch"));
  pi.switches.reserve(nsw);
  for (uint32_t i = 0; i < nsw; ++i) {
    ir_power::PowerSwitch sw;
    SV_ASSIGN_OR_RETURN(sw.name, r.Str());
    SV_ASSIGN_OR_RETURN(sw.domain, r.Str());
    SV_ASSIGN_OR_RETURN(sw.input_supply, r.Str());
    SV_ASSIGN_OR_RETURN(sw.output_supply, r.Str());
    SV_ASSIGN_OR_RETURN(sw.control_port, r.Str());
    SV_ASSIGN_OR_RETURN(sw.ack_port, r.Str());
    SV_ASSIGN_OR_RETURN(sw.active_high, r.Bool());
    pi.switches.push_back(std::move(sw));
  }

  SV_ASSIGN_OR_RETURN(const uint32_t niso, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(niso, 34u, "isolation_rule"));
  pi.isolations.reserve(niso);
  for (uint32_t i = 0; i < niso; ++i) {
    ir_power::IsolationRule iso;
    SV_ASSIGN_OR_RETURN(iso.name, r.Str());
    SV_ASSIGN_OR_RETURN(iso.domain, r.Str());
    SV_ASSIGN_OR_RETURN(iso.isolation_supply_set, r.Str());
    SV_ASSIGN_OR_RETURN(iso.isolation_power_net, r.Str());
    SV_ASSIGN_OR_RETURN(iso.isolation_signal, r.Str());
    SV_ASSIGN_OR_RETURN(const uint8_t cl_raw, r.U8());
    SV_ASSIGN_OR_RETURN(iso.clamp_value, ParseClampValue(cl_raw));
    SV_ASSIGN_OR_RETURN(const uint8_t sense_raw, r.U8());
    SV_ASSIGN_OR_RETURN(iso.sense, ParseIsolationSense(sense_raw));
    SV_ASSIGN_OR_RETURN(iso.location, r.Str());
    SV_ASSIGN_OR_RETURN(iso.applies_to, r.Str());
    SV_ASSIGN_OR_RETURN(iso.elements, r.StrVec());
    pi.isolations.push_back(std::move(iso));
  }

  SV_ASSIGN_OR_RETURN(const uint32_t nret, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nret, 30u, "retention_rule"));
  pi.retentions.reserve(nret);
  for (uint32_t i = 0; i < nret; ++i) {
    ir_power::RetentionRule ret;
    SV_ASSIGN_OR_RETURN(ret.name, r.Str());
    SV_ASSIGN_OR_RETURN(ret.domain, r.Str());
    SV_ASSIGN_OR_RETURN(ret.retention_supply_set, r.Str());
    SV_ASSIGN_OR_RETURN(ret.retention_power_net, r.Str());
    SV_ASSIGN_OR_RETURN(ret.save_signal, r.Str());
    SV_ASSIGN_OR_RETURN(ret.restore_signal, r.Str());
    SV_ASSIGN_OR_RETURN(ret.save_active_high, r.Bool());
    SV_ASSIGN_OR_RETURN(ret.restore_active_high, r.Bool());
    SV_ASSIGN_OR_RETURN(ret.elements, r.StrVec());
    pi.retentions.push_back(std::move(ret));
  }

  SV_ASSIGN_OR_RETURN(const uint32_t nls, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nls, 24u, "level_shifter_rule"));
  pi.level_shifters.reserve(nls);
  for (uint32_t i = 0; i < nls; ++i) {
    ir_power::LevelShifterRule ls;
    SV_ASSIGN_OR_RETURN(ls.name, r.Str());
    SV_ASSIGN_OR_RETURN(ls.domain, r.Str());
    SV_ASSIGN_OR_RETURN(ls.rule, r.Str());
    SV_ASSIGN_OR_RETURN(ls.location, r.Str());
    SV_ASSIGN_OR_RETURN(ls.applies_to, r.Str());
    SV_ASSIGN_OR_RETURN(ls.elements, r.StrVec());
    pi.level_shifters.push_back(std::move(ls));
  }

  SV_ASSIGN_OR_RETURN(const uint32_t nps, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nps, 14u, "power_state"));
  pi.power_states.reserve(nps);
  for (uint32_t i = 0; i < nps; ++i) {
    ir_power::PowerState ps;
    SV_ASSIGN_OR_RETURN(ps.object_name, r.Str());
    SV_ASSIGN_OR_RETURN(ps.state_name, r.Str());
    SV_ASSIGN_OR_RETURN(const uint8_t kind_raw, r.U8());
    SV_ASSIGN_OR_RETURN(ps.kind, ParsePowerStateKind(kind_raw));
    SV_ASSIGN_OR_RETURN(const bool has_v, r.Bool());
    if (has_v) {
      SV_ASSIGN_OR_RETURN(const double v, r.F64());
      ps.voltage_nom = v;
    }
    SV_ASSIGN_OR_RETURN(ps.simstate, r.Str());
    pi.power_states.push_back(std::move(ps));
  }

  SV_ASSIGN_OR_RETURN(const uint32_t npst, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(npst, 12u, "pst"));
  pi.psts.reserve(npst);
  for (uint32_t i = 0; i < npst; ++i) {
    ir_power::PowerStateTable pst;
    SV_ASSIGN_OR_RETURN(pst.name, r.Str());
    SV_ASSIGN_OR_RETURN(pst.supplies, r.StrVec());
    SV_ASSIGN_OR_RETURN(const uint32_t nrows, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(nrows, 8u, "pst row"));
    pst.rows.reserve(nrows);
    for (uint32_t j = 0; j < nrows; ++j) {
      ir_power::PstRow row;
      SV_ASSIGN_OR_RETURN(row.state_name, r.Str());
      SV_ASSIGN_OR_RETURN(row.supply_states, r.StrVec());
      pst.rows.push_back(std::move(row));
    }
    pi.psts.push_back(std::move(pst));
  }

  SV_RETURN_IF_ERROR(r.ExpectEof("power_intent"));
  return pi;
}

[[nodiscard]] Result<std::vector<CausalTrace>> DecodeCausalTraces(
    std::span<const uint8_t> sec_bytes) {
  Reader r(sec_bytes);
  SV_ASSIGN_OR_RETURN(const uint32_t ntraces, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(ntraces, 12u, "causal trace"));
  std::vector<CausalTrace> traces;
  traces.reserve(ntraces);
  for (uint32_t i = 0; i < ntraces; ++i) {
    CausalTrace tr;
    SV_ASSIGN_OR_RETURN(tr.name, r.Str());
    SV_ASSIGN_OR_RETURN(tr.origin, r.Str());
    SV_ASSIGN_OR_RETURN(const uint32_t nevents, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(nevents, 24u, "causal event"));
    tr.events.reserve(nevents);
    for (uint32_t j = 0; j < nevents; ++j) {
      CausalEvent ev;
      SV_ASSIGN_OR_RETURN(ev.entity.raw, r.U32());
      SV_ASSIGN_OR_RETURN(ev.time_or_cycle, r.U64());
      SV_ASSIGN_OR_RETURN(ev.value, r.Str());
      SV_ASSIGN_OR_RETURN(ev.driver_entity.raw, r.U32());
      SV_ASSIGN_OR_RETURN(ev.note, r.Str());
      tr.events.push_back(std::move(ev));
    }
    traces.push_back(std::move(tr));
  }
  SV_RETURN_IF_ERROR(r.ExpectEof("causal_trace"));
  return traces;
}

[[nodiscard]] Result<std::vector<SidecarLink>> DecodeSidecars(std::span<const uint8_t> sec_bytes) {
  Reader r(sec_bytes);
  SV_ASSIGN_OR_RETURN(const uint32_t nlinks, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nlinks, 20u, "sidecar link"));
  std::vector<SidecarLink> links;
  links.reserve(nlinks);
  for (uint32_t i = 0; i < nlinks; ++i) {
    SidecarLink link;
    SV_ASSIGN_OR_RETURN(link.kind, r.Str());
    SV_ASSIGN_OR_RETURN(link.uri, r.Str());
    SV_ASSIGN_OR_RETURN(link.schema, r.Str());
    SV_ASSIGN_OR_RETURN(link.content_hash, r.U64());
    links.push_back(std::move(link));
  }
  SV_RETURN_IF_ERROR(r.ExpectEof("sidecars"));
  return links;
}

[[nodiscard]] Result<LogicalLibraryCatalog> DecodeLogicalLibraries(
    std::span<const uint8_t> sec_bytes, uint32_t format_version) {
  Reader r(sec_bytes);
  LogicalLibraryCatalog cat;
  SV_ASSIGN_OR_RETURN(cat.search_order, r.StrVec());
  SV_ASSIGN_OR_RETURN(const uint32_t nunits, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nunits, 61u, "logical library unit"));
  cat.units.reserve(nunits);
  for (uint32_t i = 0; i < nunits; ++i) {
    AnalyzedLibraryUnit u;
    SV_ASSIGN_OR_RETURN(u.library, r.Str());
    SV_ASSIGN_OR_RETURN(u.path, r.Str());
    SV_ASSIGN_OR_RETURN(u.content_hash, r.U64());
    SV_ASSIGN_OR_RETURN(u.interface_hash, r.U64());
    SV_ASSIGN_OR_RETURN(u.is_cell, r.Bool());
    SV_ASSIGN_OR_RETURN(u.include_dirs, r.StrVec());
    SV_ASSIGN_OR_RETURN(u.defines, r.StrVec());
    SV_ASSIGN_OR_RETURN(u.included_files, r.StrVec());
    SV_ASSIGN_OR_RETURN(u.defined_packages, r.StrVec());
    SV_ASSIGN_OR_RETURN(u.defined_modules, r.StrVec());
    SV_ASSIGN_OR_RETURN(u.defined_configs, r.StrVec());
    SV_ASSIGN_OR_RETURN(u.imported_packages, r.StrVec());
    SV_ASSIGN_OR_RETURN(u.instantiated_cells, r.StrVec());
    SV_ASSIGN_OR_RETURN(u.source_snapshot, r.Str());
    u.interface_hash_128 = StableHash128{.lo = u.interface_hash, .hi = 0u};
    if (format_version >= kSvdbFormatVersion) {
      SV_ASSIGN_OR_RETURN(u.interface_hash_128.hi, r.U64());
      SV_ASSIGN_OR_RETURN(u.cached_preprocessed_unit, r.ByteVec());
    }
    cat.units.push_back(std::move(u));
  }
  SV_ASSIGN_OR_RETURN(const uint32_t ndeps, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(ndeps, 21u, "library dependency edge"));
  cat.dependencies.reserve(ndeps);
  for (uint32_t i = 0; i < ndeps; ++i) {
    LibraryDependencyEdge e;
    SV_ASSIGN_OR_RETURN(e.from_library, r.Str());
    SV_ASSIGN_OR_RETURN(e.from_path, r.Str());
    SV_ASSIGN_OR_RETURN(e.to_library, r.Str());
    SV_ASSIGN_OR_RETURN(e.to_path, r.Str());
    SV_ASSIGN_OR_RETURN(const uint8_t kind_raw, r.U8());
    SV_ASSIGN_OR_RETURN(e.kind, ParseLibraryDepKind(kind_raw));
    SV_ASSIGN_OR_RETURN(e.symbol, r.Str());
    cat.dependencies.push_back(std::move(e));
  }
  SV_RETURN_IF_ERROR(r.ExpectEof("logical_libraries"));
  return cat;
}

[[nodiscard]] Result<std::vector<uint8_t>> AssembleV3ContainerImpl(
    const std::vector<SectionPayload>& sections) {
  // Compute deterministic 128-bit BLAKE3 CAS content_digest in canonical SectionKind order.
  std::vector<const SectionPayload*> canonical;
  canonical.reserve(sections.size());
  for (const SectionPayload& sec : sections) {
    canonical.push_back(&sec);
  }
  std::ranges::sort(canonical, [](const SectionPayload* a, const SectionPayload* b) {
    return static_cast<uint32_t>(a->kind) < static_cast<uint32_t>(b->kind);
  });

  Blake3Hasher cas_hasher = Blake3Hasher::WithDomain(kSvdbV3ContentDomain);
  for (const SectionPayload* sec : canonical) {
    cas_hasher.UpdateU32(static_cast<uint32_t>(sec->kind));
    cas_hasher.UpdateU64(static_cast<uint64_t>(sec->bytes.size()));
    cas_hasher.Update(sec->bytes);
  }
  const StableHash128 content_digest = cas_hasher.Finalize128();

  // Compute 16-byte aligned layout: [64B header][N*32B directory][16B-aligned sections...].
  const uint64_t section_table_offset = kSvdbHeaderBytes;
  const uint64_t section_table_bytes =
      static_cast<uint64_t>(sections.size()) * static_cast<uint64_t>(kSvdbSectionEntryBytes);
  uint64_t cur_offset = section_table_offset + section_table_bytes;

  std::vector<ParsedSectionEntry> directory;
  directory.reserve(sections.size());
  for (const SectionPayload& sec : sections) {
    if ((cur_offset % kSvdbAlignment) != 0u) {
      cur_offset += kSvdbAlignment - (cur_offset % kSvdbAlignment);
    }
    directory.push_back(ParsedSectionEntry{
        .kind = sec.kind,
        .flags = 0u,
        .offset = cur_offset,
        .byte_length = static_cast<uint64_t>(sec.bytes.size()),
        .checksum = detail::ComputeSectionChecksum(sec.bytes, kSvdbFlagBlake3),
    });
    cur_offset += static_cast<uint64_t>(sec.bytes.size());
  }
  if ((cur_offset % kSvdbAlignment) != 0u) {
    cur_offset += kSvdbAlignment - (cur_offset % kSvdbAlignment);
  }
  const uint64_t total_bytes = cur_offset;

  // Build 64-byte header first to compute header_checksum.
  Writer hdr;
  hdr.Reserve(kSvdbHeaderBytes);
  hdr.Bytes(kSvdbMagic);
  hdr.U32(kSvdbFormatVersion);
  hdr.U32(kSvdbFlagBlake3);
  hdr.U32(static_cast<uint32_t>(sections.size()));
  hdr.U32(0u);  // reserved
  hdr.U64(content_digest.lo);
  hdr.U64(total_bytes);
  hdr.U64(section_table_offset);
  hdr.U64(0u);  // header_checksum placeholder
  hdr.U64(content_digest.hi);
  const uint64_t header_checksum = ComputeHeaderChecksum(hdr.Data(), kSvdbFlagBlake3);

  Writer out;
  out.Reserve(static_cast<size_t>(total_bytes));
  out.Bytes(kSvdbMagic);
  out.U32(kSvdbFormatVersion);
  out.U32(kSvdbFlagBlake3);
  out.U32(static_cast<uint32_t>(sections.size()));
  out.U32(0u);
  out.U64(content_digest.lo);
  out.U64(total_bytes);
  out.U64(section_table_offset);
  out.U64(header_checksum);
  out.U64(content_digest.hi);

  for (const ParsedSectionEntry& entry : directory) {
    out.U32(static_cast<uint32_t>(entry.kind));
    out.U32(entry.flags);
    out.U64(entry.offset);
    out.U64(entry.byte_length);
    out.U64(entry.checksum);
  }

  for (const SectionPayload& section : sections) {
    out.Align();
    out.Bytes(section.bytes);
  }
  out.Align();

  return std::move(out.Data());
}

}  // namespace

namespace detail {

Result<std::vector<uint8_t>> AssembleV3Container(const std::vector<SectionPayload>& sections) {
  return AssembleV3ContainerImpl(sections);
}

Result<std::vector<uint8_t>> ExtractValidatedSectionPayload(std::span<const uint8_t> bytes,
                                                            SectionKind kind) {
  SV_ASSIGN_OR_RETURN(const ParsedContainer container, ParseAndValidateContainer(bytes));
  const ParsedSectionEntry* entry = container.Find(kind);
  if (entry == nullptr) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, sv::Format(".svdb container has no {} section", SectionKindName(kind))));
  }
  const std::span<const uint8_t> sec =
      bytes.subspan(static_cast<size_t>(entry->offset), static_cast<size_t>(entry->byte_length));
  return std::vector<uint8_t>(sec.begin(), sec.end());
}

uint64_t ComputeSectionChecksum(std::span<const uint8_t> data, uint32_t header_flags) noexcept {
  if ((header_flags & kSvdbFlagBlake3) != 0u) {
    return Blake3Hasher::Hash128(data).lo;
  }
  return Fnv1a64(data);
}

[[nodiscard]] Result<std::vector<uint8_t>> ReadFileBytes(const std::filesystem::path& path) {
  std::ifstream ifs(path, std::ios::binary | std::ios::ate);
  if (!ifs.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("failed to open '{}'", path.string())));
  }
  const std::streampos end_pos = ifs.tellg();
  if (end_pos < 0) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("failed to size '{}'", path.string())));
  }
  const auto byte_count = static_cast<size_t>(end_pos);
  ifs.seekg(0, std::ios::beg);
  std::vector<uint8_t> bytes(byte_count);
  if (byte_count > 0u) {
    ifs.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(byte_count));
    if (!ifs.good() && !ifs.eof()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, sv::Format("I/O error reading '{}'", path.string())));
    }
    if (std::cmp_not_equal(ifs.gcount(), byte_count)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, sv::Format("short read on '{}'", path.string())));
    }
  }
  return bytes;
}

}  // namespace detail

Result<std::vector<uint8_t>> SerializeSvdb(const SvdbSnapshot& snapshot) {
  if (snapshot.format_version != kSvdbFormatVersion) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    sv::Format("unsupported .svdb snapshot format_version {} (expected {})",
                               snapshot.format_version, kSvdbFormatVersion)));
  }

  std::vector<SectionPayload> sections;
  sections.reserve(kMaxSectionCount);

  {
    SV_ASSIGN_OR_RETURN(std::vector<uint8_t> meta_bytes, EncodeMetadata(snapshot));
    sections.push_back(
        SectionPayload{.kind = SectionKind::kMetadata, .bytes = std::move(meta_bytes)});
  }
  if (snapshot.graph.EntityCount() > 0u || !snapshot.graph.Edges().empty()) {
    SV_ASSIGN_OR_RETURN(std::vector<uint8_t> graph_bytes, EncodeDesignGraph(snapshot.graph));
    sections.push_back(
        SectionPayload{.kind = SectionKind::kDesignGraph, .bytes = std::move(graph_bytes)});
  }
  if (snapshot.graph.Overlays().LayerCount() > 0u) {
    SV_ASSIGN_OR_RETURN(std::vector<uint8_t> overlay_bytes, EncodeOverlays(snapshot.graph));
    sections.push_back(
        SectionPayload{.kind = SectionKind::kOverlays, .bytes = std::move(overlay_bytes)});
  }
  if (snapshot.netlist.has_value()) {
    SV_ASSIGN_OR_RETURN(std::vector<uint8_t> nl_bytes, EncodeRtlNetlist(*snapshot.netlist));
    sections.push_back(
        SectionPayload{.kind = SectionKind::kRtlNetlist, .bytes = std::move(nl_bytes)});
  }
  if (snapshot.power_intent.has_value()) {
    SV_ASSIGN_OR_RETURN(std::vector<uint8_t> upf_bytes, EncodePowerIntent(*snapshot.power_intent));
    sections.push_back(
        SectionPayload{.kind = SectionKind::kPowerIntent, .bytes = std::move(upf_bytes)});
  }
  if (!snapshot.traces.empty()) {
    SV_ASSIGN_OR_RETURN(std::vector<uint8_t> trace_bytes, EncodeCausalTraces(snapshot.traces));
    sections.push_back(
        SectionPayload{.kind = SectionKind::kCausalTrace, .bytes = std::move(trace_bytes)});
  }
  if (!snapshot.sidecars.empty()) {
    SV_ASSIGN_OR_RETURN(std::vector<uint8_t> sidecar_bytes, EncodeSidecars(snapshot.sidecars));
    sections.push_back(
        SectionPayload{.kind = SectionKind::kSidecars, .bytes = std::move(sidecar_bytes)});
  }
  if (snapshot.logical_libraries.has_value()) {
    SV_ASSIGN_OR_RETURN(std::vector<uint8_t> lib_bytes,
                        EncodeLogicalLibraries(*snapshot.logical_libraries));
    sections.push_back(
        SectionPayload{.kind = SectionKind::kLogicalLibraries, .bytes = std::move(lib_bytes)});
  }
  if (snapshot.interface_summary.has_value()) {
    SV_ASSIGN_OR_RETURN(std::vector<uint8_t> bmi_bytes,
                        detail::EncodeInterfaceSummarySection(*snapshot.interface_summary));
    sections.push_back(
        SectionPayload{.kind = SectionKind::kInterfaceSummary, .bytes = std::move(bmi_bytes)});
  }

  return AssembleV3Container(sections);
}

Result<std::vector<uint8_t>> SerializePreprocessedUnitSvdb(
    const syntax::PreprocessOutput& pp, const syntax::SourceManager& sm,
    const syntax::ReducedInterfaceSummary& bmi, std::span<const Diagnostic> diagnostics,
    uint64_t source_tree_hash, std::string_view producer) {
  Writer meta;
  SV_RETURN_IF_ERROR(meta.Str(producer));
  meta.U64(source_tree_hash);
  meta.U64(0u);  // entity_count
  meta.U64(0u);  // sidecar_count
  meta.U64(0u);  // trace_count

  SV_ASSIGN_OR_RETURN(std::vector<uint8_t> pp_bytes,
                      detail::EncodePreprocessedUnitSection(pp, sm, diagnostics));
  SV_ASSIGN_OR_RETURN(std::vector<uint8_t> bmi_bytes, detail::EncodeInterfaceSummarySection(bmi));

  std::vector<SectionPayload> sections;
  sections.reserve(3u);
  sections.push_back(
      SectionPayload{.kind = SectionKind::kMetadata, .bytes = std::move(meta.Data())});
  sections.push_back(
      SectionPayload{.kind = SectionKind::kPreprocessedUnit, .bytes = std::move(pp_bytes)});
  sections.push_back(
      SectionPayload{.kind = SectionKind::kInterfaceSummary, .bytes = std::move(bmi_bytes)});
  return AssembleV3Container(sections);
}

Result<SvdbHeaderSummary> InspectSvdb(std::span<const uint8_t> bytes) {
  SV_ASSIGN_OR_RETURN(const ParsedContainer container, ParseAndValidateContainer(bytes));
  const ParsedSectionEntry* meta_entry = container.Find(SectionKind::kMetadata);
  if (meta_entry == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kIo, ".svdb missing metadata section"));
  }
  SV_ASSIGN_OR_RETURN(MetadataPayload meta,
                      DecodeMetadata(bytes.subspan(static_cast<size_t>(meta_entry->offset),
                                                   static_cast<size_t>(meta_entry->byte_length))));

  SvdbHeaderSummary summary;
  summary.format_version = container.format_version;
  summary.content_digest = container.content_digest.lo;
  summary.content_digest_128 = container.content_digest;
  summary.total_bytes = container.total_bytes;
  summary.source_tree_hash = meta.source_tree_hash;
  summary.producer = std::move(meta.producer);
  summary.sections.reserve(container.sections.size());
  for (const ParsedSectionEntry& entry : container.sections) {
    summary.sections.emplace_back(SectionKindName(entry.kind));
  }
  summary.entity_count = static_cast<size_t>(meta.entity_count);
  summary.sidecar_count = static_cast<size_t>(meta.sidecar_count);
  summary.trace_count = static_cast<size_t>(meta.trace_count);
  return summary;
}

Result<SvdbSnapshot> DeserializeSvdb(std::span<const uint8_t> bytes) {
  SV_ASSIGN_OR_RETURN(const ParsedContainer container, ParseAndValidateContainer(bytes));
  const ParsedSectionEntry* meta_entry = container.Find(SectionKind::kMetadata);
  if (meta_entry == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kIo, ".svdb missing metadata section"));
  }
  SV_ASSIGN_OR_RETURN(MetadataPayload meta,
                      DecodeMetadata(bytes.subspan(static_cast<size_t>(meta_entry->offset),
                                                   static_cast<size_t>(meta_entry->byte_length))));

  SvdbSnapshot snap;
  snap.format_version = container.format_version;
  snap.producer = std::move(meta.producer);
  snap.source_tree_hash = meta.source_tree_hash;

  // Decode in dependency order: DesignGraph -> Overlays -> Netlist -> PowerIntent -> Traces ->
  // Sidecars.
  if (const ParsedSectionEntry* graph_entry = container.Find(SectionKind::kDesignGraph);
      graph_entry != nullptr) {
    SV_RETURN_IF_ERROR(
        DecodeDesignGraph(bytes.subspan(static_cast<size_t>(graph_entry->offset),
                                        static_cast<size_t>(graph_entry->byte_length)),
                          snap.graph));
  }
  if (const ParsedSectionEntry* ov_entry = container.Find(SectionKind::kOverlays);
      ov_entry != nullptr) {
    SV_RETURN_IF_ERROR(DecodeOverlays(bytes.subspan(static_cast<size_t>(ov_entry->offset),
                                                    static_cast<size_t>(ov_entry->byte_length)),
                                      snap.graph));
  }
  if (const ParsedSectionEntry* nl_entry = container.Find(SectionKind::kRtlNetlist);
      nl_entry != nullptr) {
    SV_ASSIGN_OR_RETURN(ir_rtl::Netlist nl, DecodeRtlNetlist(bytes.subspan(
                                                static_cast<size_t>(nl_entry->offset),
                                                static_cast<size_t>(nl_entry->byte_length))));
    snap.netlist = std::move(nl);
  }
  if (const ParsedSectionEntry* pi_entry = container.Find(SectionKind::kPowerIntent);
      pi_entry != nullptr) {
    SV_ASSIGN_OR_RETURN(ir_power::PowerIntent pi, DecodePowerIntent(bytes.subspan(
                                                      static_cast<size_t>(pi_entry->offset),
                                                      static_cast<size_t>(pi_entry->byte_length))));
    snap.power_intent = std::move(pi);
  }
  if (const ParsedSectionEntry* tr_entry = container.Find(SectionKind::kCausalTrace);
      tr_entry != nullptr) {
    SV_ASSIGN_OR_RETURN(
        snap.traces, DecodeCausalTraces(bytes.subspan(static_cast<size_t>(tr_entry->offset),
                                                      static_cast<size_t>(tr_entry->byte_length))));
  }
  if (const ParsedSectionEntry* sc_entry = container.Find(SectionKind::kSidecars);
      sc_entry != nullptr) {
    SV_ASSIGN_OR_RETURN(snap.sidecars,
                        DecodeSidecars(bytes.subspan(static_cast<size_t>(sc_entry->offset),
                                                     static_cast<size_t>(sc_entry->byte_length))));
  }
  if (const ParsedSectionEntry* ll_entry = container.Find(SectionKind::kLogicalLibraries);
      ll_entry != nullptr) {
    SV_ASSIGN_OR_RETURN(
        LogicalLibraryCatalog cat,
        DecodeLogicalLibraries(bytes.subspan(static_cast<size_t>(ll_entry->offset),
                                             static_cast<size_t>(ll_entry->byte_length)),
                               container.format_version));
    snap.logical_libraries = std::move(cat);
  }
  if (const ParsedSectionEntry* bmi_entry = container.Find(SectionKind::kInterfaceSummary);
      bmi_entry != nullptr) {
    SV_ASSIGN_OR_RETURN(
        syntax::ReducedInterfaceSummary bmi,
        detail::DecodeInterfaceSummarySection(bytes.subspan(
            static_cast<size_t>(bmi_entry->offset), static_cast<size_t>(bmi_entry->byte_length))));
    snap.interface_summary = std::move(bmi);
  }

  // Cross-check metadata summary counts against decoded sections.
  if (static_cast<uint64_t>(snap.graph.EntityCount()) != meta.entity_count ||
      static_cast<uint64_t>(snap.traces.size()) != meta.trace_count ||
      static_cast<uint64_t>(snap.sidecars.size()) != meta.sidecar_count) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, ".svdb metadata counts do not match decoded sections"));
  }

  return snap;
}

Result<MappedSvdbView> MappedSvdbView::Open(const std::filesystem::path& path) {
  return OpenImpl(path, /*verify_all_sections=*/true);
}

Result<MappedSvdbView> MappedSvdbView::OpenHeaderOnly(const std::filesystem::path& path) {
  return OpenImpl(path, /*verify_all_sections=*/false);
}

Result<MappedSvdbView> MappedSvdbView::OpenImpl(const std::filesystem::path& path,
                                                bool verify_all_sections) {
  SV_ASSIGN_OR_RETURN(MappedFile mf, MappedFile::Open(path));
  SV_ASSIGN_OR_RETURN(ParsedContainer parsed,
                      ParseAndValidateContainer(mf.Data(), verify_all_sections));

  MappedSvdbView view;
  view.file_ = std::move(mf);
  view.header_ = SvdbContainerHeader{
      .format_version = parsed.format_version,
      .flags = parsed.flags,
      .section_count = static_cast<uint32_t>(parsed.sections.size()),
      .content_digest = parsed.content_digest,
      .total_bytes = parsed.total_bytes,
      .section_table_offset = parsed.section_table_offset,
  };
  view.sections_.reserve(parsed.sections.size());
  for (const ParsedSectionEntry& entry : parsed.sections) {
    view.sections_.push_back(SectionDesc{
        .kind = entry.kind,
        .flags = entry.flags,
        .offset = entry.offset,
        .byte_length = entry.byte_length,
        .checksum = entry.checksum,
    });
  }
  view.all_sections_verified_ = verify_all_sections;
  return view;
}

const MappedSvdbView::SectionDesc* MappedSvdbView::FindSection(SectionKind kind) const noexcept {
  for (const SectionDesc& sec : sections_) {
    if (sec.kind == kind) {
      return &sec;
    }
  }
  return nullptr;
}

std::optional<std::span<const uint8_t>> MappedSvdbView::GetSectionSpan(
    SectionKind kind) const noexcept {
  const SectionDesc* sec = FindSection(kind);
  if (sec == nullptr) {
    return std::nullopt;
  }
  return file_.Data().subspan(static_cast<size_t>(sec->offset),
                              static_cast<size_t>(sec->byte_length));
}

Result<SvdbHeaderSummary> MappedSvdbView::InspectSummary() const {
  const SectionDesc* meta_sec = FindSection(SectionKind::kMetadata);
  if (meta_sec == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kIo, ".svdb missing metadata section"));
  }
  const std::span<const uint8_t> meta_bytes = file_.Data().subspan(
      static_cast<size_t>(meta_sec->offset), static_cast<size_t>(meta_sec->byte_length));
  if (!all_sections_verified_) {
    const uint64_t actual = detail::ComputeSectionChecksum(meta_bytes, header_.flags);
    if (actual != meta_sec->checksum) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, ".svdb metadata section checksum mismatch"));
    }
  }
  SV_ASSIGN_OR_RETURN(MetadataPayload meta, DecodeMetadata(meta_bytes));

  SvdbHeaderSummary summary;
  summary.format_version = header_.format_version;
  summary.content_digest = header_.content_digest.lo;
  summary.content_digest_128 = header_.content_digest;
  summary.total_bytes = header_.total_bytes;
  summary.source_tree_hash = meta.source_tree_hash;
  summary.producer = std::move(meta.producer);
  summary.sections.reserve(sections_.size());
  for (const SectionDesc& sec : sections_) {
    summary.sections.emplace_back(SectionKindName(sec.kind));
  }
  summary.entity_count = static_cast<size_t>(meta.entity_count);
  summary.sidecar_count = static_cast<size_t>(meta.sidecar_count);
  summary.trace_count = static_cast<size_t>(meta.trace_count);
  return summary;
}

Status SaveSvdbFile(const SvdbSnapshot& snapshot, const std::filesystem::path& path) {
  SV_ASSIGN_OR_RETURN(const std::vector<uint8_t> bytes, SerializeSvdb(snapshot));
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("failed to write '{}'", path.string())));
  }
  if (!bytes.empty()) {
    ofs.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
  }
  ofs.flush();
  if (!ofs.good()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("I/O error writing '{}'", path.string())));
  }
  return OkStatus();
}

Result<SvdbSnapshot> LoadSvdbFile(const std::filesystem::path& path) {
  SV_ASSIGN_OR_RETURN(const std::vector<uint8_t> bytes, detail::ReadFileBytes(path));
  return DeserializeSvdb(bytes);
}

Result<SvdbHeaderSummary> InspectSvdbFile(const std::filesystem::path& path) {
  SV_ASSIGN_OR_RETURN(const std::vector<uint8_t> bytes, detail::ReadFileBytes(path));
  return InspectSvdb(bytes);
}

std::string DumpSummaryJson(const SvdbHeaderSummary& summary) {
  std::string out;
  out.reserve(256u);
  out.append("{\"format_version\":");
  out.append(std::to_string(summary.format_version));
  out.append(",\"content_digest\":");
  out.append(EscapeJson(FormatHex64(summary.content_digest)));
  out.append(",\"total_bytes\":");
  out.append(std::to_string(summary.total_bytes));
  out.append(",\"source_tree_hash\":");
  out.append(EscapeJson(FormatHex64(summary.source_tree_hash)));
  out.append(",\"producer\":");
  out.append(EscapeJson(summary.producer));
  out.append(",\"sections\":[");
  for (size_t i = 0; i < summary.sections.size(); ++i) {
    if (i > 0u) {
      out.push_back(',');
    }
    out.append(EscapeJson(summary.sections[i]));
  }
  out.append("],\"entity_count\":");
  out.append(std::to_string(summary.entity_count));
  out.append(",\"sidecar_count\":");
  out.append(std::to_string(summary.sidecar_count));
  out.append(",\"trace_count\":");
  out.append(std::to_string(summary.trace_count));
  out.push_back('}');
  return out;
}

}  // namespace sv::db
