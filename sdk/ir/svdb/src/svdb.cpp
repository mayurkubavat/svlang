#include "sv/db/svdb.hpp"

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
#include "sv/base/logic4.hpp"
#include "sv/spine/canonical_path.hpp"
#include "sv/spine/overlay.hpp"

namespace sv::db {

namespace {

constexpr uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ULL;
constexpr uint64_t kFnvPrime = 0x100000001b3ULL;
constexpr uint32_t kMaxSectionCount = 8u;
constexpr uint32_t kMaxJsonDepth = 32u;

class Fnv1a64Hasher {
 public:
  void Update(std::span<const uint8_t> data) noexcept {
    for (const uint8_t b : data) {
      hash_ ^= static_cast<uint64_t>(b);
      hash_ *= kFnvPrime;
    }
  }

  void UpdateByte(uint8_t b) noexcept {
    hash_ ^= static_cast<uint64_t>(b);
    hash_ *= kFnvPrime;
  }

  void UpdateU32(uint32_t v) noexcept {
    std::array<uint8_t, 4> buf{};
    for (size_t i = 0; i < buf.size(); ++i) {
      buf[i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xffu);
    }
    Update(buf);
  }

  void UpdateU64(uint64_t v) noexcept {
    std::array<uint8_t, 8> buf{};
    for (size_t i = 0; i < buf.size(); ++i) {
      buf[i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xffu);
    }
    Update(buf);
  }

  [[nodiscard]] uint64_t Finish() const noexcept { return hash_; }

 private:
  uint64_t hash_ = kFnvOffsetBasis;
};

[[nodiscard]] uint64_t Fnv1a64(std::span<const uint8_t> data) noexcept {
  Fnv1a64Hasher hasher;
  hasher.Update(data);
  return hasher.Finish();
}

[[nodiscard]] uint64_t ComputeHeaderChecksum(std::span<const uint8_t> header_bytes) noexcept {
  Fnv1a64Hasher hasher;
  // Hash all 64 header bytes with the 8-byte header_checksum slot [48..56) zeroed.
  hasher.Update(header_bytes.subspan(0u, 48u));
  constexpr std::array<uint8_t, 8> kZeros{};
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

[[nodiscard]] std::string EscapeJson(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8u);
  out.push_back('"');
  for (const char ch : s) {
    const auto u = static_cast<unsigned char>(ch);
    switch (ch) {
      case '"':
        out.append("\\\"");
        break;
      case '\\':
        out.append("\\\\");
        break;
      case '\b':
        out.append("\\b");
        break;
      case '\f':
        out.append("\\f");
        break;
      case '\n':
        out.append("\\n");
        break;
      case '\r':
        out.append("\\r");
        break;
      case '\t':
        out.append("\\t");
        break;
      default:
        if (u < 0x20u) {
          out.append("\\u00");
          out.append(sv::FormatHex2(u));
        } else {
          out.push_back(ch);
        }
        break;
    }
  }
  out.push_back('"');
  return out;
}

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

  void Align8() {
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

struct SectionPayload {
  SectionKind kind = SectionKind::kMetadata;
  std::vector<uint8_t> bytes;
};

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
  uint64_t content_digest = 0;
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

[[nodiscard]] Result<ParsedContainer> ParseAndValidateContainer(std::span<const uint8_t> bytes) {
  if (bytes.size() < kSvdbHeaderBytes) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "invalid .svdb buffer: shorter than 64-byte header"));
  }

