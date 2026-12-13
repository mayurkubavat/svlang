#include "sv/ir_rtl/emit.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/format.hpp"

namespace sv::ir_rtl {

namespace {

std::string FormatTypeTag(uint32_t width, bool is_signed) {
  return sv::Format("{}{}", is_signed ? "s" : "u", width);
}

std::string EscapeJson(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  out.push_back('"');
  for (char c : s) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(c);
    } else if (c == '\n') {
      out.append("\\n");
    } else if (c == '\t') {
      out.append("\\t");
    } else {
      out.push_back(c);
    }
  }
  out.push_back('"');
  return out;
}

std::string Logic4ToBinaryMsb(const Logic4& v) {
  std::string out;
  out.reserve(v.Width());
  for (uint32_t i = v.Width(); i > 0; --i) {
    const Bit4 b = v.Bit(i - 1u);
    out.push_back(b == Bit4::kOne ? '1' : '0');
  }
  return out;
}

std::string_view BtorOpName(NetOp op) noexcept {
  switch (op) {
    case NetOp::kAdd:
      return "add";
    case NetOp::kSub:
      return "sub";
    case NetOp::kMul:
      return "mul";
    case NetOp::kUDiv:
      return "udiv";
    case NetOp::kSDiv:
      return "sdiv";
    case NetOp::kUMod:
      return "urem";
    case NetOp::kSMod:
      return "srem";
    case NetOp::kBitAnd:
      return "and";
    case NetOp::kBitOr:
      return "or";
    case NetOp::kBitXor:
      return "xor";
    case NetOp::kBitNot:
      return "not";
    case NetOp::kShl:
      return "sll";
    case NetOp::kLShr:
      return "srl";
    case NetOp::kAShr:
      return "sra";
    case NetOp::kEq:
    case NetOp::kCaseEq:
      return "eq";
    case NetOp::kNeq:
    case NetOp::kCaseNeq:
      return "neq";
    case NetOp::kULt:
      return "ult";
    case NetOp::kULe:
      return "ulte";
    case NetOp::kUGt:
      return "ugt";
    case NetOp::kUGe:
      return "ugte";
    case NetOp::kSLt:
      return "slt";
    case NetOp::kSLe:
      return "slte";
    case NetOp::kSGt:
      return "sgt";
    case NetOp::kSGe:
      return "sgte";
    case NetOp::kRedOr:
      return "redor";
    case NetOp::kRedAnd:
      return "redand";
    case NetOp::kRedXor:
      return "redxor";
    case NetOp::kLogNot:
      return "not";
    case NetOp::kLogAnd:
      return "and";
    case NetOp::kLogOr:
      return "or";
    default:
      return "";
  }
}

}  // namespace

std::string DumpNetlist(const Netlist& nl) {
  std::string out;
  out.reserve(512 + nl.values.size() * 48);
  out += sv::Format("netlist {}\n", nl.top_name);

  for (const TopPort& p : nl.ports) {
    const std::string_view dir = (p.dir == syntax::PortDir::kInput)
                                     ? "input"
                                     : ((p.dir == syntax::PortDir::kOutput) ? "output" : "inout");
    out += sv::Format("  {} {} : {}.{} (v{})\n", dir, p.name, FormatTypeTag(p.width, p.is_signed),
                      p.four_state ? 4u : 2u, p.value.raw);
  }
  for (size_t si = 0; si < nl.states.size(); ++si) {
    const State& st = nl.states[si];
    out += sv::Format("  state s{} {} : {} = v{} -> v{}", si, st.name,
                      FormatTypeTag(st.width, st.is_signed), st.value_id.raw, st.next.raw);
    if (st.clock.has_value()) {
      out += sv::Format(" @({} v{})", EdgeName(st.clock->edge), st.clock->signal.raw);
    }
    if (st.async_reset.has_value()) {
      out += sv::Format(" async_rst({}v{} -> v{})", st.async_reset->active_high ? "" : "!",
                        st.async_reset->signal.raw, st.async_reset->value.raw);
    }
    if (st.init.has_value()) {
      out += sv::Format(" init {}", st.init->FormatCompactSv());
    }
    out.push_back('\n');
  }
  for (const Memory& m : nl.memories) {
    out += sv::Format("  memory {} : [0:{}] of u{} (writes={})\n", m.name, m.depth - 1u,
                      m.data_width, m.writes.size());
  }
  for (size_t vi = 0; vi < nl.values.size(); ++vi) {
    const ValueNode& vn = nl.values[vi];
    if (vn.kind == ValueKind::kOp && vn.op == NetOp::kIsUnknown && !vn.args.empty()) {
      out += sv::Format("  v{} = isunknown(v{})\n", vi, vn.args[0].raw);
    }
  }
  for (const Check& c : nl.checks) {
    out += sv::Format("  {} {} : en=v{} cond=v{}\n", CheckKindName(c.kind), c.name, c.enable.raw,
                      c.cond.raw);
  }
  out += sv::Format("values {} states {} memories {} checks {} errors 0\n", nl.values.size(),
                    nl.states.size(), nl.memories.size(), nl.checks.size());
  return out;
}

