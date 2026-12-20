/// @file
/// @brief Checksummed `.svkdb` v1 knowledge-database serializer, hardened deserializer, and query
/// helpers.
///
/// Invariant: verifies FNV-1a checksum, bounds-checks counts before `.reserve()`, caps `Logic4`
/// width, and validates all enum tags.

#include "sv/kdb/kdb.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/format.hpp"
#include "sv/base/json.hpp"
#include "sv/ir_rtl/emit.hpp"

namespace sv::kdb {

namespace {

constexpr std::array<uint8_t, 8> kMagic = {'S', 'V', 'K', 'D', 'B', '\x01', '\x00', '\x00'};
constexpr uint32_t kMaxKdbLogicWidth = 1u << 20u;
constexpr uint32_t kMaxKdbRecordCount = 1u << 24u;

Result<ir_rtl::ValueKind> DecodeValueKind(uint8_t raw) {
  if (raw > static_cast<uint8_t>(ir_rtl::ValueKind::kAnyConst)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svkdb ValueKind tag {}", raw)));
  }
  return static_cast<ir_rtl::ValueKind>(raw);
}

Result<ir_rtl::NetOp> DecodeNetOp(uint8_t raw) {
  if (raw > static_cast<uint8_t>(ir_rtl::NetOp::kIsUnknown)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svkdb NetOp tag {}", raw)));
  }
  return static_cast<ir_rtl::NetOp>(raw);
}

Result<ir_rtl::Edge> DecodeEdge(uint8_t raw) {
  if (raw > static_cast<uint8_t>(ir_rtl::Edge::kNegedge)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svkdb Edge tag {}", raw)));
  }
  return static_cast<ir_rtl::Edge>(raw);
}

Result<syntax::PortDir> DecodePortDir(uint8_t raw) {
  if (raw > static_cast<uint8_t>(syntax::PortDir::kRef)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svkdb PortDir tag {}", raw)));
  }
  return static_cast<syntax::PortDir>(raw);
}

Result<ir_rtl::CheckKind> DecodeCheckKind(uint8_t raw) {
  if (raw > static_cast<uint8_t>(ir_rtl::CheckKind::kCover)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svkdb CheckKind tag {}", raw)));
  }
  return static_cast<ir_rtl::CheckKind>(raw);
}

Result<ir_power::ClampValue> DecodeClampValue(uint8_t raw) {
  if (raw > static_cast<uint8_t>(ir_power::ClampValue::kAny)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("invalid .svkdb ClampValue tag {}", raw)));
  }
  return static_cast<ir_power::ClampValue>(raw);
}

uint64_t Fnv1a64(const uint8_t* data, size_t len) noexcept {
  uint64_t h = 0xcbf29ce484222325ULL;
  for (size_t i = 0; i < len; ++i) {
    h ^= static_cast<uint64_t>(data[i]);
    h *= 0x100000001b3ULL;
  }
  return h;
}

class Writer {
 public:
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
  void Str(std::string_view s) {
    U32(static_cast<uint32_t>(s.size()));
    buf_.insert(buf_.end(), s.begin(), s.end());
  }
  void Logic(const Logic4& lv) {
    U32(lv.Width());
    Bool(lv.IsSigned());
    std::string bits;
    bits.reserve(lv.Width());
    for (uint32_t i = 0; i < lv.Width(); ++i) {
      switch (lv.Bit(i)) {
        case Bit4::kZero:
          bits.push_back('0');
          break;
        case Bit4::kOne:
          bits.push_back('1');
          break;
        case Bit4::kX:
          bits.push_back('x');
          break;
        case Bit4::kZ:
          bits.push_back('z');
          break;
      }
    }
    Str(bits);
  }
  std::vector<uint8_t>& Data() { return buf_; }

 private:
  std::vector<uint8_t> buf_;
};

class Reader {
 public:
  Reader(const uint8_t* data, size_t len) : data_(data), len_(len) {}