  for (size_t i = 0; i < kSvdbMagic.size(); ++i) {
    if (bytes[i] != kSvdbMagic[i]) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "invalid .svdb v2 magic header"));
    }
  }

  Reader hdr(bytes.subspan(kSvdbMagic.size(), kSvdbHeaderBytes - kSvdbMagic.size()));
  SV_ASSIGN_OR_RETURN(const uint32_t format_version, hdr.U32());
  SV_ASSIGN_OR_RETURN(const uint32_t flags, hdr.U32());
  SV_ASSIGN_OR_RETURN(const uint32_t section_count, hdr.U32());
  SV_ASSIGN_OR_RETURN(const uint32_t reserved, hdr.U32());
  SV_ASSIGN_OR_RETURN(const uint64_t content_digest, hdr.U64());
  SV_ASSIGN_OR_RETURN(const uint64_t total_bytes, hdr.U64());
  SV_ASSIGN_OR_RETURN(const uint64_t section_table_offset, hdr.U64());
  SV_ASSIGN_OR_RETURN(const uint64_t header_checksum, hdr.U64());
  SV_ASSIGN_OR_RETURN(const uint64_t header_padding, hdr.U64());

  if (format_version != kSvdbFormatVersion) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, sv::Format("unsupported .svdb format version {}", format_version)));
  }
  if (flags != 0u || reserved != 0u || header_padding != 0u) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "invalid .svdb header: non-zero flags, reserved, or padding"));
  }
  const uint64_t computed_hdr_csum = ComputeHeaderChecksum(bytes.subspan(0u, kSvdbHeaderBytes));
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
  if (section_table_offset < kSvdbHeaderBytes || (section_table_offset % kSvdbAlignment) != 0u ||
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
  container.content_digest = content_digest;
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
    if ((offset % kSvdbAlignment) != 0u) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, sv::Format(".svdb section '{}' offset {} is not 8-byte aligned",
                                     SectionKindName(kind), offset)));
    }
    if (offset < table_end || offset > total_bytes || byte_length > total_bytes - offset) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo,
                      sv::Format(".svdb section '{}' bounds out of range", SectionKindName(kind))));
    }

    const std::span<const uint8_t> sec_bytes =
        bytes.subspan(static_cast<size_t>(offset), static_cast<size_t>(byte_length));
    const uint64_t actual_csum = Fnv1a64(sec_bytes);
    if (actual_csum != checksum) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo,
          sv::Format(".svdb section '{}' checksum mismatch (expected {}, got {})",
                     SectionKindName(kind), FormatHex64(actual_csum), FormatHex64(checksum))));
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

  // Recompute canonical CAS content_digest across sections in SectionKind order.
  std::vector<const ParsedSectionEntry*> canonical_order;
  canonical_order.reserve(container.sections.size());
  for (const ParsedSectionEntry& entry : container.sections) {
    canonical_order.push_back(&entry);
  }
  std::ranges::sort(canonical_order, [](const ParsedSectionEntry* a, const ParsedSectionEntry* b) {
    return static_cast<uint32_t>(a->kind) < static_cast<uint32_t>(b->kind);
  });

  Fnv1a64Hasher cas_hasher;
  for (const ParsedSectionEntry* entry : canonical_order) {
    cas_hasher.UpdateU32(static_cast<uint32_t>(entry->kind));
    cas_hasher.UpdateU64(entry->byte_length);
    cas_hasher.Update(
        bytes.subspan(static_cast<size_t>(entry->offset), static_cast<size_t>(entry->byte_length)));
  }
  const uint64_t actual_digest = cas_hasher.Finish();
  if (actual_digest != container.content_digest) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo,
                    sv::Format(".svdb content_digest mismatch (expected {}, got {})",
                               FormatHex64(actual_digest), FormatHex64(container.content_digest))));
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
    std::span<const uint8_t> sec_bytes) {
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

}  // namespace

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

  // Compute deterministic CAS content_digest over all sections in canonical SectionKind order.
  Fnv1a64Hasher cas_hasher;
  for (const SectionPayload& sec : sections) {
    cas_hasher.UpdateU32(static_cast<uint32_t>(sec.kind));
    cas_hasher.UpdateU64(static_cast<uint64_t>(sec.bytes.size()));
    cas_hasher.Update(sec.bytes);
  }
  const uint64_t content_digest = cas_hasher.Finish();

  // Compute 8-byte aligned layout: [64B header][N*32B directory][aligned sections...].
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
        .checksum = Fnv1a64(sec.bytes),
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
  hdr.U32(0u);  // flags
  hdr.U32(static_cast<uint32_t>(sections.size()));
  hdr.U32(0u);  // reserved
  hdr.U64(content_digest);
  hdr.U64(total_bytes);
  hdr.U64(section_table_offset);
  hdr.U64(0u);  // header_checksum placeholder
  hdr.U64(0u);  // 8-byte zero padding to complete 64-byte aligned header
  const uint64_t header_checksum = ComputeHeaderChecksum(hdr.Data());

  Writer out;
  out.Reserve(static_cast<size_t>(total_bytes));
  out.Bytes(kSvdbMagic);
  out.U32(kSvdbFormatVersion);
  out.U32(0u);
  out.U32(static_cast<uint32_t>(sections.size()));
  out.U32(0u);
  out.U64(content_digest);
  out.U64(total_bytes);
  out.U64(section_table_offset);
  out.U64(header_checksum);
  out.U64(0u);

  for (const ParsedSectionEntry& entry : directory) {
    out.U32(static_cast<uint32_t>(entry.kind));
    out.U32(entry.flags);
    out.U64(entry.offset);
    out.U64(entry.byte_length);
    out.U64(entry.checksum);
  }

  for (const SectionPayload& section : sections) {
    out.Align8();
    out.Bytes(section.bytes);
  }
  out.Align8();

  return std::move(out.Data());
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
  summary.content_digest = container.content_digest;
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
                                             static_cast<size_t>(ll_entry->byte_length))));
    snap.logical_libraries = std::move(cat);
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
  SV_ASSIGN_OR_RETURN(const std::vector<uint8_t> bytes, ReadFileBytes(path));
  return DeserializeSvdb(bytes);
}