Result<std::string> EmitBtor2(const Netlist& nl) {
  SV_RETURN_IF_ERROR(nl.VerifyTopology());

  std::string out;
  out.reserve(1024 + nl.values.size() * 48);
  out += sv::Format("; svlang/c++ BTOR2 for {}\n", nl.top_name);

  uint32_t next_lid = 1;
  std::map<uint32_t, uint32_t> bv_sorts;
  auto get_bv_sort = [&](uint32_t w) -> uint32_t {
    const uint32_t ew = w == 0 ? 1u : w;
    if (const auto it = bv_sorts.find(ew); it != bv_sorts.end()) {
      return it->second;
    }
    const uint32_t sid = next_lid++;
    bv_sorts.emplace(ew, sid);
    out += sv::Format("{} sort bitvec {}\n", sid, ew);
    return sid;
  };

  std::vector<uint32_t> mem_sorts(nl.memories.size(), 0);
  std::vector<uint32_t> mem_states(nl.memories.size(), 0);
  for (size_t mi = 0; mi < nl.memories.size(); ++mi) {
    const Memory& m = nl.memories[mi];
    const uint32_t as = get_bv_sort(m.addr_width);
    const uint32_t ds = get_bv_sort(m.data_width);
    const uint32_t ms = next_lid++;
    mem_sorts[mi] = ms;
    out += sv::Format("{} sort array {} {}\n", ms, as, ds);
    const uint32_t st_lid = next_lid++;
    mem_states[mi] = st_lid;
    out += sv::Format("{} state {} {}\n", st_lid, ms, m.name);
  }

  std::vector<uint32_t> val_lid(nl.values.size(), 0);
  for (size_t vi = 0; vi < nl.values.size(); ++vi) {
    const ValueNode& n = nl.values[vi];
    const uint32_t sid = get_bv_sort(n.width);
    switch (n.kind) {
      case ValueKind::kConst: {
        const uint32_t lid = next_lid++;
        val_lid[vi] = lid;
        out += sv::Format("{} const {} {}\n", lid, sid, Logic4ToBinaryMsb(n.const_val));
        break;
      }
      case ValueKind::kInput:
      case ValueKind::kAnySeq: {
        const uint32_t lid = next_lid++;
        val_lid[vi] = lid;
        out += sv::Format("{} input {} {}\n", lid, sid, n.name);
        break;
      }
      case ValueKind::kAnyConst:
      case ValueKind::kState: {
        const uint32_t lid = next_lid++;
        val_lid[vi] = lid;
        out += sv::Format("{} state {} {}\n", lid, sid, n.name);
        if (n.kind == ValueKind::kAnyConst) {
          const uint32_t nid = next_lid++;
          out += sv::Format("{} next {} {} {}\n", nid, sid, lid, lid);
        }
        break;
      }
      case ValueKind::kMemRead: {
        const uint32_t lid = next_lid++;
        val_lid[vi] = lid;
        out += sv::Format("{} read {} {} {}\n", lid, sid, mem_states[n.mem_id.Index()],
                          val_lid[n.args[0].Index()]);
        break;
      }
      case ValueKind::kOp: {
        if (n.op == NetOp::kSlice) {
          const uint32_t lid = next_lid++;
          val_lid[vi] = lid;
          out += sv::Format("{} slice {} {} {} {}\n", lid, sid, val_lid[n.args[0].Index()],
                            n.slice_hi, n.slice_lo);
        } else if (n.op == NetOp::kZeroExt || n.op == NetOp::kSignExt) {
          const uint32_t src_w = nl.values[n.args[0].Index()].width;
          const uint32_t ext_bits = n.width > src_w ? (n.width - src_w) : 0u;
          const uint32_t lid = next_lid++;
          val_lid[vi] = lid;
          out += sv::Format("{} {} {} {} {}\n", lid, n.op == NetOp::kSignExt ? "sext" : "uext", sid,
                            val_lid[n.args[0].Index()], ext_bits);
        } else if (n.op == NetOp::kMux) {
          const uint32_t lid = next_lid++;
          val_lid[vi] = lid;
          out += sv::Format("{} ite {} {} {} {}\n", lid, sid, val_lid[n.args[0].Index()],
                            val_lid[n.args[1].Index()], val_lid[n.args[2].Index()]);
        } else if (n.op == NetOp::kConcat) {
          uint32_t cur_lid = val_lid[n.args[0].Index()];
          uint32_t cur_w = nl.values[n.args[0].Index()].width;
          for (size_t k = 1; k < n.args.size(); ++k) {
            cur_w += nl.values[n.args[k].Index()].width;
            const uint32_t cs = get_bv_sort(cur_w);
            const uint32_t cid = next_lid++;
            out += sv::Format("{} concat {} {} {}\n", cid, cs, cur_lid, val_lid[n.args[k].Index()]);
            cur_lid = cid;
          }
          val_lid[vi] = cur_lid;
        } else if (n.op == NetOp::kShl || n.op == NetOp::kLShr || n.op == NetOp::kAShr) {
          const std::string_view bop = BtorOpName(n.op);
          const uint32_t aw = nl.values[n.args[0].Index()].width;
          const uint32_t bw = nl.values[n.args[1].Index()].width;
          const uint32_t a_lid = val_lid[n.args[0].Index()];
          const uint32_t b_lid = val_lid[n.args[1].Index()];
          if (bw == aw) {
            const uint32_t lid = next_lid++;
            val_lid[vi] = lid;
            out += sv::Format("{} {} {} {} {}\n", lid, bop, sid, a_lid, b_lid);
          } else if (bw < aw) {
            const uint32_t b_ext = next_lid++;
            out += sv::Format("{} uext {} {} {}\n", b_ext, sid, b_lid, aw - bw);
            const uint32_t lid = next_lid++;
            val_lid[vi] = lid;
            out += sv::Format("{} {} {} {} {}\n", lid, bop, sid, a_lid, b_ext);
          } else {
            const uint32_t low = next_lid++;
            out += sv::Format("{} slice {} {} {} 0\n", low, sid, b_lid, aw - 1u);
            const uint32_t shifted = next_lid++;
            out += sv::Format("{} {} {} {} {}\n", shifted, bop, sid, a_lid, low);
            const uint32_t b_sid = get_bv_sort(bw);
            const uint32_t s1_sort = get_bv_sort(1);
            const uint32_t lim = next_lid++;
            out += sv::Format("{} const {} {}\n", lim, b_sid,
                              Logic4ToBinaryMsb(Logic4::FromU64(bw, aw - 1u)));
            const uint32_t over = next_lid++;
            out += sv::Format("{} ugt {} {} {}\n", over, s1_sort, b_lid, lim);
            uint32_t over_val = 0;
            if (n.op == NetOp::kAShr) {
              const uint32_t max_c = next_lid++;
              out += sv::Format("{} const {} {}\n", max_c, sid,
                                Logic4ToBinaryMsb(Logic4::FromU64(aw, aw - 1u)));
              over_val = next_lid++;
              out += sv::Format("{} sra {} {} {}\n", over_val, sid, a_lid, max_c);
            } else {
              over_val = next_lid++;
              out += sv::Format("{} const {} {}\n", over_val, sid,
                                Logic4ToBinaryMsb(Logic4::Zero(aw)));
            }
            const uint32_t lid = next_lid++;
            val_lid[vi] = lid;
            out += sv::Format("{} ite {} {} {} {}\n", lid, sid, over, over_val, shifted);
          }
        } else {
          const std::string_view bop = BtorOpName(n.op);
          if (bop.empty()) {
            return std::unexpected(Error::Make(
                ErrorCode::kUnsupportedConstruct,
                sv::Format("BTOR2 emitter: unsupported op '{}'", NetOpName(n.op)), n.loc));
          }
          const uint32_t lid = next_lid++;
          val_lid[vi] = lid;
          if (n.args.size() == 1) {
            out += sv::Format("{} {} {} {}\n", lid, bop, sid, val_lid[n.args[0].Index()]);
          } else {
            out += sv::Format("{} {} {} {} {}\n", lid, bop, sid, val_lid[n.args[0].Index()],
                              val_lid[n.args[1].Index()]);
          }
        }
        break;
      }
    }
  }

  for (const State& st : nl.states) {
    const uint32_t sid = get_bv_sort(st.width);
    const uint32_t st_lid = val_lid[st.value_id.Index()];
    if (st.init.has_value()) {
      const uint32_t cid = next_lid++;
      out += sv::Format("{} const {} {}\n", cid, sid, Logic4ToBinaryMsb(*st.init));
      const uint32_t iid = next_lid++;
      out += sv::Format("{} init {} {} {}\n", iid, sid, st_lid, cid);
    }
    uint32_t nxt = val_lid[st.next.Index()];
    if (st.async_reset.has_value()) {
      uint32_t rst = val_lid[st.async_reset->signal.Index()];
      if (!st.async_reset->active_high) {
        const uint32_t s1 = get_bv_sort(1);
        const uint32_t nrid = next_lid++;
        out += sv::Format("{} not {} {}\n", nrid, s1, rst);
        rst = nrid;
      }
      const uint32_t ite_id = next_lid++;
      out += sv::Format("{} ite {} {} {} {}\n", ite_id, sid, rst,
                        val_lid[st.async_reset->value.Index()], nxt);
      nxt = ite_id;
    }
    const uint32_t nid = next_lid++;
    out += sv::Format("{} next {} {} {}\n", nid, sid, st_lid, nxt);
  }

  for (size_t mi = 0; mi < nl.memories.size(); ++mi) {
    const Memory& m = nl.memories[mi];
    uint32_t cur_arr = mem_states[mi];
    for (const MemWritePort& wp : m.writes) {
      const uint32_t wr_id = next_lid++;
      out += sv::Format("{} write {} {} {} {}\n", wr_id, mem_sorts[mi], cur_arr,
                        val_lid[wp.addr.Index()], val_lid[wp.data.Index()]);
      const uint32_t ite_id = next_lid++;
      out += sv::Format("{} ite {} {} {} {}\n", ite_id, mem_sorts[mi], val_lid[wp.enable.Index()],
                        wr_id, cur_arr);
      cur_arr = ite_id;
    }
    const uint32_t nid = next_lid++;
    out += sv::Format("{} next {} {} {}\n", nid, mem_sorts[mi], mem_states[mi], cur_arr);
  }

  for (const TopPort& p : nl.ports) {
    if (p.dir == syntax::PortDir::kOutput) {
      const uint32_t oid = next_lid++;
      out += sv::Format("{} output {} {}\n", oid, val_lid[p.value.Index()], p.name);
    }
  }

  const uint32_t s1 = get_bv_sort(1);
  for (const Check& c : nl.checks) {
    const uint32_t en = val_lid[c.enable.Index()];
    const uint32_t cond = val_lid[c.cond.Index()];
    if (c.kind == CheckKind::kAssert) {
      const uint32_t ncond = next_lid++;
      out += sv::Format("{} not {} {}\n", ncond, s1, cond);
      const uint32_t fail = next_lid++;
      out += sv::Format("{} and {} {} {}\n", fail, s1, en, ncond);
      const uint32_t bid = next_lid++;
      out += sv::Format("{} bad {} {}\n", bid, fail, c.name);
    } else if (c.kind == CheckKind::kAssume) {
      const uint32_t nen = next_lid++;
      out += sv::Format("{} not {} {}\n", nen, s1, en);
      const uint32_t imp = next_lid++;
      out += sv::Format("{} or {} {} {}\n", imp, s1, nen, cond);
      const uint32_t cid = next_lid++;
      out += sv::Format("{} constraint {} {}\n", cid, imp, c.name);
    } else {
      const uint32_t hit = next_lid++;
      out += sv::Format("{} and {} {} {}\n", hit, s1, en, cond);
      const uint32_t bid = next_lid++;
      out += sv::Format("{} bad {} {}\n", bid, hit, c.name);
    }
  }

  return out;
}