  Result<uint8_t> U8() {
    if (pos_ + 1 > len_) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated .svkdb stream (u8)"));
    }
    return data_[pos_++];
  }
  Result<bool> Bool() {
    SV_ASSIGN_OR_RETURN(uint8_t b, U8());
    return b != 0u;
  }
  Result<uint32_t> U32() {
    if (pos_ + 4 > len_) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated .svkdb stream (u32)"));
    }
    uint32_t v = 0;
    for (uint32_t i = 0; i < 4u; ++i) {
      v |= static_cast<uint32_t>(data_[pos_++]) << (i * 8u);
    }
    return v;
  }
  Result<uint64_t> U64() {
    if (pos_ + 8 > len_) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated .svkdb stream (u64)"));
    }
    uint64_t v = 0;
    for (uint32_t i = 0; i < 8u; ++i) {
      v |= static_cast<uint64_t>(data_[pos_++]) << (i * 8u);
    }
    return v;
  }
  Result<std::string> Str() {
    SV_ASSIGN_OR_RETURN(uint32_t n, U32());
    if (pos_ + n > len_) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated .svkdb stream (str)"));
    }
    std::string out(reinterpret_cast<const char*>(data_ + pos_), n);
    pos_ += n;
    return out;
  }
  [[nodiscard]] size_t Remaining() const noexcept { return len_ - pos_; }

  Status CheckCount(uint32_t count, size_t min_bytes_per_elem, std::string_view what) const {
    if (count > kMaxKdbRecordCount ||
        (min_bytes_per_elem > 0u &&
         static_cast<size_t>(count) > Remaining() / min_bytes_per_elem)) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo,
          sv::Format("corrupted .svkdb {} count {} exceeds stream bounds", what, count)));
    }
    return OkStatus();
  }

  Result<Logic4> Logic() {
    SV_ASSIGN_OR_RETURN(uint32_t w, U32());
    if (w > kMaxKdbLogicWidth) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo,
          sv::Format(".svkdb Logic4 width {} exceeds maximum {}", w, kMaxKdbLogicWidth)));
    }
    SV_ASSIGN_OR_RETURN(bool is_s, Bool());
    SV_ASSIGN_OR_RETURN(std::string bits, Str());
    const uint32_t eff_w = (w == 0u) ? 1u : w;
    if (bits.size() > eff_w) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, ".svkdb Logic4 bit payload exceeds declared width"));
    }
    Logic4 lv = Logic4::Zero(eff_w, is_s);
    for (uint32_t i = 0; i < bits.size(); ++i) {
      Bit4 b = Bit4::kZero;
      if (bits[i] == '0') {
        b = Bit4::kZero;
      } else if (bits[i] == '1') {
        b = Bit4::kOne;
      } else if (bits[i] == 'x') {
        b = Bit4::kX;
      } else if (bits[i] == 'z') {
        b = Bit4::kZ;
      } else {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, ".svkdb Logic4 contains invalid 4-state bit character"));
      }
      lv.SetBit(i, b);
    }
    return lv;
  }

 private:
  const uint8_t* data_;
  size_t len_;
  size_t pos_ = 0;
};

using sv::base::EscapeJson;

std::string_view Trim(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1);
  }
  return s;
}

}  // namespace