Result<SvdbHeaderSummary> InspectSvdbFile(const std::filesystem::path& path) {
  SV_ASSIGN_OR_RETURN(const std::vector<uint8_t> bytes, ReadFileBytes(path));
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

namespace {

void CollectImportsAndInstsFromItems(const std::vector<syntax::ModuleItem>& items,
                                     std::set<std::string>& imported_pkgs,
                                     std::set<std::string>& inst_cells) {
  for (const syntax::ModuleItem& item : items) {
    if (const auto* imp = std::get_if<syntax::ImportDecl>(&item.node); imp != nullptr) {
      if (!imp->package_name.empty() && imp->package_name != "std" &&
          imp->package_name != "$unit") {
        imported_pkgs.insert(imp->package_name);
      }
    } else if (const auto* inst = std::get_if<syntax::ModuleInstDecl>(&item.node);
               inst != nullptr) {
      if (!inst->module_type.empty()) {
        inst_cells.insert(inst->module_type);
      }
    } else if (const auto* bd = std::get_if<syntax::BindDecl>(&item.node); bd != nullptr) {
      if (!bd->inst.module_type.empty()) {
        inst_cells.insert(bd->inst.module_type);
      }
    } else if (const auto* gif = std::get_if<syntax::GenerateIfDecl>(&item.node); gif != nullptr) {
      CollectImportsAndInstsFromItems(gif->then_items, imported_pkgs, inst_cells);
      CollectImportsAndInstsFromItems(gif->else_items, imported_pkgs, inst_cells);
    } else if (const auto* gfor = std::get_if<syntax::GenerateForDecl>(&item.node);
               gfor != nullptr) {
      CollectImportsAndInstsFromItems(gfor->body_items, imported_pkgs, inst_cells);
    } else if (const auto* cls = std::get_if<syntax::ClassDecl>(&item.node); cls != nullptr) {
      for (const syntax::ImportDecl& cimp : cls->imports) {
        if (!cimp.package_name.empty() && cimp.package_name != "std" &&
            cimp.package_name != "$unit") {
          imported_pkgs.insert(cimp.package_name);
        }
      }
    }
  }
}

[[nodiscard]] uint64_t ComputeUnitContentHash(std::string_view library, std::string_view source,
                                              const std::vector<std::string>& defines) {
  Fnv1a64Hasher h;
  h.Update(
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(library.data()), library.size()));
  h.UpdateByte(0xffu);
  h.Update(
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(source.data()), source.size()));
  h.UpdateByte(0xffu);
  for (const std::string& d : defines) {
    h.Update(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(d.data()), d.size()));
    h.UpdateByte(0xfeu);
  }
  return h.Finish();
}

[[nodiscard]] uint64_t ComputeUnitInterfaceHash(const AnalyzedLibraryUnit& u) {
  Fnv1a64Hasher h;
  auto mix_str = [&](std::string_view s) {
    h.UpdateU32(static_cast<uint32_t>(s.size()));
    h.Update(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size()));
  };
  mix_str(u.library);
  for (const std::string& p : u.defined_packages) {
    mix_str("P:");
    mix_str(p);
  }
  for (const std::string& m : u.defined_modules) {
    mix_str("M:");
    mix_str(m);
  }
  for (const std::string& c : u.defined_configs) {
    mix_str("C:");
    mix_str(c);
  }
  for (const std::string& p : u.imported_packages) {
    mix_str("I:");
    mix_str(p);
  }
  for (const std::string& c : u.instantiated_cells) {
    mix_str("U:");
    mix_str(c);
  }
  return h.Finish();
}

}  // namespace

