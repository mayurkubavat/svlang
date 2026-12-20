/// @file
/// @brief Word-level RTL `Netlist` arena operations, SSA node constructors, and `VerifyTopology()`
/// checker.
///
/// Invariant: dense 0-based `ValueId`/`StateId`/`MemId` indices with topological DAG validation.

#include "sv/ir_rtl/netlist.hpp"

#include <algorithm>
#include <utility>

#include "sv/base/format.hpp"

namespace sv::ir_rtl {

std::string_view NetOpName(NetOp op) noexcept {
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
      return "umod";
    case NetOp::kSMod:
      return "smod";
    case NetOp::kBitAnd:
      return "and";
    case NetOp::kBitOr:
      return "or";
    case NetOp::kBitXor:
      return "xor";
    case NetOp::kBitNot:
      return "not";
    case NetOp::kShl:
      return "shl";
    case NetOp::kLShr:
      return "lshr";
    case NetOp::kAShr:
      return "ashr";
    case NetOp::kEq:
      return "eq";
    case NetOp::kNeq:
      return "neq";
    case NetOp::kCaseEq:
      return "case_eq";
    case NetOp::kCaseNeq:
      return "case_neq";
    case NetOp::kULt:
      return "ult";
    case NetOp::kULe:
      return "ule";
    case NetOp::kUGt:
      return "ugt";
    case NetOp::kUGe:
      return "uge";
    case NetOp::kSLt:
      return "slt";
    case NetOp::kSLe:
      return "sle";
    case NetOp::kSGt:
      return "sgt";
    case NetOp::kSGe:
      return "sge";
    case NetOp::kMux:
      return "mux";
    case NetOp::kConcat:
      return "concat";
    case NetOp::kSlice:
      return "slice";
    case NetOp::kZeroExt:
      return "zext";
    case NetOp::kSignExt:
      return "sext";
    case NetOp::kRedOr:
      return "redor";
    case NetOp::kRedAnd:
      return "redand";
    case NetOp::kRedXor:
      return "redxor";
    case NetOp::kLogNot:
      return "lnot";
    case NetOp::kLogAnd:
      return "land";
    case NetOp::kLogOr:
      return "lor";
    case NetOp::kIsUnknown:
      return "isunknown";
  }
  return "op";
}

ValueId Netlist::AddConst(Logic4 val, SourceLoc loc) {
  const auto id = ValueId(static_cast<uint32_t>(values.size()));
  ValueNode node;
  node.kind = ValueKind::kConst;
  node.width = val.Width();
  node.is_signed = val.IsSigned();
  node.four_state = val.HasUnknown();
  node.const_val = std::move(val);
  node.loc = loc;
  values.push_back(std::move(node));
  return id;
}

ValueId Netlist::AddConstU64(uint32_t width, uint64_t val, bool is_signed, SourceLoc loc) {
  return AddConst(Logic4::FromU64(width == 0 ? 1u : width, val, is_signed), loc);
}

ValueId Netlist::AddInput(std::string name, uint32_t width, bool is_signed, bool four_state,
                          SourceLoc loc) {
  const auto id = ValueId(static_cast<uint32_t>(values.size()));
  ValueNode node;
  node.kind = ValueKind::kInput;
  node.width = width == 0 ? 1u : width;
  node.is_signed = is_signed;
  node.four_state = four_state;
  node.name = std::move(name);
  node.loc = loc;
  values.push_back(std::move(node));
  return id;
}

ValueId Netlist::AddAny(ValueKind kind, std::string name, uint32_t width, bool is_signed,
                        SourceLoc loc) {
  const auto id = ValueId(static_cast<uint32_t>(values.size()));
  ValueNode node;
  node.kind = kind;
  node.width = width == 0 ? 1u : width;
  node.is_signed = is_signed;
  node.four_state = false;
  node.name = std::move(name);
  node.loc = loc;
  values.push_back(std::move(node));
  return id;
}