Result<std::vector<uint8_t>> SerializeKdb(const KdbSnapshot& snapshot) {
  SV_RETURN_IF_ERROR(snapshot.netlist.VerifyTopology());

  Writer w;
  for (uint8_t b : kMagic) {
    w.U8(b);
  }
  w.U32(snapshot.format_version);
  w.Str(snapshot.producer);

  const ir_rtl::Netlist& nl = snapshot.netlist;
  w.Str(nl.top_name);

  // Values
  w.U32(static_cast<uint32_t>(nl.values.size()));
  for (const ir_rtl::ValueNode& vn : nl.values) {
    w.U8(static_cast<uint8_t>(vn.kind));
    w.U8(static_cast<uint8_t>(vn.op));
    w.U32(vn.width);
    w.Bool(vn.is_signed);
    w.Bool(vn.four_state);
    w.Logic(vn.const_val);
    w.U32(static_cast<uint32_t>(vn.args.size()));
    for (ir_rtl::ValueId a : vn.args) {
      w.U32(a.raw);
    }
    w.U32(vn.slice_lo);
    w.U32(vn.slice_hi);
    w.U32(vn.state_id.raw);
    w.U32(vn.mem_id.raw);
    w.Str(vn.name);
  }

  // States
  w.U32(static_cast<uint32_t>(nl.states.size()));
  for (const ir_rtl::State& st : nl.states) {
    w.Str(st.name);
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
  }

  // Memories
  w.U32(static_cast<uint32_t>(nl.memories.size()));
  for (const ir_rtl::Memory& m : nl.memories) {
    w.Str(m.name);
    w.U32(m.addr_width);
    w.U32(m.data_width);
    w.U32(m.depth);
    w.U32(static_cast<uint32_t>(m.writes.size()));
    for (const ir_rtl::MemWritePort& wp : m.writes) {
      w.Bool(wp.clock.has_value());
      if (wp.clock.has_value()) {
        w.U32(wp.clock->signal.raw);
        w.U8(static_cast<uint8_t>(wp.clock->edge));
      }
      w.U32(wp.enable.raw);
      w.U32(wp.addr.raw);
      w.U32(wp.data.raw);
    }
  }

  // Ports
  w.U32(static_cast<uint32_t>(nl.ports.size()));
  for (const ir_rtl::TopPort& p : nl.ports) {
    w.Str(p.name);
    w.U8(static_cast<uint8_t>(p.dir));
    w.U32(p.width);
    w.Bool(p.is_signed);
    w.Bool(p.four_state);
    w.U32(p.value.raw);
  }

  // Checks
  w.U32(static_cast<uint32_t>(nl.checks.size()));
  for (const ir_rtl::Check& c : nl.checks) {
    w.U8(static_cast<uint8_t>(c.kind));
    w.Str(c.name);
    w.Bool(c.clock.has_value());
    if (c.clock.has_value()) {
      w.U32(c.clock->signal.raw);
      w.U8(static_cast<uint8_t>(c.clock->edge));
    }
    w.U32(c.enable.raw);
    w.U32(c.cond.raw);
    w.Bool(c.is_concurrent);
  }

  // Optional UPF 3.1 PowerIntent summary
  w.Bool(snapshot.power_intent.has_value());
  if (snapshot.power_intent.has_value()) {
    const ir_power::PowerIntent& pi = *snapshot.power_intent;
    w.Str(pi.upf_version);
    w.Str(pi.top_scope);
    w.U32(static_cast<uint32_t>(pi.domains.size()));
    for (const ir_power::PowerDomain& d : pi.domains) {
      w.Str(d.name);
      w.Str(d.scope);
      w.Str(d.primary_supply_set);
      w.Str(d.primary_power_net);
    }
    w.U32(static_cast<uint32_t>(pi.switches.size()));
    for (const ir_power::PowerSwitch& sw : pi.switches) {
      w.Str(sw.name);
      w.Str(sw.domain);
      w.Str(sw.input_supply);
      w.Str(sw.output_supply);
      w.Str(sw.control_port);
    }
    w.U32(static_cast<uint32_t>(pi.isolations.size()));
    for (const ir_power::IsolationRule& iso : pi.isolations) {
      w.Str(iso.name);
      w.Str(iso.domain);
      w.Str(iso.isolation_signal);
      w.U8(static_cast<uint8_t>(iso.clamp_value));
    }
  }

  // Append 64-bit FNV-1a checksum over all preceding bytes.
  const uint64_t csum = Fnv1a64(w.Data().data(), w.Data().size());
  w.U64(csum);
  return std::move(w.Data());
}