Result<AnalyzedLibraryUnit> AnalyzeLibraryUnit(std::string_view library, std::string_view path,
                                               std::string_view source,
                                               const syntax::PreprocessOptions& pp_opts,
                                               syntax::FeatureFlags features,
                                               DiagnosticBag* diags) {
  syntax::SourceManager sm;
  SV_ASSIGN_OR_RETURN(syntax::CompilationUnit cu,
                      syntax::ParseSourceString(sm, std::string(path), std::string(source), pp_opts,
                                                features, diags));

  AnalyzedLibraryUnit rec;
  rec.library = library.empty() ? "work" : std::string(library);
  rec.path = std::string(path);
  rec.source_snapshot = std::string(source);

  rec.defines.reserve(pp_opts.initial_defines.size());
  for (const auto& [k, v] : pp_opts.initial_defines) {
    rec.defines.push_back(v.empty() ? k : (k + "=" + v));
  }
  std::ranges::sort(rec.defines);
  rec.content_hash = ComputeUnitContentHash(rec.library, source, rec.defines);

  for (size_t i = 1u; i < sm.Files().size(); ++i) {
    rec.included_files.push_back(sm.Files()[i].path);
  }
  std::ranges::sort(rec.included_files);
  rec.included_files.erase(std::unique(rec.included_files.begin(), rec.included_files.end()),
                           rec.included_files.end());

  std::set<std::string> def_pkgs;
  std::set<std::string> def_mods;
  std::set<std::string> def_cfgs;
  std::set<std::string> imp_pkgs;
  std::set<std::string> inst_cells;

  CollectImportsAndInstsFromItems(cu.unit_items, imp_pkgs, inst_cells);
  for (const syntax::PackageDecl& pkg : cu.packages) {
    def_pkgs.insert(pkg.name);
    CollectImportsAndInstsFromItems(pkg.items, imp_pkgs, inst_cells);
  }
  for (const syntax::ModuleDecl& mod : cu.modules) {
    def_mods.insert(mod.name);
    if (mod.is_cell) {
      rec.is_cell = true;
    }
    CollectImportsAndInstsFromItems(mod.items, imp_pkgs, inst_cells);
  }
  for (const syntax::ConfigDecl& cfg : cu.configs) {
    def_cfgs.insert(cfg.name);
  }

  rec.defined_packages.assign(def_pkgs.begin(), def_pkgs.end());
  rec.defined_modules.assign(def_mods.begin(), def_mods.end());
  rec.defined_configs.assign(def_cfgs.begin(), def_cfgs.end());
  rec.imported_packages.assign(imp_pkgs.begin(), imp_pkgs.end());
  rec.instantiated_cells.assign(inst_cells.begin(), inst_cells.end());
  rec.interface_hash = ComputeUnitInterfaceHash(rec);
  return rec;
}

Result<AnalyzedLibraryUnit> AnalyzeLibraryFile(std::string_view library,
                                               const std::filesystem::path& path,
                                               const syntax::PreprocessOptions& pp_opts,
                                               syntax::FeatureFlags features,
                                               DiagnosticBag* diags) {
  SV_ASSIGN_OR_RETURN(const std::vector<uint8_t> bytes, ReadFileBytes(path));
  std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  return AnalyzeLibraryUnit(library, path.string(), text, pp_opts, features, diags);
}