Result<std::string> EmitAigerAscii(const Netlist& nl) {
  SV_RETURN_IF_ERROR(nl.VerifyTopology());
  if (!nl.memories.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kUnsupportedConstruct,
                    "AIGER requires memories to be blasted first (`--blast-memories`)"));
  }

  // Bit-level AIG builder (AIGER literal encoding: 0 = const0, 1 = const1, 2*v = pos, 2*v+1 = neg).
  struct AndGate {
    uint32_t lhs;
    uint32_t rhs0;
    uint32_t rhs1;
  };
  uint32_t next_var = 1;
  std::vector<uint32_t> inputs;
  std::vector<std::pair<uint32_t, uint32_t>> latches;  // (lit, next_lit)
  std::vector<AndGate> ands;
  std::vector<std::string> sym_lines;

  auto mk_and = [&](uint32_t a, uint32_t b) -> uint32_t {
    if (a == 0 || b == 0) {
      return 0;
    }
    if (a == 1) {
      return b;
    }
    if (b == 1) {
      return a;
    }
    if (a == b) {
      return a;
    }
    if ((a ^ 1u) == b) {
      return 0;
    }
    const uint32_t lhs = (next_var++) * 2u;
    ands.push_back(AndGate{.lhs = lhs, .rhs0 = a, .rhs1 = b});
    return lhs;
  };
  auto mk_or = [&](uint32_t a, uint32_t b) -> uint32_t { return mk_and(a ^ 1u, b ^ 1u) ^ 1u; };
  auto mk_xor = [&](uint32_t a, uint32_t b) -> uint32_t {
    return mk_or(mk_and(a, b ^ 1u), mk_and(a ^ 1u, b));
  };
  auto mk_mux = [&](uint32_t s, uint32_t t, uint32_t f) -> uint32_t {
    return mk_or(mk_and(s, t), mk_and(s ^ 1u, f));
  };

  std::vector<std::vector<uint32_t>> bits(nl.values.size());
  for (size_t vi = 0; vi < nl.values.size(); ++vi) {
    const ValueNode& n = nl.values[vi];
    bits[vi].resize(n.width, 0u);
    if (n.kind == ValueKind::kConst) {
      for (uint32_t b = 0; b < n.width; ++b) {
        bits[vi][b] = (n.const_val.Bit(b) == Bit4::kOne) ? 1u : 0u;
      }
    } else if (n.kind == ValueKind::kInput || n.kind == ValueKind::kAnySeq) {
      for (uint32_t b = 0; b < n.width; ++b) {
        const uint32_t lit = (next_var++) * 2u;
        sym_lines.push_back(sv::Format("i{} {}[{}]\n", inputs.size(), n.name, b));
        inputs.push_back(lit);
        bits[vi][b] = lit;
      }
    } else if (n.kind == ValueKind::kState || n.kind == ValueKind::kAnyConst) {
      for (uint32_t b = 0; b < n.width; ++b) {
        const uint32_t lit = (next_var++) * 2u;
        sym_lines.push_back(sv::Format("l{} {}[{}]\n", latches.size(), n.name, b));
        latches.emplace_back(lit, lit);
        bits[vi][b] = lit;
      }
    } else if (n.kind == ValueKind::kOp) {
      const auto& a = bits[n.args[0].Index()];
      switch (n.op) {
        case NetOp::kBitNot:
          for (uint32_t b = 0; b < n.width; ++b) {
            bits[vi][b] = a[b] ^ 1u;
          }
          break;
        case NetOp::kBitAnd:
          for (uint32_t b = 0; b < n.width; ++b) {
            bits[vi][b] = mk_and(a[b], bits[n.args[1].Index()][b]);
          }
          break;
        case NetOp::kBitOr:
          for (uint32_t b = 0; b < n.width; ++b) {
            bits[vi][b] = mk_or(a[b], bits[n.args[1].Index()][b]);
          }
          break;
        case NetOp::kBitXor:
          for (uint32_t b = 0; b < n.width; ++b) {
            bits[vi][b] = mk_xor(a[b], bits[n.args[1].Index()][b]);
          }
          break;
        case NetOp::kAdd:
        case NetOp::kSub: {
          const auto& rhs = bits[n.args[1].Index()];
          uint32_t carry = (n.op == NetOp::kSub) ? 1u : 0u;
          for (uint32_t b = 0; b < n.width; ++b) {
            const uint32_t rb = (n.op == NetOp::kSub) ? (rhs[b] ^ 1u) : rhs[b];
            const uint32_t x = mk_xor(a[b], rb);
            bits[vi][b] = mk_xor(x, carry);
            carry = mk_or(mk_and(a[b], rb), mk_and(x, carry));
          }
          break;
        }
        case NetOp::kMux: {
          const uint32_t sel = a[0];
          const auto& tb = bits[n.args[1].Index()];
          const auto& fb = bits[n.args[2].Index()];
          for (uint32_t b = 0; b < n.width; ++b) {
            bits[vi][b] = mk_mux(sel, tb[b], fb[b]);
          }
          break;
        }
        case NetOp::kSlice:
          for (uint32_t b = n.slice_lo; b <= n.slice_hi; ++b) {
            bits[vi][b - n.slice_lo] = a[b];
          }
          break;
        case NetOp::kZeroExt:
        case NetOp::kSignExt: {
          const uint32_t fill = (n.op == NetOp::kSignExt && !a.empty()) ? a.back() : 0u;
          for (uint32_t b = 0; b < n.width; ++b) {
            bits[vi][b] = (b < a.size()) ? a[b] : fill;
          }
          break;
        }
        case NetOp::kConcat: {
          uint32_t dst = n.width;
          for (ValueId pid : n.args) {
            const auto& pb = bits[pid.Index()];
            dst -= static_cast<uint32_t>(pb.size());
            for (size_t k = 0; k < pb.size(); ++k) {
              bits[vi][dst + k] = pb[k];
            }
          }
          break;
        }
        case NetOp::kRedOr: {
          uint32_t acc = 0;
          for (uint32_t bit : a) {
            acc = mk_or(acc, bit);
          }
          bits[vi][0] = acc;
          break;
        }
        case NetOp::kRedAnd: {
          uint32_t acc = 1;
          for (uint32_t bit : a) {
            acc = mk_and(acc, bit);
          }
          bits[vi][0] = acc;
          break;
        }
        case NetOp::kRedXor: {
          uint32_t acc = 0;
          for (uint32_t bit : a) {
            acc = mk_xor(acc, bit);
          }
          bits[vi][0] = acc;
          break;
        }
        case NetOp::kLogNot:
          bits[vi][0] = a[0] ^ 1u;
          break;
        case NetOp::kLogAnd:
          bits[vi][0] = mk_and(a[0], bits[n.args[1].Index()][0]);
          break;
        case NetOp::kLogOr:
          bits[vi][0] = mk_or(a[0], bits[n.args[1].Index()][0]);
          break;
        case NetOp::kEq:
        case NetOp::kCaseEq:
        case NetOp::kNeq:
        case NetOp::kCaseNeq: {
          const auto& rhs = bits[n.args[1].Index()];
          uint32_t eq = 1;
          for (size_t b = 0; b < std::min(a.size(), rhs.size()); ++b) {
            eq = mk_and(eq, mk_xor(a[b], rhs[b]) ^ 1u);
          }
          bits[vi][0] = (n.op == NetOp::kNeq || n.op == NetOp::kCaseNeq) ? (eq ^ 1u) : eq;
          break;
        }
        case NetOp::kULt:
        case NetOp::kULe:
        case NetOp::kUGt:
        case NetOp::kUGe:
        case NetOp::kSLt:
        case NetOp::kSLe:
        case NetOp::kSGt:
        case NetOp::kSGe: {
          const auto& rhs = bits[n.args[1].Index()];
          const size_t w = std::min(a.size(), rhs.size());
          const bool is_signed = (n.op == NetOp::kSLt || n.op == NetOp::kSLe ||
                                  n.op == NetOp::kSGt || n.op == NetOp::kSGe);
          auto ult = [&](const std::vector<uint32_t>& lhs_v,
                         const std::vector<uint32_t>& rhs_v) -> uint32_t {
            uint32_t lt = 0;
            for (size_t b = 0; b < w; ++b) {
              uint32_t lb = lhs_v[b];
              uint32_t rb = rhs_v[b];
              if (is_signed && b + 1 == w) {
                lb ^= 1u;
                rb ^= 1u;
              }
              const uint32_t a_lt_b = mk_and(lb ^ 1u, rb);
              const uint32_t a_eq_b = mk_xor(lb, rb) ^ 1u;
              lt = mk_or(a_lt_b, mk_and(a_eq_b, lt));
            }
            return lt;
          };
          if (n.op == NetOp::kULt || n.op == NetOp::kSLt) {
            bits[vi][0] = ult(a, rhs);
          } else if (n.op == NetOp::kUGt || n.op == NetOp::kSGt) {
            bits[vi][0] = ult(rhs, a);
          } else if (n.op == NetOp::kULe || n.op == NetOp::kSLe) {
            bits[vi][0] = ult(rhs, a) ^ 1u;
          } else {
            bits[vi][0] = ult(a, rhs) ^ 1u;
          }
          break;
        }
        default:
          return std::unexpected(Error::Make(
              ErrorCode::kUnsupportedConstruct,
              sv::Format("AIGER bit-blaster: unsupported op '{}'", NetOpName(n.op)), n.loc));
      }
    }
  }

  // Bind state next-state literals into latches.
  size_t latch_cursor = 0;
  for (size_t vi = 0; vi < nl.values.size(); ++vi) {
    const ValueNode& n = nl.values[vi];
    if (n.kind == ValueKind::kAnyConst) {
      latch_cursor += n.width;
      continue;
    }
    if (n.kind == ValueKind::kState) {
      const State& st = nl.states[n.state_id.Index()];
      const auto& nb = bits[st.next.Index()];
      for (uint32_t b = 0; b < st.width; ++b) {
        uint32_t next_lit = nb[b];
        if (st.async_reset.has_value()) {
          uint32_t rst = bits[st.async_reset->signal.Index()][0];
          if (!st.async_reset->active_high) {
            rst ^= 1u;
          }
          next_lit = mk_mux(rst, bits[st.async_reset->value.Index()][b], next_lit);
        }
        latches[latch_cursor++].second = next_lit;
      }
    }
  }

  std::vector<uint32_t> outputs;
  for (const TopPort& p : nl.ports) {
    if (p.dir == syntax::PortDir::kOutput) {
      const auto& ob = bits[p.value.Index()];
      for (uint32_t b = 0; b < p.width; ++b) {
        sym_lines.push_back(sv::Format("o{} {}[{}]\n", outputs.size(), p.name, b));
        outputs.push_back(ob[b]);
      }
    }
  }
  for (const Check& c : nl.checks) {
    if (c.kind == CheckKind::kAssert) {
      const uint32_t fail = mk_and(bits[c.enable.Index()][0], bits[c.cond.Index()][0] ^ 1u);
      sym_lines.push_back(sv::Format("o{} bad:{}\n", outputs.size(), c.name));
      outputs.push_back(fail);
    }
  }

  std::string out;
  out += sv::Format("aag {} {} {} {} {}\n", next_var - 1u, inputs.size(), latches.size(),
                    outputs.size(), ands.size());
  for (uint32_t lit : inputs) {
    out += sv::Format("{}\n", lit);
  }
  for (const auto& [lit, nxt] : latches) {
    out += sv::Format("{} {}\n", lit, nxt);
  }
  for (uint32_t lit : outputs) {
    out += sv::Format("{}\n", lit);
  }
  for (const AndGate& g : ands) {
    out += sv::Format("{} {} {}\n", g.lhs, g.rhs0, g.rhs1);
  }
  for (const std::string& sym : sym_lines) {
    out += sym;
  }
  out += "c\nsvlang/c++ AIGER\n";
  return out;
}