Result<KdbSnapshot> DeserializeKdb(const std::vector<uint8_t>& bytes) {
  if (bytes.size() < 16) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "invalid .svkdb file: too short (< 16 bytes)"));
  }
  if (std::memcmp(bytes.data(), kMagic.data(), kMagic.size()) != 0) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid .svkdb magic header"));
  }
  const size_t payload_len = bytes.size() - 8;
  const uint64_t expected_csum = Fnv1a64(bytes.data(), payload_len);
  Reader tail(bytes.data() + payload_len, 8);
  SV_ASSIGN_OR_RETURN(uint64_t stored_csum, tail.U64());
  if (stored_csum != expected_csum) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        sv::Format(".svkdb checksum mismatch (expected {}, got {})", expected_csum, stored_csum)));
  }

  Reader r(bytes.data() + sizeof(kMagic), payload_len - sizeof(kMagic));
  KdbSnapshot snap;
  SV_ASSIGN_OR_RETURN(snap.format_version, r.U32());
  if (snap.format_version != kSvkdbFormatVersion) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, sv::Format("unsupported .svkdb format version {}", snap.format_version)));
  }
  SV_ASSIGN_OR_RETURN(snap.producer, r.Str());
  SV_ASSIGN_OR_RETURN(snap.netlist.top_name, r.Str());

  SV_ASSIGN_OR_RETURN(uint32_t nvals, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nvals, 36u, "values"));
  snap.netlist.values.reserve(nvals);
  for (uint32_t i = 0; i < nvals; ++i) {
    ir_rtl::ValueNode vn;
    SV_ASSIGN_OR_RETURN(uint8_t k, r.U8());
    SV_ASSIGN_OR_RETURN(uint8_t op, r.U8());
    SV_ASSIGN_OR_RETURN(vn.kind, DecodeValueKind(k));
    SV_ASSIGN_OR_RETURN(vn.op, DecodeNetOp(op));
    SV_ASSIGN_OR_RETURN(vn.width, r.U32());
    SV_ASSIGN_OR_RETURN(vn.is_signed, r.Bool());
    SV_ASSIGN_OR_RETURN(vn.four_state, r.Bool());
    SV_ASSIGN_OR_RETURN(vn.const_val, r.Logic());
    SV_ASSIGN_OR_RETURN(uint32_t nargs, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(nargs, 4u, "value args"));
    vn.args.reserve(nargs);
    for (uint32_t a = 0; a < nargs; ++a) {
      SV_ASSIGN_OR_RETURN(uint32_t raw, r.U32());
      vn.args.emplace_back(raw);
    }
    SV_ASSIGN_OR_RETURN(vn.slice_lo, r.U32());
    SV_ASSIGN_OR_RETURN(vn.slice_hi, r.U32());
    SV_ASSIGN_OR_RETURN(vn.state_id.raw, r.U32());
    SV_ASSIGN_OR_RETURN(vn.mem_id.raw, r.U32());
    SV_ASSIGN_OR_RETURN(vn.name, r.Str());
    snap.netlist.values.push_back(std::move(vn));
  }

  SV_ASSIGN_OR_RETURN(uint32_t nstates, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nstates, 22u, "states"));
  snap.netlist.states.reserve(nstates);
  for (uint32_t i = 0; i < nstates; ++i) {
    ir_rtl::State st;
    SV_ASSIGN_OR_RETURN(st.name, r.Str());
    SV_ASSIGN_OR_RETURN(st.width, r.U32());
    SV_ASSIGN_OR_RETURN(st.is_signed, r.Bool());
    SV_ASSIGN_OR_RETURN(st.four_state, r.Bool());
    SV_ASSIGN_OR_RETURN(st.is_latch, r.Bool());
    SV_ASSIGN_OR_RETURN(bool has_clk, r.Bool());
    if (has_clk) {
      SV_ASSIGN_OR_RETURN(uint32_t csig, r.U32());
      SV_ASSIGN_OR_RETURN(uint8_t cedge, r.U8());
      SV_ASSIGN_OR_RETURN(ir_rtl::Edge edge, DecodeEdge(cedge));
      st.clock = ir_rtl::ClockSpec{.signal = ir_rtl::ValueId(csig), .edge = edge};
    }
    SV_ASSIGN_OR_RETURN(bool has_arst, r.Bool());
    if (has_arst) {
      SV_ASSIGN_OR_RETURN(uint32_t rsig, r.U32());
      SV_ASSIGN_OR_RETURN(bool ah, r.Bool());
      SV_ASSIGN_OR_RETURN(uint32_t rval, r.U32());
      st.async_reset = ir_rtl::AsyncReset{
          .signal = ir_rtl::ValueId(rsig), .active_high = ah, .value = ir_rtl::ValueId(rval)};
    }
    SV_ASSIGN_OR_RETURN(bool has_init, r.Bool());
    if (has_init) {
      SV_ASSIGN_OR_RETURN(st.init, r.Logic());
    }
    SV_ASSIGN_OR_RETURN(st.value_id.raw, r.U32());
    SV_ASSIGN_OR_RETURN(st.next.raw, r.U32());
    snap.netlist.states.push_back(std::move(st));
  }

  SV_ASSIGN_OR_RETURN(uint32_t nmems, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nmems, 20u, "memories"));
  snap.netlist.memories.reserve(nmems);
  for (uint32_t i = 0; i < nmems; ++i) {
    ir_rtl::Memory m;
    SV_ASSIGN_OR_RETURN(m.name, r.Str());
    SV_ASSIGN_OR_RETURN(m.addr_width, r.U32());
    SV_ASSIGN_OR_RETURN(m.data_width, r.U32());
    SV_ASSIGN_OR_RETURN(m.depth, r.U32());
    SV_ASSIGN_OR_RETURN(uint32_t nw, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(nw, 13u, "memory write ports"));
    m.writes.reserve(nw);
    for (uint32_t j = 0; j < nw; ++j) {
      ir_rtl::MemWritePort wp;
      SV_ASSIGN_OR_RETURN(bool has_clk, r.Bool());
      if (has_clk) {
        SV_ASSIGN_OR_RETURN(uint32_t csig, r.U32());
        SV_ASSIGN_OR_RETURN(uint8_t cedge, r.U8());
        SV_ASSIGN_OR_RETURN(ir_rtl::Edge edge, DecodeEdge(cedge));
        wp.clock = ir_rtl::ClockSpec{.signal = ir_rtl::ValueId(csig), .edge = edge};
      }
      SV_ASSIGN_OR_RETURN(wp.enable.raw, r.U32());
      SV_ASSIGN_OR_RETURN(wp.addr.raw, r.U32());
      SV_ASSIGN_OR_RETURN(wp.data.raw, r.U32());
      m.writes.push_back(wp);
    }
    snap.netlist.memories.push_back(std::move(m));
  }

  SV_ASSIGN_OR_RETURN(uint32_t nports, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nports, 15u, "ports"));
  snap.netlist.ports.reserve(nports);
  for (uint32_t i = 0; i < nports; ++i) {
    ir_rtl::TopPort p;
    SV_ASSIGN_OR_RETURN(p.name, r.Str());
    SV_ASSIGN_OR_RETURN(uint8_t d, r.U8());
    SV_ASSIGN_OR_RETURN(p.dir, DecodePortDir(d));
    SV_ASSIGN_OR_RETURN(p.width, r.U32());
    SV_ASSIGN_OR_RETURN(p.is_signed, r.Bool());
    SV_ASSIGN_OR_RETURN(p.four_state, r.Bool());
    SV_ASSIGN_OR_RETURN(p.value.raw, r.U32());
    snap.netlist.ports.push_back(std::move(p));
  }

  SV_ASSIGN_OR_RETURN(uint32_t nchecks, r.U32());
  SV_RETURN_IF_ERROR(r.CheckCount(nchecks, 15u, "checks"));
  snap.netlist.checks.reserve(nchecks);
  for (uint32_t i = 0; i < nchecks; ++i) {
    ir_rtl::Check c;
    SV_ASSIGN_OR_RETURN(uint8_t k, r.U8());
    SV_ASSIGN_OR_RETURN(c.kind, DecodeCheckKind(k));
    SV_ASSIGN_OR_RETURN(c.name, r.Str());
    SV_ASSIGN_OR_RETURN(bool has_clk, r.Bool());
    if (has_clk) {
      SV_ASSIGN_OR_RETURN(uint32_t csig, r.U32());
      SV_ASSIGN_OR_RETURN(uint8_t cedge, r.U8());
      SV_ASSIGN_OR_RETURN(ir_rtl::Edge edge, DecodeEdge(cedge));
      c.clock = ir_rtl::ClockSpec{.signal = ir_rtl::ValueId(csig), .edge = edge};
    }
    SV_ASSIGN_OR_RETURN(c.enable.raw, r.U32());
    SV_ASSIGN_OR_RETURN(c.cond.raw, r.U32());
    SV_ASSIGN_OR_RETURN(c.is_concurrent, r.Bool());
    snap.netlist.checks.push_back(std::move(c));
  }

  SV_ASSIGN_OR_RETURN(bool has_pi, r.Bool());
  if (has_pi) {
    ir_power::PowerIntent pi;
    SV_ASSIGN_OR_RETURN(pi.upf_version, r.Str());
    SV_ASSIGN_OR_RETURN(pi.top_scope, r.Str());
    SV_ASSIGN_OR_RETURN(uint32_t nd, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(nd, 16u, "power domains"));
    pi.domains.reserve(nd);
    for (uint32_t i = 0; i < nd; ++i) {
      ir_power::PowerDomain d;
      SV_ASSIGN_OR_RETURN(d.name, r.Str());
      SV_ASSIGN_OR_RETURN(d.scope, r.Str());
      SV_ASSIGN_OR_RETURN(d.primary_supply_set, r.Str());
      SV_ASSIGN_OR_RETURN(d.primary_power_net, r.Str());
      pi.domains.push_back(std::move(d));
    }
    SV_ASSIGN_OR_RETURN(uint32_t nsw, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(nsw, 20u, "power switches"));
    pi.switches.reserve(nsw);
    for (uint32_t i = 0; i < nsw; ++i) {
      ir_power::PowerSwitch sw;
      SV_ASSIGN_OR_RETURN(sw.name, r.Str());
      SV_ASSIGN_OR_RETURN(sw.domain, r.Str());
      SV_ASSIGN_OR_RETURN(sw.input_supply, r.Str());
      SV_ASSIGN_OR_RETURN(sw.output_supply, r.Str());
      SV_ASSIGN_OR_RETURN(sw.control_port, r.Str());
      pi.switches.push_back(std::move(sw));
    }
    SV_ASSIGN_OR_RETURN(uint32_t ni, r.U32());
    SV_RETURN_IF_ERROR(r.CheckCount(ni, 13u, "isolation rules"));
    pi.isolations.reserve(ni);
    for (uint32_t i = 0; i < ni; ++i) {
      ir_power::IsolationRule iso;
      SV_ASSIGN_OR_RETURN(iso.name, r.Str());
      SV_ASSIGN_OR_RETURN(iso.domain, r.Str());
      SV_ASSIGN_OR_RETURN(iso.isolation_signal, r.Str());
      SV_ASSIGN_OR_RETURN(uint8_t cl, r.U8());
      SV_ASSIGN_OR_RETURN(iso.clamp_value, DecodeClampValue(cl));
      pi.isolations.push_back(std::move(iso));
    }
    snap.power_intent = std::move(pi);
  }

  SV_RETURN_IF_ERROR(snap.netlist.VerifyTopology());
  return snap;
}

