/// @file
/// @brief Word-level RTL optimization passes (constant folding, CSE, DCE, `blast_memories`) and
/// `PassManager`.
///
/// Invariant: every pass preserves `Netlist::VerifyTopology()` invariants.

#include <algorithm>
#include <utility>
#include <vector>

#include "sv/base/format.hpp"
#include "sv/base/side_table.hpp"
#include "sv/ir_rtl/pass_manager.hpp"

namespace sv::ir_rtl {

namespace {

std::optional<Logic4> TryFoldOp(const Netlist& nl, const ValueNode& n) {
  if (n.kind != ValueKind::kOp || n.args.empty()) {
    return std::nullopt;
  }
  for (ValueId a : n.args) {
    if (nl.values[a.Index()].kind != ValueKind::kConst) {
      return std::nullopt;
    }
  }
  const Logic4& a = nl.values[n.args[0].Index()].const_val;
  if (n.args.size() == 1) {
    switch (n.op) {
      case NetOp::kBitNot:
        return a.BitNot();
      case NetOp::kZeroExt:
        return a.Resize(n.width, false);
      case NetOp::kSignExt:
        return a.Resize(n.width, true);
      case NetOp::kSlice: {
        Logic4 out(n.slice_hi - n.slice_lo + 1u, false);
        for (uint32_t bit = n.slice_lo; bit <= n.slice_hi; ++bit) {
          out.SetBit(bit - n.slice_lo, a.Bit(bit));
        }
        return out;
      }
      case NetOp::kRedOr:
        return Logic4::FromU64(1, a.IsTrue() ? 1u : 0u);
      case NetOp::kLogNot:
        return Logic4::FromU64(1, a.IsTrue() ? 0u : 1u);
      default:
        return std::nullopt;
    }
  }
  if (n.args.size() == 2) {
    const Logic4& b = nl.values[n.args[1].Index()].const_val;
    switch (n.op) {
      case NetOp::kAdd:
        return a.Add(b).Resize(n.width, n.is_signed);
      case NetOp::kSub:
        return a.Sub(b).Resize(n.width, n.is_signed);
      case NetOp::kBitAnd:
        return a.BitAnd(b).Resize(n.width, n.is_signed);
      case NetOp::kBitOr:
        return a.BitOr(b).Resize(n.width, n.is_signed);
      case NetOp::kBitXor:
        return a.BitXor(b).Resize(n.width, n.is_signed);
      case NetOp::kEq:
      case NetOp::kCaseEq:
        if (a.IsKnown() && b.IsKnown()) {
          return Logic4::FromU64(1, a == b ? 1u : 0u);
        }
        return std::nullopt;
      case NetOp::kNeq:
      case NetOp::kCaseNeq:
        if (a.IsKnown() && b.IsKnown()) {
          return Logic4::FromU64(1, a != b ? 1u : 0u);
        }
        return std::nullopt;
      case NetOp::kLogAnd:
        if (a.IsKnown() && b.IsKnown()) {
          return Logic4::FromU64(1, (a.IsTrue() && b.IsTrue()) ? 1u : 0u);
        }
        return std::nullopt;
      case NetOp::kLogOr:
        if (a.IsKnown() && b.IsKnown()) {
          return Logic4::FromU64(1, (a.IsTrue() || b.IsTrue()) ? 1u : 0u);
        }
        return std::nullopt;
      case NetOp::kConcat:
        break;
      default:
        return std::nullopt;
    }
  }
  if (n.op == NetOp::kConcat) {
    Logic4 out(n.width, false);
    uint32_t dst = n.width;
    for (ValueId pid : n.args) {
      const Logic4& pv = nl.values[pid.Index()].const_val;
      const uint32_t pw = pv.Width();
      if (pw > dst) {
        return std::nullopt;
      }
      dst -= pw;
      for (uint32_t b = 0; b < pw; ++b) {
        out.SetBit(dst + b, pv.Bit(b));
      }
    }
    return out;
  }
  if (n.op == NetOp::kMux && n.args.size() == 3 && a.IsKnown()) {
    return a.IsTrue() ? nl.values[n.args[1].Index()].const_val
                      : nl.values[n.args[2].Index()].const_val;
  }
  return std::nullopt;
}

}  // namespace

Result<PreservedAnalyses> ConstantFoldPass::Run(Netlist& nl) const {
  for (ValueNode& n : nl.values) {
    if (auto folded = TryFoldOp(nl, n); folded.has_value()) {
      n.kind = ValueKind::kConst;
      n.const_val = std::move(*folded);
      n.width = n.const_val.Width();
      n.four_state = n.const_val.HasUnknown();
      n.args.clear();
    }
  }
  return PreservedAnalyses::All();
}

Result<PreservedAnalyses> BlastMemoriesPass::Run(Netlist& nl) const {
  if (max_words == 0 || nl.memories.empty()) {
    return PreservedAnalyses::All();
  }

  std::vector<Memory> kept_memories;
  std::vector<std::optional<std::vector<StateId>>> blasted_states(nl.memories.size());
  std::vector<std::optional<MemId>> mem_remap(nl.memories.size());

  for (size_t mi = 0; mi < nl.memories.size(); ++mi) {
    const Memory& mem = nl.memories[mi];
    if (mem.depth > max_words) {
      mem_remap[mi] = MemId(static_cast<uint32_t>(kept_memories.size()));
      kept_memories.push_back(mem);
      continue;
    }
    std::vector<StateId> word_states;
    word_states.reserve(mem.depth);
    for (uint32_t w = 0; w < mem.depth; ++w) {
      const StateId sid =
          nl.AddState(sv::Format("{}[{}]", mem.name, w), mem.data_width, false, true, mem.loc);
      if (w < mem.init.size() && mem.init[w].has_value()) {
        nl.states[sid.Index()].init = mem.init[w];
      }
      word_states.push_back(sid);
    }

    // Wire write ports into per-word flip-flop next-state mux chains.
    for (const MemWritePort& wp : mem.writes) {
      for (uint32_t w = 0; w < mem.depth; ++w) {
        const StateId sid = word_states[w];
        const ValueId idx_const = nl.AddConstU64(mem.addr_width, w, false, wp.loc);
        const ValueId addr_eq = nl.AddOp(NetOp::kEq, 1u, false,
                                         {nl.Resize(wp.addr, mem.addr_width), idx_const}, wp.loc);
        const ValueId we =
            nl.AddOp(NetOp::kLogAnd, 1u, false, {nl.ToBool(wp.enable), addr_eq}, wp.loc);
        const ValueId cur_next = nl.states[sid.Index()].next;
        const ValueId new_next =
            nl.AddMux(we, nl.Resize(wp.data, mem.data_width), cur_next, wp.loc);
        nl.states[sid.Index()].next = new_next;
        if (wp.clock.has_value()) {
          nl.states[sid.Index()].clock = wp.clock;
        }
      }
    }
    blasted_states[mi] = std::move(word_states);
  }

  // Rewrite MemRead nodes targeting blasted memories into mux trees.
  const size_t orig_val_count = nl.values.size();
  std::vector<ValueId> read_replacement(orig_val_count, ValueId::Invalid());
  bool rewrote_any = false;
  for (size_t vi = 0; vi < orig_val_count; ++vi) {
    if (nl.values[vi].kind != ValueKind::kMemRead) {
      continue;
    }
    const size_t mi = nl.values[vi].mem_id.Index();
    if (const auto& opt_words = blasted_states[mi]; opt_words.has_value()) {
      const auto& words = *opt_words;
      const uint32_t aw = nl.memories[mi].addr_width;
      const ValueId addr = nl.Resize(nl.values[vi].args[0], aw);
      ValueId acc = nl.states[words.back().Index()].value_id;
      for (size_t w = words.size() - 1; w > 0; --w) {
        const auto idx = static_cast<uint32_t>(w - 1);
        const ValueId cmp =
            nl.AddOp(NetOp::kEq, 1u, false, {addr, nl.AddConstU64(aw, idx)}, nl.values[vi].loc);
        acc = nl.AddMux(cmp, nl.states[words[idx].Index()].value_id, acc, nl.values[vi].loc);
      }
      read_replacement[vi] = acc;
      // Neutralize the replaced MemRead node so it no longer references a blasted MemId.
      nl.values[vi].kind = ValueKind::kConst;
      nl.values[vi].const_val = Logic4::Zero(nl.values[vi].width);
      nl.values[vi].mem_id = MemId::Invalid();
      nl.values[vi].args.clear();
      rewrote_any = true;
    } else if (const auto& opt_remap = mem_remap[mi]; opt_remap.has_value()) {
      nl.values[vi].mem_id = *opt_remap;
    }
  }

  nl.memories = std::move(kept_memories);
  if (!rewrote_any) {
    return PreservedAnalyses{.topology = true, .value_ids = true, .memories = false};
  }

  // Rebuild topologically sorted values using replacement IDs.
  auto resolve = [&](ValueId id) -> ValueId {
    if (id.IsValid() && id.Index() < read_replacement.size() &&
        read_replacement[id.Index()].IsValid()) {
      return read_replacement[id.Index()];
    }
    return id;
  };
  for (ValueNode& n : nl.values) {
    for (ValueId& a : n.args) {
      a = resolve(a);
    }
  }
  for (State& st : nl.states) {
    st.next = resolve(st.next);
    if (st.async_reset.has_value()) {
      st.async_reset->signal = resolve(st.async_reset->signal);
      st.async_reset->value = resolve(st.async_reset->value);
    }
  }
  for (TopPort& p : nl.ports) {
    p.value = resolve(p.value);
  }
  for (Check& c : nl.checks) {
    c.enable = resolve(c.enable);
    c.cond = resolve(c.cond);
  }
  for (NamedWire& w : nl.wires) {
    w.value = resolve(w.value);
  }

  // Re-order nodes topologically via post-order DFS so every arg index < consumer index.
  std::vector<uint8_t> state_mark(nl.values.size(), 0);
  std::vector<ValueId> order;
  order.reserve(nl.values.size());
  auto dfs = [&](auto&& self, ValueId id) -> void {
    if (!id.IsValid() || id.Index() >= nl.values.size() || state_mark[id.Index()] != 0) {
      return;
    }
    state_mark[id.Index()] = 1;
    for (ValueId a : nl.values[id.Index()].args) {
      self(self, a);
    }
    state_mark[id.Index()] = 2;
    order.push_back(id);
  };
  for (size_t i = 0; i < nl.values.size(); ++i) {
    dfs(dfs, ValueId(static_cast<uint32_t>(i)));
  }

  std::vector<ValueNode> new_vals;
  new_vals.reserve(order.size());
  std::vector<ValueId> remap(nl.values.size(), ValueId::Invalid());
  for (ValueId old_id : order) {
    remap[old_id.Index()] = ValueId(static_cast<uint32_t>(new_vals.size()));
    new_vals.push_back(std::move(nl.values[old_id.Index()]));
  }
  auto map_id = [&](ValueId id) -> ValueId {
    if (!id.IsValid() || id.Index() >= remap.size()) {
      return id;
    }
    return remap[id.Index()];
  };
  for (ValueNode& n : new_vals) {
    for (ValueId& a : n.args) {
      a = map_id(a);
    }
  }
  nl.values = std::move(new_vals);
  for (State& st : nl.states) {
    st.value_id = map_id(st.value_id);
    st.next = map_id(st.next);
    if (st.clock.has_value()) {
      st.clock->signal = map_id(st.clock->signal);
    }
    if (st.async_reset.has_value()) {
      st.async_reset->signal = map_id(st.async_reset->signal);
      st.async_reset->value = map_id(st.async_reset->value);
    }
  }
  for (Memory& m : nl.memories) {
    for (MemWritePort& wp : m.writes) {
      if (wp.clock.has_value()) {
        wp.clock->signal = map_id(wp.clock->signal);
      }
      wp.enable = map_id(wp.enable);
      wp.addr = map_id(wp.addr);
      wp.data = map_id(wp.data);
    }
  }
  for (TopPort& p : nl.ports) {
    p.value = map_id(p.value);
  }
  for (Check& c : nl.checks) {
    if (c.clock.has_value()) {
      c.clock->signal = map_id(c.clock->signal);
    }
    c.enable = map_id(c.enable);
    c.cond = map_id(c.cond);
  }
  for (NamedWire& w : nl.wires) {
    w.value = map_id(w.value);
  }

  return PreservedAnalyses::None();
}

Result<PreservedAnalyses> DeadCodeElimPass::Run(Netlist& nl) const {
  SideTable<ValueId, uint8_t> live(nl.values.size());
  std::vector<ValueId> work;
  auto mark = [&](ValueId id) {
    if (id.IsValid() && id.Index() < nl.values.size() && !live.Contains(id)) {
      live.Set(id, 1);
      work.push_back(id);
    }
  };

  for (size_t i = 0; i < nl.values.size(); ++i) {
    const ValueKind k = nl.values[i].kind;
    if (k == ValueKind::kInput || k == ValueKind::kState || k == ValueKind::kAnySeq ||
        k == ValueKind::kAnyConst) {
      mark(ValueId(static_cast<uint32_t>(i)));
    }
  }
  for (const TopPort& p : nl.ports) {
    mark(p.value);
  }
  for (const State& st : nl.states) {
    mark(st.value_id);
    mark(st.next);
    if (st.clock.has_value()) {
      mark(st.clock->signal);
    }
    if (st.async_reset.has_value()) {
      mark(st.async_reset->signal);
      mark(st.async_reset->value);
    }
  }
  for (const Memory& m : nl.memories) {
    for (const MemWritePort& wp : m.writes) {
      if (wp.clock.has_value()) {
        mark(wp.clock->signal);
      }
      mark(wp.enable);
      mark(wp.addr);
      mark(wp.data);
    }
  }
  for (const Check& c : nl.checks) {
    if (c.clock.has_value()) {
      mark(c.clock->signal);
    }
    mark(c.enable);
    mark(c.cond);
  }
  for (const NamedWire& w : nl.wires) {
    mark(w.value);
  }

  while (!work.empty()) {
    const ValueId cur = work.back();
    work.pop_back();
    for (ValueId a : nl.values[cur.Index()].args) {
      mark(a);
    }
  }

  if (live.Size() == nl.values.size()) {
    return PreservedAnalyses::All();
  }

  std::vector<ValueNode> compact;
  compact.reserve(live.Size());
  std::vector<ValueId> remap(nl.values.size(), ValueId::Invalid());
  for (size_t i = 0; i < nl.values.size(); ++i) {
    const auto id = ValueId(static_cast<uint32_t>(i));
    if (live.Contains(id)) {
      remap[i] = ValueId(static_cast<uint32_t>(compact.size()));
      compact.push_back(std::move(nl.values[i]));
    }
  }
  auto map_id = [&](ValueId id) -> ValueId {
    return (id.IsValid() && id.Index() < remap.size()) ? remap[id.Index()] : id;
  };
  for (ValueNode& n : compact) {
    for (ValueId& a : n.args) {
      a = map_id(a);
    }
  }
  nl.values = std::move(compact);
  for (State& st : nl.states) {
    st.value_id = map_id(st.value_id);
    st.next = map_id(st.next);
    if (st.clock.has_value()) {
      st.clock->signal = map_id(st.clock->signal);
    }
    if (st.async_reset.has_value()) {
      st.async_reset->signal = map_id(st.async_reset->signal);
      st.async_reset->value = map_id(st.async_reset->value);
    }
  }
  for (Memory& m : nl.memories) {
    for (MemWritePort& wp : m.writes) {
      if (wp.clock.has_value()) {
        wp.clock->signal = map_id(wp.clock->signal);
      }
      wp.enable = map_id(wp.enable);
      wp.addr = map_id(wp.addr);
      wp.data = map_id(wp.data);
    }
  }
  for (TopPort& p : nl.ports) {
    p.value = map_id(p.value);
  }
  for (Check& c : nl.checks) {
    if (c.clock.has_value()) {
      c.clock->signal = map_id(c.clock->signal);
    }
    c.enable = map_id(c.enable);
    c.cond = map_id(c.cond);
  }
  for (NamedWire& w : nl.wires) {
    w.value = map_id(w.value);
  }
  return PreservedAnalyses{.topology = true, .value_ids = false, .memories = true};
}

Result<PreservedAnalyses> VerifyTopologyPass::Run(Netlist& nl) const {
  SV_RETURN_IF_ERROR(nl.VerifyTopology());
  return PreservedAnalyses::All();
}

}  // namespace sv::ir_rtl