Result<std::string> EmitYosysJson(const Netlist& nl) {
  SV_RETURN_IF_ERROR(nl.VerifyTopology());

  // Assign deterministic Yosys net bit IDs (>= 2; 0/1 reserved in RTLIL JSON).
  uint32_t next_bit = 2;
  std::vector<std::vector<uint32_t>> val_bits(nl.values.size());
  for (size_t vi = 0; vi < nl.values.size(); ++vi) {
    val_bits[vi].resize(nl.values[vi].width);
    for (uint32_t b = 0; b < nl.values[vi].width; ++b) {
      val_bits[vi][b] = next_bit++;
    }
  }

  auto fmt_bits = [](const std::vector<uint32_t>& bs) -> std::string {
    std::string s = "[";
    for (size_t i = 0; i < bs.size(); ++i) {
      if (i > 0) {
        s.push_back(',');
      }
      s += std::to_string(bs[i]);
    }
    s.push_back(']');
    return s;
  };

  std::string out = R"({"creator":"svlang/c++ 0.6.2","modules":{)";
  out += EscapeJson(nl.top_name);
  out += ":{\"ports\":{";
  for (size_t i = 0; i < nl.ports.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    const TopPort& p = nl.ports[i];
    const std::string_view dir = (p.dir == syntax::PortDir::kInput)
                                     ? "input"
                                     : ((p.dir == syntax::PortDir::kOutput) ? "output" : "inout");
    out += EscapeJson(p.name);
    out += sv::Format(R"(:{"direction":{},"bits":{}})", EscapeJson(dir),
                      fmt_bits(val_bits[p.value.Index()]));
  }
  out += "},\"cells\":{";
  bool first_cell = true;
  for (size_t vi = 0; vi < nl.values.size(); ++vi) {
    const ValueNode& n = nl.values[vi];
    if (n.kind != ValueKind::kOp) {
      continue;
    }
    if (!first_cell) {
      out.push_back(',');
    }
    first_cell = false;
    out += EscapeJson(sv::Format("$op_{}", vi));
    out += sv::Format(R"(:{"type":{},"connections":{)",
                      EscapeJson(sv::Format("${}", NetOpName(n.op))));
    for (size_t a = 0; a < n.args.size(); ++a) {
      out += sv::Format("{}:{},", EscapeJson(sv::Format("A{}", a)),
                        fmt_bits(val_bits[n.args[a].Index()]));
    }
    out += sv::Format("\"Y\":{}}}", fmt_bits(val_bits[vi]));
  }
  for (const State& st : nl.states) {
    if (!first_cell) {
      out.push_back(',');
    }
    first_cell = false;
    out += EscapeJson(sv::Format("$dff_{}", st.name));
    out += sv::Format(R"(:{"type":"$dff","connections":{"D":{},"Q":{}}})",
                      fmt_bits(val_bits[st.next.Index()]), fmt_bits(val_bits[st.value_id.Index()]));
  }
  out += "},\"netnames\":{";
  for (size_t wi = 0; wi < nl.wires.size(); ++wi) {
    if (wi > 0) {
      out.push_back(',');
    }
    out += EscapeJson(nl.wires[wi].name);
    out += sv::Format(":{\"bits\":{}}", fmt_bits(val_bits[nl.wires[wi].value.Index()]));
  }
  out += "}}}}";
  return out;
}

}  // namespace sv::ir_rtl