Status SaveKdbFile(const KdbSnapshot& snapshot, const std::filesystem::path& path) {
  SV_ASSIGN_OR_RETURN(auto bytes, SerializeKdb(snapshot));
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("failed to write '{}'", path.string())));
  }
  ofs.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
  if (!ofs.good()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("I/O error writing '{}'", path.string())));
  }
  return OkStatus();
}

Result<KdbSnapshot> LoadKdbFile(const std::filesystem::path& path) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("failed to open '{}'", path.string())));
  }
  ifs.seekg(0, std::ios::end);
  const std::streampos end_pos = ifs.tellg();
  std::vector<uint8_t> bytes;
  if (end_pos > 0) {
    ifs.seekg(0, std::ios::beg);
    bytes.resize(static_cast<size_t>(end_pos));
    ifs.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    bytes.resize(static_cast<size_t>(ifs.gcount()));
  }
  return DeserializeKdb(bytes);
}

Result<InformalBundleResult> EmitInformalBundle(const KdbSnapshot& snapshot,
                                                const std::filesystem::path& out_dir) {
  std::error_code ec;
  std::filesystem::create_directories(out_dir, ec);
  if (ec) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, sv::Format("failed to create bundle dir '{}'", out_dir.string())));
  }

  InformalBundleResult res;
  res.btor2_path = out_dir / "design.btor2";
  res.aiger_path = out_dir / "design.aag";
  res.kdb_path = out_dir / "design.svkdb";
  res.manifest_path = out_dir / "manifest.json";

  SV_ASSIGN_OR_RETURN(std::string btor2, ir_rtl::EmitBtor2(snapshot.netlist));
  SV_ASSIGN_OR_RETURN(std::string aag, ir_rtl::EmitAigerAscii(snapshot.netlist));
  SV_RETURN_IF_ERROR(SaveKdbFile(snapshot, res.kdb_path));

  auto write_text = [](const std::filesystem::path& p, const std::string& content) -> Status {
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, sv::Format("failed to write '{}'", p.string())));
    }
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    return ofs.good() ? OkStatus()
                      : std::unexpected(Error::Make(ErrorCode::kIo, "I/O write failure"));
  };

  SV_RETURN_IF_ERROR(write_text(res.btor2_path, btor2));
  SV_RETURN_IF_ERROR(write_text(res.aiger_path, aag));

  if (snapshot.power_intent.has_value()) {
    res.power_json_path = out_dir / "power_intent.json";
    SV_RETURN_IF_ERROR(
        write_text(*res.power_json_path, ir_power::DumpPowerIntentJson(*snapshot.power_intent)));
  }

  std::string manifest;
  manifest += "{\n";
  manifest += "  \"schema\": \"svlang-informal-bundle/v1\",\n";
  manifest += sv::Format("  \"producer\": {},\n", EscapeJson(snapshot.producer));
  manifest += sv::Format("  \"top\": {},\n", EscapeJson(snapshot.netlist.top_name));
  manifest += "  \"btor2\": \"design.btor2\",\n";
  manifest += "  \"aiger\": \"design.aag\",\n";
  manifest += "  \"svkdb\": \"design.svkdb\",\n";
  manifest += sv::Format("  \"has_power_intent\": {},\n",
                         snapshot.power_intent.has_value() ? "true" : "false");
  manifest += sv::Format(
      "  \"stats\": {\"values\": {}, \"states\": {}, \"memories\": {}, "
      "\"ports\": {}, \"checks\": {}}\n",
      snapshot.netlist.values.size(), snapshot.netlist.states.size(),
      snapshot.netlist.memories.size(), snapshot.netlist.ports.size(),
      snapshot.netlist.checks.size());
  manifest += "}\n";
  SV_RETURN_IF_ERROR(write_text(res.manifest_path, manifest));

  return res;
}