void BuildLibraryDependencyGraph(LogicalLibraryCatalog& catalog) {
  std::vector<std::string> order = catalog.search_order;
  for (const AnalyzedLibraryUnit& u : catalog.units) {
    if (std::ranges::find(order, u.library) == order.end()) {
      order.push_back(u.library);
    }
  }

  std::unordered_map<std::string, std::vector<size_t>> pkg_providers;
  std::unordered_map<std::string, std::vector<size_t>> mod_providers;
  for (size_t i = 0; i < catalog.units.size(); ++i) {
    for (const std::string& p : catalog.units[i].defined_packages) {
      pkg_providers[p].push_back(i);
    }
    for (const std::string& m : catalog.units[i].defined_modules) {
      mod_providers[m].push_back(i);
    }
  }

  auto pick_provider = [&](const std::string& from_lib,
                           const std::vector<size_t>& cands) -> std::optional<size_t> {
    if (cands.empty()) {
      return std::nullopt;
    }
    for (const size_t idx : cands) {
      if (catalog.units[idx].library == from_lib) {
        return idx;
      }
    }
    for (const std::string& lib : order) {
      for (const size_t idx : cands) {
        if (catalog.units[idx].library == lib) {
          return idx;
        }
      }
    }
    return cands.front();
  };

  std::vector<LibraryDependencyEdge> edges;
  for (size_t i = 0; i < catalog.units.size(); ++i) {
    const AnalyzedLibraryUnit& u = catalog.units[i];
    for (const std::string& pkg : u.imported_packages) {
      if (const auto it = pkg_providers.find(pkg); it != pkg_providers.end()) {
        if (const auto target = pick_provider(u.library, it->second);
            target.has_value() && *target != i) {
          edges.push_back(LibraryDependencyEdge{
              .from_library = u.library,
              .from_path = u.path,
              .to_library = catalog.units[*target].library,
              .to_path = catalog.units[*target].path,
              .kind = LibraryDepKind::kPackageImport,
              .symbol = pkg,
          });
        }
      }
    }
    for (const std::string& cell : u.instantiated_cells) {
      if (const auto it = mod_providers.find(cell); it != mod_providers.end()) {
        if (const auto target = pick_provider(u.library, it->second);
            target.has_value() && *target != i) {
          edges.push_back(LibraryDependencyEdge{
              .from_library = u.library,
              .from_path = u.path,
              .to_library = catalog.units[*target].library,
              .to_path = catalog.units[*target].path,
              .kind = LibraryDepKind::kCellInstantiation,
              .symbol = cell,
          });
        }
      }
    }
  }

  auto edge_key = [](const LibraryDependencyEdge& e) {
    return std::tie(e.from_library, e.from_path, e.to_library, e.to_path, e.kind, e.symbol);
  };
  std::ranges::sort(edges, [&](const LibraryDependencyEdge& a, const LibraryDependencyEdge& b) {
    return edge_key(a) < edge_key(b);
  });
  edges.erase(std::unique(edges.begin(), edges.end(),
                          [&](const LibraryDependencyEdge& a, const LibraryDependencyEdge& b) {
                            return edge_key(a) == edge_key(b);
                          }),
              edges.end());
  catalog.dependencies = std::move(edges);
}

std::vector<std::pair<std::string, std::string>> ComputeInvalidatedLibraryUnits(
    const LogicalLibraryCatalog& catalog,
    std::span<const std::pair<std::string, std::string>> changed_units) {
  auto make_key = [](const std::string& lib, const std::string& path) { return lib + '\0' + path; };
  std::unordered_map<std::string, std::vector<std::pair<std::string, std::string>>> rev;
  for (const LibraryDependencyEdge& e : catalog.dependencies) {
    rev[make_key(e.to_library, e.to_path)].emplace_back(e.from_library, e.from_path);
  }

  std::set<std::pair<std::string, std::string>> visited;
  std::deque<std::pair<std::string, std::string>> q;
  for (const auto& seed : changed_units) {
    if (visited.insert(seed).second) {
      q.push_back(seed);
    }
  }
  while (!q.empty()) {
    const auto cur = q.front();
    q.pop_front();
    if (const auto it = rev.find(make_key(cur.first, cur.second)); it != rev.end()) {
      for (const auto& dep : it->second) {
        if (visited.insert(dep).second) {
          q.push_back(dep);
        }
      }
    }
  }
  return std::vector<std::pair<std::string, std::string>>(visited.begin(), visited.end());
}