StateId Netlist::AddState(std::string name, uint32_t width, bool is_signed, bool four_state,
                          SourceLoc loc) {
  const auto sid = StateId(static_cast<uint32_t>(states.size()));
  const auto vid = ValueId(static_cast<uint32_t>(values.size()));
  ValueNode node;
  node.kind = ValueKind::kState;
  node.width = width == 0 ? 1u : width;
  node.is_signed = is_signed;
  node.four_state = four_state;
  node.state_id = sid;
  node.name = name;
  node.loc = loc;
  values.push_back(std::move(node));

  State st;
  st.name = std::move(name);
  st.width = width == 0 ? 1u : width;
  st.is_signed = is_signed;
  st.four_state = four_state;
  st.value_id = vid;
  st.next = vid;  // Hold state by default unless assigned.
  st.loc = loc;
  states.push_back(std::move(st));
  return sid;
}

MemId Netlist::AddMemory(std::string name, uint32_t addr_width, uint32_t data_width, uint32_t depth,
                         SourceLoc loc) {
  const auto mid = MemId(static_cast<uint32_t>(memories.size()));
  Memory mem;
  mem.name = std::move(name);
  mem.addr_width = addr_width == 0 ? 1u : addr_width;
  mem.data_width = data_width == 0 ? 1u : data_width;
  mem.depth = depth == 0 ? 1u : depth;
  mem.loc = loc;
  memories.push_back(std::move(mem));
  return mid;
}

ValueId Netlist::AddMemRead(MemId mem, ValueId addr, SourceLoc loc) {
  SV_CHECK(mem.IsValid(), "invalid MemId");
  SV_CHECK(mem.Index() < memories.size(), "MemId out of range");
  const Memory& m = memories[mem.Index()];
  const ValueId sized_addr = Resize(addr, m.addr_width, false, loc);
  const auto id = ValueId(static_cast<uint32_t>(values.size()));
  ValueNode node;
  node.kind = ValueKind::kMemRead;
  node.width = m.data_width;
  node.mem_id = mem;
  node.args = {sized_addr};
  node.loc = loc;
  values.push_back(std::move(node));
  return id;
}

ValueId Netlist::AddOp(NetOp op, uint32_t width, bool is_signed, std::vector<ValueId> args,
                       SourceLoc loc) {
  const auto id = ValueId(static_cast<uint32_t>(values.size()));
  ValueNode node;
  node.kind = ValueKind::kOp;
  node.op = op;
  node.width = width == 0 ? 1u : width;
  node.is_signed = is_signed;
  node.args = std::move(args);
  node.loc = loc;
  values.push_back(std::move(node));
  return id;
}

ValueId Netlist::AddSlice(ValueId src, uint32_t hi, uint32_t lo, SourceLoc loc) {
  SV_CHECK(src.IsValid(), "invalid slice src");
  SV_CHECK(src.Index() < values.size(), "slice src out of range");
  const uint32_t sw = values[src.Index()].width;
  if (lo == 0 && hi + 1 == sw) {
    return src;
  }
  const uint32_t clamped_lo = std::min(lo, sw - 1u);
  const uint32_t clamped_hi = std::min(std::max(hi, clamped_lo), sw - 1u);
  const auto id = ValueId(static_cast<uint32_t>(values.size()));
  ValueNode node;
  node.kind = ValueKind::kOp;
  node.op = NetOp::kSlice;
  node.width = clamped_hi - clamped_lo + 1u;
  node.args = {src};
  node.slice_lo = clamped_lo;
  node.slice_hi = clamped_hi;
  node.loc = loc;
  values.push_back(std::move(node));
  return id;
}

ValueId Netlist::AddConcat(std::vector<ValueId> parts_msb_first, SourceLoc loc) {
  if (parts_msb_first.empty()) {
    return AddConstU64(1, 0, false, loc);
  }
  if (parts_msb_first.size() == 1) {
    return parts_msb_first[0];
  }
  uint32_t total_w = 0;
  for (ValueId p : parts_msb_first) {
    SV_CHECK(p.IsValid(), "invalid concat operand");
    SV_CHECK(p.Index() < values.size(), "concat operand out of range");
    total_w += values[p.Index()].width;
  }
  return AddOp(NetOp::kConcat, total_w, false, std::move(parts_msb_first), loc);
}