Result<WitnessTrace> ParseBtor2Witness(std::string_view witness_text, const ir_rtl::Netlist& nl) {
  std::vector<std::string> input_names;
  for (const ir_rtl::ValueNode& vn : nl.values) {
    if (vn.kind == ir_rtl::ValueKind::kInput || vn.kind == ir_rtl::ValueKind::kAnySeq) {
      input_names.push_back(vn.name);
    }
  }
  std::vector<std::string> state_names;
  state_names.reserve(nl.states.size());
  for (const ir_rtl::State& st : nl.states) {
    state_names.push_back(st.name);
  }

  WitnessTrace trace;
  std::map<uint32_t, WitnessFrame> frames;
  bool in_inputs = false;
  bool in_states = false;
  uint32_t cur_cycle = 0;

  size_t pos = 0;
  while (pos < witness_text.size()) {
    const size_t nl_pos = witness_text.find('\n', pos);
    const std::string_view line =
        Trim(nl_pos == std::string_view::npos ? witness_text.substr(pos)
                                              : witness_text.substr(pos, nl_pos - pos));
    pos = (nl_pos == std::string_view::npos) ? witness_text.size() : nl_pos + 1;

    if (line.empty() || line[0] == ';') {
      continue;
    }
    if (line == ".") {
      break;
    }
    if (line == "sat") {
      continue;
    }
    if (line[0] == 'b' || line[0] == 'j') {
      trace.property_tag = std::string(line);
      continue;
    }
    if (line[0] == '#') {
      cur_cycle =
          static_cast<uint32_t>(std::strtoul(std::string(line.substr(1)).c_str(), nullptr, 10));
      frames[cur_cycle].cycle = cur_cycle;
      in_states = true;
      in_inputs = false;
      continue;
    }
    if (line[0] == '@') {
      const size_t sp = line.find_first_of(" \t");
      const std::string_view cyc_tok =
          (sp == std::string_view::npos) ? line.substr(1) : line.substr(1, sp - 1);
      cur_cycle = static_cast<uint32_t>(std::strtoul(std::string(cyc_tok).c_str(), nullptr, 10));
      frames[cur_cycle].cycle = cur_cycle;
      if (sp != std::string_view::npos) {
        // `informalw 1` inline format: `@<cycle> sig1=bits1 sig2=bits2 ...`
        std::string_view rest = Trim(line.substr(sp + 1));
        while (!rest.empty()) {
          const size_t nxt = rest.find_first_of(" \t");
          const std::string_view tok = (nxt == std::string_view::npos) ? rest : rest.substr(0, nxt);
          if (const size_t eq = tok.find('='); eq != std::string_view::npos && eq > 0) {
            const std::string_view lhs = tok.substr(0, eq);
            const std::string_view rhs = tok.substr(eq + 1);
            if (!rhs.empty()) {
              frames[cur_cycle].inputs.emplace_back(std::string(lhs), std::string(rhs));
            }
          }
          if (nxt == std::string_view::npos) {
            break;
          }
          rest = Trim(rest.substr(nxt + 1));
        }
        in_inputs = false;
        in_states = false;
      } else {
        in_inputs = true;
        in_states = false;
      }
      continue;
    }
    // Format: `<idx> <bits> [<name>]`
    const size_t sp1 = line.find_first_of(" \t");
    if (sp1 == std::string_view::npos) {
      continue;
    }
    const size_t idx = std::strtoul(std::string(line.substr(0, sp1)).c_str(), nullptr, 10);
    const std::string_view rest = Trim(line.substr(sp1 + 1));
    const size_t sp2 = rest.find_first_of(" \t");
    const std::string bits(sp2 == std::string_view::npos ? rest : rest.substr(0, sp2));
    std::string sym;
    if (sp2 != std::string_view::npos) {
      sym = std::string(Trim(rest.substr(sp2 + 1)));
      if (const size_t at = sym.find('@'); at != std::string::npos) {
        sym = sym.substr(0, at);
      }
      if (const size_t hash = sym.find('#'); hash != std::string::npos) {
        sym = sym.substr(0, hash);
      }
    }
    if (in_inputs) {
      if (sym.empty() && idx < input_names.size()) {
        sym = input_names[idx];
      }
      if (!sym.empty()) {
        frames[cur_cycle].inputs.emplace_back(std::move(sym), bits);
      }
    } else if (in_states) {
      if (sym.empty() && idx < state_names.size()) {
        sym = state_names[idx];
      }
      if (!sym.empty()) {
        frames[cur_cycle].states.emplace_back(std::move(sym), bits);
      }
    }
  }

  for (auto& [_, fr] : frames) {
    trace.frames.push_back(std::move(fr));
  }
  return trace;
}