Result<syntax::CompilationUnit> AssembleCompilationUnitFromCatalog(
    const LogicalLibraryCatalog& catalog, syntax::SourceManager& sources,
    std::span<const std::string> library_order, syntax::FeatureFlags features,
    DiagnosticBag* diags) {
  std::vector<std::string> order(library_order.begin(), library_order.end());
  if (order.empty()) {
    order = catalog.search_order;
  }
  for (const AnalyzedLibraryUnit& u : catalog.units) {
    if (std::ranges::find(order, u.library) == order.end()) {
      order.push_back(u.library);
    }
  }
  auto lib_rank = [&](std::string_view lib) -> size_t {
    for (size_t i = 0; i < order.size(); ++i) {
      if (order[i] == lib) {
        return i;
      }
    }
    return order.size();
  };

  // Order units so library priority is respected for modules while package providers
  // precede package importers (Kahn topological sort on package-import edges).
  const size_t n = catalog.units.size();
  std::unordered_map<std::string, size_t> pkg_definer;
  for (size_t i = 0; i < n; ++i) {
    for (const std::string& p : catalog.units[i].defined_packages) {
      pkg_definer.try_emplace(p, i);
    }
  }
  std::vector<std::vector<size_t>> adj(n);
  std::vector<size_t> indeg(n, 0u);
  for (size_t i = 0; i < n; ++i) {
    std::unordered_set<size_t> added_deps;
    for (const std::string& imp : catalog.units[i].imported_packages) {
      if (const auto it = pkg_definer.find(imp);
          it != pkg_definer.end() && it->second != i && added_deps.insert(it->second).second) {
        adj[it->second].push_back(i);
        ++indeg[i];
      }
    }
  }

  std::vector<size_t> ready;
  for (size_t i = 0; i < n; ++i) {
    if (indeg[i] == 0u) {
      ready.push_back(i);
    }
  }
  auto cmp_unit = [&](size_t a, size_t b) {
    const size_t ra = lib_rank(catalog.units[a].library);
    const size_t rb = lib_rank(catalog.units[b].library);
    if (ra != rb) {
      return ra < rb;
    }
    return catalog.units[a].path < catalog.units[b].path;
  };
  std::vector<size_t> pkg_topo;
  pkg_topo.reserve(n);
  while (!ready.empty()) {
    std::ranges::sort(ready, cmp_unit);
    const size_t cur = ready.front();
    ready.erase(ready.begin());
    pkg_topo.push_back(cur);
    for (const size_t nxt : adj[cur]) {
      if (--indeg[nxt] == 0u) {
        ready.push_back(nxt);
      }
    }
  }
  for (size_t i = 0; i < n; ++i) {
    if (std::ranges::find(pkg_topo, i) == pkg_topo.end()) {
      pkg_topo.push_back(i);
    }
  }

  // Parse each analyzed unit (from persisted source_snapshot or on-disk file) and merge.
  std::vector<syntax::CompilationUnit> parsed(n);
  for (size_t i = 0; i < n; ++i) {
    const AnalyzedLibraryUnit& u = catalog.units[i];
    std::string src_text = u.source_snapshot;
    if (src_text.empty() && std::filesystem::is_regular_file(u.path)) {
      SV_ASSIGN_OR_RETURN(const std::vector<uint8_t> bytes, ReadFileBytes(u.path));
      src_text.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
    syntax::PreprocessOptions pp_opts;
    for (const std::string& d : u.defines) {
      const size_t eq = d.find('=');
      if (eq == std::string::npos) {
        pp_opts.initial_defines.emplace(d, "");
      } else {
        pp_opts.initial_defines.emplace(d.substr(0, eq), d.substr(eq + 1u));
      }
    }
    for (const std::string& inc : u.include_dirs) {
      sources.AddIncludeDir(inc);
    }
    SV_ASSIGN_OR_RETURN(parsed[i], syntax::ParseSourceString(sources, u.path, std::move(src_text),
                                                             pp_opts, features, diags));
    for (syntax::ModuleDecl& m : parsed[i].modules) {
      m.library_name = u.library;
    }
  }

  syntax::CompilationUnit merged;
  // Merge packages in package-topological order.
  for (const size_t idx : pkg_topo) {
    for (syntax::PackageDecl& p : parsed[idx].packages) {
      merged.packages.push_back(std::move(p));
    }
    for (syntax::ModuleItem& ui : parsed[idx].unit_items) {
      merged.unit_items.push_back(std::move(ui));
    }
    for (syntax::ConfigDecl& cfg : parsed[idx].configs) {
      merged.configs.push_back(std::move(cfg));
    }
  }

  // Merge modules in library search order so default name resolution honors `library_order`.
  std::vector<size_t> mod_order(n);
  for (size_t i = 0; i < n; ++i) {
    mod_order[i] = i;
  }
  std::ranges::sort(mod_order, cmp_unit);
  for (const size_t idx : mod_order) {
    for (syntax::ModuleDecl& m : parsed[idx].modules) {
      merged.modules.push_back(std::move(m));
    }
  }
  return merged;
}

Result<sema::ElaboratedDesign> ElaborateFromCatalog(const LogicalLibraryCatalog& catalog,
                                                    syntax::CompilationUnit& out_unit,
                                                    syntax::SourceManager& out_sources,
                                                    const sema::ElaborateOptions& elab_opts,
                                                    std::span<const std::string> library_order,
                                                    syntax::FeatureFlags features) {
  SV_ASSIGN_OR_RETURN(
      out_unit, AssembleCompilationUnitFromCatalog(catalog, out_sources, library_order, features,
                                                   elab_opts.diagnostics));
  sema::ElaborateOptions opts = elab_opts;
  if (opts.sources == nullptr) {
    opts.sources = &out_sources;
  }
  return sema::Elaborate(out_unit, opts);
}

}  // namespace sv::db