ValueId Netlist::AddMux(ValueId sel, ValueId when_true, ValueId when_false, SourceLoc loc) {
  const ValueId cond = ToBool(sel, loc);
  if (when_true == when_false) {
    return when_true;
  }
  if (values[cond.Index()].kind == ValueKind::kConst && values[cond.Index()].const_val.IsKnown()) {
    return values[cond.Index()].const_val.IsTrue() ? when_true : when_false;
  }
  const uint32_t w = std::max(values[when_true.Index()].width, values[when_false.Index()].width);
  const bool is_signed =
      values[when_true.Index()].is_signed && values[when_false.Index()].is_signed;
  const ValueId a = Resize(when_true, w, is_signed, loc);
  const ValueId b = Resize(when_false, w, is_signed, loc);
  return AddOp(NetOp::kMux, w, is_signed, {cond, a, b}, loc);
}

ValueId Netlist::Resize(ValueId src, uint32_t target_width, bool sign_extend, SourceLoc loc) {
  SV_CHECK(src.IsValid(), "invalid resize src");
  SV_CHECK(src.Index() < values.size(), "resize src out of range");
  const uint32_t w = target_width == 0 ? 1u : target_width;
  const uint32_t sw = values[src.Index()].width;
  if (sw == w) {
    return src;
  }
  if (values[src.Index()].kind == ValueKind::kConst) {
    return AddConst(values[src.Index()].const_val.Resize(w, sign_extend), loc);
  }
  if (w < sw) {
    return AddSlice(src, w - 1u, 0u, loc);
  }
  return AddOp(sign_extend ? NetOp::kSignExt : NetOp::kZeroExt, w, sign_extend, {src}, loc);
}

ValueId Netlist::ToBool(ValueId src, SourceLoc loc) {
  SV_CHECK(src.IsValid(), "invalid ToBool src");
  SV_CHECK(src.Index() < values.size(), "ToBool src out of range");
  if (values[src.Index()].width == 1u) {
    return src;
  }
  return AddOp(NetOp::kRedOr, 1u, false, {src}, loc);
}

Status Netlist::VerifyTopology() const {
  for (size_t i = 0; i < values.size(); ++i) {
    const ValueNode& n = values[i];
    if (n.width == 0) {
      return std::unexpected(
          Error::Make(ErrorCode::kInternal, sv::Format("netlist value v{} has width 0", i), n.loc));
    }
    for (ValueId arg : n.args) {
      if (!arg.IsValid() || arg.Index() >= i) {
        return std::unexpected(Error::Make(
            ErrorCode::kInternal,
            sv::Format("netlist topological violation at v{}: operand v{} >= v{}", i, arg.raw, i),
            n.loc));
      }
    }
    if (n.kind == ValueKind::kMemRead) {
      if (!n.mem_id.IsValid() || n.mem_id.Index() >= memories.size() || n.args.size() != 1) {
        return std::unexpected(
            Error::Make(ErrorCode::kInternal, sv::Format("invalid MemRead at v{}", i), n.loc));
      }
    }
    if (n.kind == ValueKind::kState) {
      if (!n.state_id.IsValid() || n.state_id.Index() >= states.size()) {
        return std::unexpected(
            Error::Make(ErrorCode::kInternal, sv::Format("invalid State ref at v{}", i), n.loc));
      }
    }
  }
  for (const State& st : states) {
    if (!st.value_id.IsValid() || st.value_id.Index() >= values.size() || !st.next.IsValid() ||
        st.next.Index() >= values.size()) {
      return std::unexpected(
          Error::Make(ErrorCode::kInternal,
                      sv::Format("invalid state '{}' value/next reference", st.name), st.loc));
    }
  }
  for (const TopPort& p : ports) {
    if (!p.value.IsValid() || p.value.Index() >= values.size()) {
      return std::unexpected(
          Error::Make(ErrorCode::kInternal,
                      sv::Format("invalid top port '{}' value reference", p.name), p.loc));
    }
  }
  return OkStatus();
}

}  // namespace sv::ir_rtl