Result<std::string> EmitReplayTestbench(const WitnessTrace& trace, const ir_rtl::Netlist& nl) {
  std::string out;
  out.reserve(1024 + trace.frames.size() * 128);
  out += "// Auto-generated by svlang/c++ sv::kdb — informal CEX -> sv++ replay testbench\n";
  out += sv::Format("module tb_replay_{};\n", nl.top_name);

  std::string clk_name;
  for (const ir_rtl::TopPort& p : nl.ports) {
    const std::string rng = (p.width > 1u) ? sv::Format(" [{}:0]", p.width - 1u) : "";
    out += sv::Format("  logic{} {};\n", rng, p.name);
    if (p.dir == syntax::PortDir::kInput && p.width == 1u &&
        (p.name == "clk" || p.name == "clock" || p.name == "clk_i")) {
      clk_name = p.name;
    }
  }

  out += sv::Format("\n  {} u_dut (\n", nl.top_name);
  for (size_t i = 0; i < nl.ports.size(); ++i) {
    out += sv::Format("    .{}({}){}\n", nl.ports[i].name, nl.ports[i].name,
                      (i + 1 < nl.ports.size()) ? "," : "");
  }
  out += "  );\n\n";

  out += "  initial begin\n";
  for (const WitnessFrame& fr : trace.frames) {
    out += sv::Format("    // Cycle {}\n", fr.cycle);
    for (const auto& [pname, bits] : fr.inputs) {
      if (pname == clk_name) {
        continue;
      }
      out += sv::Format("    {} = {}'b{};\n", pname, bits.size(), bits);
    }
    if (!clk_name.empty()) {
      out += sv::Format("    {} = 1'b0; #5; {} = 1'b1; #5;\n", clk_name, clk_name);
    } else {
      out += "    #10;\n";
    }
  }
  out += "    $finish;\n";
  out += "  end\n";
  out += "endmodule\n";
  return out;
}

}  // namespace sv::kdb
