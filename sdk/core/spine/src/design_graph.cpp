/// @file
/// @brief Unified multi-domain `DesignGraph` builder, driver edge extractor, BFS cones, and
/// power-crossing queries.
///
/// Invariant: dense 0-based `EntityId` storage; LHS indexed writes record only the target base as
/// written.

#include "sv/spine/design_graph.hpp"

#include <algorithm>
#include <cstdint>
#include <queue>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "sv/base/format.hpp"
#include "sv/base/json.hpp"

namespace sv::spine {

namespace {

using sv::base::EscapeJson;

std::string_view ClampValueName(ir_power::ClampValue cv) noexcept {
  switch (cv) {
    case ir_power::ClampValue::kZero:
      return "0";
    case ir_power::ClampValue::kOne:
      return "1";
    case ir_power::ClampValue::kLatch:
      return "latch";
    case ir_power::ClampValue::kAny:
      return "any";
  }
  return "0";
}

std::string_view IsolationSenseName(ir_power::IsolationSense s) noexcept {
  return s == ir_power::IsolationSense::kLow ? "low" : "high";
}

// Collects all identifier base names referenced inside an AST expression.
void CollectExprIdents(const syntax::Expr* expr, std::set<std::string>& out) {
  if (expr == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, syntax::IdentExpr>) {
          out.insert(node.name);
        } else if constexpr (std::is_same_v<T, syntax::UnaryExpr>) {
          CollectExprIdents(node.operand.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::BinaryExpr>) {
          CollectExprIdents(node.lhs.get(), out);
          CollectExprIdents(node.rhs.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::TernaryExpr>) {
          CollectExprIdents(node.cond.get(), out);
          CollectExprIdents(node.then_expr.get(), out);
          CollectExprIdents(node.else_expr.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::IndexExpr>) {
          CollectExprIdents(node.base.get(), out);
          CollectExprIdents(node.index.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::SliceExpr>) {
          CollectExprIdents(node.base.get(), out);
          CollectExprIdents(node.lhs.get(), out);
          CollectExprIdents(node.rhs.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::ConcatExpr>) {
          for (const syntax::ExprPtr& el : node.elements) {
            CollectExprIdents(el.get(), out);
          }
        } else if constexpr (std::is_same_v<T, syntax::ReplicateExpr>) {
          CollectExprIdents(node.count.get(), out);
          for (const syntax::ExprPtr& el : node.elements) {
            CollectExprIdents(el.get(), out);
          }
        } else if constexpr (std::is_same_v<T, syntax::MemberExpr>) {
          CollectExprIdents(node.base.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::CastExpr>) {
          CollectExprIdents(node.operand.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::AssignExpr>) {
          CollectExprIdents(node.lhs.get(), out);
          CollectExprIdents(node.rhs.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::CallExpr>) {
          for (const syntax::ExprPtr& a : node.args) {
            CollectExprIdents(a.get(), out);
          }
        }
      },
      expr->node);
}

// Collects written LHS target base identifiers into `targets`, while recording
// any dynamic index/slice selector expressions on the LHS as read dependencies
// in `reads` (so `arr[idx] = val` records `arr` as written and `idx`, `val` as
// driving `arr`, never marking `idx` as written).
void CollectLhsTargetsAndIndexReads(const syntax::Expr* expr, std::set<std::string>& targets,
                                    std::set<std::string>& reads) {
  if (expr == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, syntax::IdentExpr>) {
          targets.insert(node.name);
        } else if constexpr (std::is_same_v<T, syntax::IndexExpr>) {
          CollectLhsTargetsAndIndexReads(node.base.get(), targets, reads);
          CollectExprIdents(node.index.get(), reads);
        } else if constexpr (std::is_same_v<T, syntax::SliceExpr>) {
          CollectLhsTargetsAndIndexReads(node.base.get(), targets, reads);
          CollectExprIdents(node.lhs.get(), reads);
          CollectExprIdents(node.rhs.get(), reads);
        } else if constexpr (std::is_same_v<T, syntax::MemberExpr>) {
          CollectLhsTargetsAndIndexReads(node.base.get(), targets, reads);
        } else if constexpr (std::is_same_v<T, syntax::ConcatExpr>) {
          for (const syntax::ExprPtr& el : node.elements) {
            CollectLhsTargetsAndIndexReads(el.get(), targets, reads);
          }
        }
      },
      expr->node);
}

void CollectStmtDrivers(const syntax::Stmt* stmt,
                        std::vector<std::pair<std::string, std::string>>& out) {
  if (stmt == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, syntax::BlockStmt>) {
          for (const syntax::StmtPtr& s : node.stmts) {
            CollectStmtDrivers(s.get(), out);
          }
        } else if constexpr (std::is_same_v<T, syntax::AssignStmt>) {
          std::set<std::string> lhs_names;
          std::set<std::string> rhs_names;
          CollectLhsTargetsAndIndexReads(node.lhs.get(), lhs_names, rhs_names);
          CollectExprIdents(node.rhs.get(), rhs_names);
          for (const std::string& dst : lhs_names) {
            for (const std::string& src : rhs_names) {
              if (src != dst) {
                out.emplace_back(src, dst);
              }
            }
          }
        } else if constexpr (std::is_same_v<T, syntax::IfStmt>) {
          CollectStmtDrivers(node.then_branch.get(), out);
          CollectStmtDrivers(node.else_branch.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::CaseStmt>) {
          for (const syntax::CaseItem& ci : node.items) {
            CollectStmtDrivers(ci.body.get(), out);
          }
        } else if constexpr (std::is_same_v<T, syntax::ForStmt>) {
          CollectStmtDrivers(node.body.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::ForeachStmt>) {
          CollectStmtDrivers(node.body.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::WhileStmt>) {
          CollectStmtDrivers(node.body.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::ForeverStmt>) {
          CollectStmtDrivers(node.body.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::ForkStmt>) {
          for (const syntax::StmtPtr& b : node.branches) {
            CollectStmtDrivers(b.get(), out);
          }
        } else if constexpr (std::is_same_v<T, syntax::DelayStmt>) {
          CollectStmtDrivers(node.body.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::WaitStmt>) {
          CollectStmtDrivers(node.body.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::EventCtrlStmt>) {
          CollectStmtDrivers(node.body.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::RepeatStmt>) {
          CollectStmtDrivers(node.body.get(), out);
        }
      },
      stmt->node);
}

std::optional<std::string> GetOverlayString(const OverlayRegistry& reg, EntityId id,
                                            std::string_view schema, std::string_view prop) {
  const auto val = reg.GetValue(id, schema, prop);
  if (!val.has_value()) {
    return std::nullopt;
  }
  if (const auto* s = std::get_if<std::string>(&*val); s != nullptr) {
    return *s;
  }
  return std::nullopt;
}

}  // namespace

std::string_view EntityKindName(EntityKind kind) noexcept {
  switch (kind) {
    case EntityKind::kRoot:
      return "root";
    case EntityKind::kModule:
      return "module";
    case EntityKind::kInstance:
      return "instance";
    case EntityKind::kPort:
      return "port";
    case EntityKind::kNet:
      return "net";
    case EntityKind::kVar:
      return "var";
    case EntityKind::kProcess:
      return "process";
    case EntityKind::kMemory:
      return "memory";
    case EntityKind::kPowerDomain:
      return "power_domain";
    case EntityKind::kPowerSwitch:
      return "power_switch";
    case EntityKind::kIsolationRule:
      return "isolation_rule";
    case EntityKind::kScModule:
      return "sc_module";
    case EntityKind::kScSocket:
      return "sc_socket";
    case EntityKind::kCustom:
      return "custom";
  }
  return "custom";
}

EntityId DesignGraph::EnsureRoot() {
  if (!entities_.empty() && entities_[0].kind == EntityKind::kRoot) {
    return EntityId(0u);
  }
  if (const auto existing = FindByPath("/"); existing.has_value()) {
    return *existing;
  }
  return AddEntity(EntityId::Invalid(), EntityKind::kRoot, "");
}

EntityId DesignGraph::AddEntity(EntityId parent, EntityKind kind, std::string name, uint32_t width,
                                bool is_signed, std::string domain_tag, SourceLoc loc) {
  CanonicalPath path;
  if (!parent.IsValid() || parent.Index() >= entities_.size()) {
    parent = EntityId::Invalid();
    if (kind == EntityKind::kRoot && name.empty()) {
      path = CanonicalPath::Root();
    } else if (kind == EntityKind::kPowerDomain && !name.empty()) {
      path = CanonicalPath::Root().WithDomain(name);
    } else if (!name.empty() && name.front() == '/') {
      path = CanonicalPath::Parse(name);
    } else {
      path = CanonicalPath::Root().JoinChild(name);
    }
  } else {
    const CanonicalPath& parent_path = entities_[parent.Index()].path;
    if (kind == EntityKind::kPowerDomain && !name.empty()) {
      path = parent_path.WithDomain(name);
    } else {
      path = parent_path.JoinChild(name);
    }
  }

  const auto id = EntityId(static_cast<uint32_t>(entities_.size()));
  entities_.push_back(EntityRecord{
      .id = id,
      .parent = parent,
      .kind = kind,
      .name = std::move(name),
      .path = std::move(path),
      .width = width,
      .is_signed = is_signed,
      .domain_tag = std::move(domain_tag),
      .loc = loc,
  });
  children_.emplace_back();
  outgoing_drives_.emplace_back();
  incoming_drives_.emplace_back();
  isolated_by_edges_.emplace_back();

  path_index_.emplace(std::string(entities_.back().path.Str()), id);

  if (parent.IsValid()) {
    children_[parent.Index()].push_back(id);
    AddEdge(parent, id, "contains");
  }
  return id;
}

void DesignGraph::AddEdge(EntityId src, EntityId dst, std::string kind) {
  if (!src.IsValid() || !dst.IsValid() || src.Index() >= entities_.size() ||
      dst.Index() >= entities_.size() || kind.empty()) {
    return;
  }

  // Deduplicate identical `(src, dst, kind)` edges.
  if (kind == "drives") {
    for (const size_t eidx : outgoing_drives_[src.Index()]) {
      if (edges_[eidx].dst == dst) {
        return;
      }
    }
  } else if (kind == "isolated_by") {
    for (const size_t eidx : isolated_by_edges_[src.Index()]) {
      if (edges_[eidx].dst == dst) {
        return;
      }
    }
  } else {
    for (const EdgeRecord& existing : edges_) {
      if (existing.src == src && existing.dst == dst && existing.kind == kind) {
        return;
      }
    }
  }

  const size_t edge_idx = edges_.size();
  const bool is_drives = (kind == "drives");
  const bool is_isolated = (kind == "isolated_by");
  edges_.push_back(EdgeRecord{
      .src = src,
      .dst = dst,
      .kind = std::move(kind),
  });
  if (is_drives) {
    outgoing_drives_[src.Index()].push_back(edge_idx);
    incoming_drives_[dst.Index()].push_back(edge_idx);
  } else if (is_isolated) {
    isolated_by_edges_[src.Index()].push_back(edge_idx);
  }
}

EntityId DesignGraph::EnsureHierarchyPath(std::string_view raw_path, EntityKind leaf_kind,
                                          uint32_t width, bool is_signed, SourceLoc loc) {
  const CanonicalPath norm = CanonicalPath::Parse(raw_path);
  if (const auto found = FindByPath(norm.Str()); found.has_value()) {
    return *found;
  }
  const std::vector<std::string_view> segs = norm.Segments();
  EntityId cur = EnsureRoot();
  if (segs.empty()) {
    return cur;
  }
  for (size_t i = 0; i < segs.size(); ++i) {
    const bool is_leaf = (i + 1 == segs.size());
    const CanonicalPath next_path = entities_[cur.Index()].path.JoinChild(segs[i]);
    if (const auto existing = FindByPath(next_path.Str()); existing.has_value()) {
      cur = *existing;
    } else {
      const EntityKind kind =
          is_leaf ? leaf_kind : (i == 0 ? EntityKind::kModule : EntityKind::kInstance);
      cur = AddEntity(cur, kind, std::string(segs[i]), is_leaf ? width : 0u, is_leaf && is_signed,
                      {}, is_leaf ? loc : SourceLoc::Unknown());
    }
  }
  return cur;
}

Status DesignGraph::MergeDesign(const sema::ElaboratedDesign* elab, const ir_rtl::Netlist* nl,
                                const CancellationToken& cancel) {
  SV_RETURN_IF_ERROR(cancel.Check("DesignGraph::MergeDesign"));
  const EntityId root_id = EnsureRoot();

  // 1. Ingest elaborated SystemVerilog hierarchy, ports, nets, vars, memories, and port links.
  if (elab != nullptr) {
    std::unordered_map<const sema::ElaboratedInstance*, EntityId> inst_entities;
    std::unordered_map<const sema::ElaboratedInstance*, std::unordered_map<std::string, EntityId>>
        inst_signals;

    auto walk_inst = [&](auto& self, const sema::ElaboratedInstance& inst, EntityId parent_id,
                         bool is_top) -> Status {
      SV_RETURN_IF_ERROR(cancel.Check("DesignGraph::MergeDesign"));
      const std::string inst_name = inst.inst_name.empty() ? inst.module_name : inst.inst_name;
      const EntityKind inst_kind = is_top ? EntityKind::kModule : EntityKind::kInstance;
      const CanonicalPath expected_path = entities_[parent_id.Index()].path.JoinChild(inst_name);
      EntityId inst_id = EntityId::Invalid();
      if (const auto existing = FindByPath(expected_path.Str()); existing.has_value()) {
        inst_id = *existing;
      } else {
        inst_id = AddEntity(parent_id, inst_kind, inst_name, 0u, false, {}, inst.loc);
      }
      inst_entities[&inst] = inst_id;
      auto& sig_map = inst_signals[&inst];

      for (const sema::ElaboratedSignal& p : inst.Ports()) {
        const CanonicalPath ppath = entities_[inst_id.Index()].path.JoinChild(p.name);
        EntityId pid = EntityId::Invalid();
        if (const auto existing = FindByPath(ppath.Str()); existing.has_value()) {
          pid = *existing;
        } else {
          pid = AddEntity(inst_id, EntityKind::kPort, p.name, p.type.width, p.type.is_signed, {},
                          p.loc);
        }
        sig_map[p.name] = pid;
      }

      for (const sema::ElaboratedSignal& s : inst.Signals()) {
        if (sig_map.contains(s.name)) {
          continue;
        }
        EntityKind kind = EntityKind::kVar;
        if (!s.unpacked_dims.empty()) {
          kind = EntityKind::kMemory;
        } else if (s.type.net_kind != syntax::NetKind::kNone) {
          kind = EntityKind::kNet;
        }
        const CanonicalPath spath = entities_[inst_id.Index()].path.JoinChild(s.name);
        EntityId sid = EntityId::Invalid();
        if (const auto existing = FindByPath(spath.Str()); existing.has_value()) {
          sid = *existing;
        } else {
          sid = AddEntity(inst_id, kind, s.name, s.type.width, s.type.is_signed, {}, s.loc);
        }
        sig_map[s.name] = sid;
      }

      for (size_t pi = 0; pi < inst.Processes().size(); ++pi) {
        const syntax::ProcessDecl* proc = inst.Processes()[pi];
        const std::string pname = sv::Format("proc_{}", pi);
        const SourceLoc ploc = (proc != nullptr) ? proc->loc : inst.loc;
        (void)AddEntity(inst_id, EntityKind::kProcess, pname, 0u, false, {}, ploc);
      }

      for (const sema::ElaboratedInstance& child : inst.children) {
        SV_RETURN_IF_ERROR(self(self, child, inst_id, /*is_top=*/false));
      }
      return OkStatus();
    };

    for (const sema::ElaboratedInstance& top : elab->roots) {
      SV_RETURN_IF_ERROR(walk_inst(walk_inst, top, root_id, /*is_top=*/true));
    }

    // Wire up hierarchical port connections and intra-module AST driver edges.
    auto wire_inst = [&](auto& self, const sema::ElaboratedInstance& inst) -> Status {
      SV_RETURN_IF_ERROR(cancel.Check("DesignGraph::MergeDesign"));
      const auto& parent_sigs = inst_signals[&inst];

      for (const sema::ElaboratedInstance& child : inst.children) {
        if (child.inst_ast != nullptr) {
          const auto& child_sigs = inst_signals[&child];
          size_t pos_idx = 0;
          bool has_wildcard = false;
          std::set<std::string> explicit_ports;
          for (const syntax::NamedConn& conn : child.inst_ast->port_conns) {
            if (conn.is_wildcard) {
              has_wildcard = true;
              continue;
            }

            const sema::ElaboratedSignal* target_port = nullptr;
            if (!conn.port_name.empty()) {
              explicit_ports.insert(conn.port_name);
              for (const sema::ElaboratedSignal& cp : child.Ports()) {
                if (cp.name == conn.port_name) {
                  target_port = &cp;
                  break;
                }
              }
            } else {
              if (pos_idx < child.Ports().size()) {
                target_port = &child.Ports()[pos_idx];
                explicit_ports.insert(target_port->name);
              }
              ++pos_idx;
            }
            if (conn.is_unconnected || target_port == nullptr) {
              continue;
            }
            const auto cit = child_sigs.find(target_port->name);
            if (cit == child_sigs.end()) {
              continue;
            }

            std::set<std::string> parent_names;
            if (conn.expr != nullptr) {
              CollectExprIdents(conn.expr.get(), parent_names);
            } else if (!conn.port_name.empty()) {
              parent_names.insert(conn.port_name);
            }

            for (const std::string& pname : parent_names) {
              const auto pit = parent_sigs.find(pname);
              if (pit == parent_sigs.end()) {
                continue;
              }
              if (target_port->port_dir == syntax::PortDir::kInput) {
                AddEdge(pit->second, cit->second, "drives");
              } else if (target_port->port_dir == syntax::PortDir::kOutput) {
                AddEdge(cit->second, pit->second, "drives");
              } else {
                AddEdge(pit->second, cit->second, "drives");
                AddEdge(cit->second, pit->second, "drives");
              }
            }
          }
          if (has_wildcard) {
            for (const sema::ElaboratedSignal& cp : child.Ports()) {
              if (explicit_ports.contains(cp.name)) {
                continue;
              }
              const auto cit = child_sigs.find(cp.name);
              const auto pit = parent_sigs.find(cp.name);
              if (cit == child_sigs.end() || pit == parent_sigs.end()) {
                continue;
              }
              if (cp.port_dir == syntax::PortDir::kInput) {
                AddEdge(pit->second, cit->second, "drives");
              } else if (cp.port_dir == syntax::PortDir::kOutput) {
                AddEdge(cit->second, pit->second, "drives");
              } else {
                AddEdge(pit->second, cit->second, "drives");
                AddEdge(cit->second, pit->second, "drives");
              }
            }
          }
        }
        SV_RETURN_IF_ERROR(self(self, child));
      }

      // Extract intra-module continuous assign & procedural drivers as fallback / complement.
      for (const syntax::ContinuousAssignDecl* ca : inst.Assigns()) {
        if (ca == nullptr) {
          continue;
        }
        std::set<std::string> lhs_names;
        std::set<std::string> rhs_names;
        CollectExprIdents(ca->lhs.get(), lhs_names);
        CollectExprIdents(ca->rhs.get(), rhs_names);
        for (const std::string& dst_name : lhs_names) {
          const auto dit = parent_sigs.find(dst_name);
          if (dit == parent_sigs.end()) {
            continue;
          }
          for (const std::string& src_name : rhs_names) {
            const auto sit = parent_sigs.find(src_name);
            if (sit != parent_sigs.end() && sit->second != dit->second) {
              AddEdge(sit->second, dit->second, "drives");
            }
          }
        }
      }

      for (const syntax::ProcessDecl* proc : inst.Processes()) {
        if (proc == nullptr || proc->body == nullptr) {
          continue;
        }
        std::vector<std::pair<std::string, std::string>> pairs;
        CollectStmtDrivers(proc->body.get(), pairs);
        for (const auto& [src_name, dst_name] : pairs) {
          const auto sit = parent_sigs.find(src_name);
          const auto dit = parent_sigs.find(dst_name);
          if (sit != parent_sigs.end() && dit != parent_sigs.end() && sit->second != dit->second) {
            AddEdge(sit->second, dit->second, "drives");
          }
        }
      }
      return OkStatus();
    };

    for (const sema::ElaboratedInstance& top : elab->roots) {
      SV_RETURN_IF_ERROR(wire_inst(wire_inst, top));
    }
  }

  // 2. Ingest word-level RTL netlist entities and combinational/sequential SSA driver edges.
  if (nl != nullptr) {
    SV_RETURN_IF_ERROR(cancel.Check("DesignGraph::MergeDesign"));
    const std::string top_name = nl->top_name.empty() ? "top" : nl->top_name;
    const EntityId top_id =
        EnsureHierarchyPath(top_name, EntityKind::kModule, 0u, false, SourceLoc::Unknown());
    (void)top_id;

    std::vector<std::vector<EntityId>> value_entities(nl->values.size());
    auto bind_value = [&](ir_rtl::ValueId vid, EntityId eid) {
      if (!vid.IsValid() || vid.Index() >= value_entities.size() || !eid.IsValid()) {
        return;
      }
      auto& vec = value_entities[vid.Index()];
      if (std::ranges::find(vec, eid) == vec.end()) {
        vec.push_back(eid);
      }
    };

    std::vector<EntityId> port_entities;
    port_entities.reserve(nl->ports.size());
    for (const ir_rtl::TopPort& p : nl->ports) {
      const std::string full = top_name + "." + p.name;
      const EntityId eid =
          EnsureHierarchyPath(full, EntityKind::kPort, p.width, p.is_signed, p.loc);
      port_entities.push_back(eid);
      if (p.dir == syntax::PortDir::kInput || p.dir == syntax::PortDir::kInout) {
        bind_value(p.value, eid);
      }
    }

    std::vector<EntityId> state_entities;
    state_entities.reserve(nl->states.size());
    for (const ir_rtl::State& st : nl->states) {
      const EntityId eid =
          EnsureHierarchyPath(st.name, EntityKind::kVar, st.width, st.is_signed, st.loc);
      state_entities.push_back(eid);
      bind_value(st.value_id, eid);
    }

    std::vector<EntityId> mem_entities;
    mem_entities.reserve(nl->memories.size());
    for (const ir_rtl::Memory& mem : nl->memories) {
      const EntityId eid =
          EnsureHierarchyPath(mem.name, EntityKind::kMemory, mem.data_width, false, mem.loc);
      mem_entities.push_back(eid);
    }

    std::vector<EntityId> wire_entities;
    wire_entities.reserve(nl->wires.size());
    for (const ir_rtl::NamedWire& w : nl->wires) {
      const EntityId eid =
          EnsureHierarchyPath(w.name, EntityKind::kNet, w.width, w.is_signed, SourceLoc::Unknown());
      wire_entities.push_back(eid);
      bind_value(w.value, eid);
    }

    // Bind any standalone `kInput` nodes that were not listed in `ports`/`wires`.
    for (size_t vi = 0; vi < nl->values.size(); ++vi) {
      const ir_rtl::ValueNode& vn = nl->values[vi];
      if (vn.kind == ir_rtl::ValueKind::kInput && value_entities[vi].empty() && !vn.name.empty()) {
        const std::string full =
            (vn.name.find('.') != std::string::npos) ? vn.name : (top_name + "." + vn.name);
        const EntityId eid =
            EnsureHierarchyPath(full, EntityKind::kPort, vn.width, vn.is_signed, vn.loc);
        bind_value(ir_rtl::ValueId(static_cast<uint32_t>(vi)), eid);
      }
    }

    // Helper: walks backwards through SSA `kOp`/`kMemRead` operands to find nearest upstream
    // named entities driving `start_vid` (excluding `target_entity` itself).
    auto collect_upstream = [&](ir_rtl::ValueId start_vid, EntityId target_entity,
                                std::vector<EntityId>& out_srcs) {
      if (!start_vid.IsValid() || start_vid.Index() >= nl->values.size()) {
        return;
      }
      std::vector<uint8_t> visited(nl->values.size(), 0u);
      std::queue<ir_rtl::ValueId> q;
      q.push(start_vid);
      visited[start_vid.Index()] = 1u;

      while (!q.empty()) {
        const ir_rtl::ValueId cur = q.front();
        q.pop();
        const ir_rtl::ValueNode& vn = nl->values[cur.Index()];

        if (vn.kind == ir_rtl::ValueKind::kMemRead && vn.mem_id.IsValid() &&
            vn.mem_id.Index() < mem_entities.size()) {
          const EntityId meid = mem_entities[vn.mem_id.Index()];
          if (meid != target_entity) {
            out_srcs.push_back(meid);
          }
        }

        bool hit_named_boundary = false;
        if (cur != start_vid || vn.kind == ir_rtl::ValueKind::kInput ||
            vn.kind == ir_rtl::ValueKind::kState) {
          for (const EntityId eid : value_entities[cur.Index()]) {
            if (eid != target_entity) {
              out_srcs.push_back(eid);
              hit_named_boundary = true;
            }
          }
        }
        if (hit_named_boundary &&
            (vn.kind == ir_rtl::ValueKind::kState || vn.kind == ir_rtl::ValueKind::kInput)) {
          continue;
        }
        if (hit_named_boundary && cur != start_vid) {
          continue;
        }

        for (const ir_rtl::ValueId arg : vn.args) {
          if (arg.IsValid() && arg.Index() < nl->values.size() && visited[arg.Index()] == 0u) {
            visited[arg.Index()] = 1u;
            q.push(arg);
          }
        }
      }
    };

    // Emit sequential next-state & reset driver edges.
    std::vector<EntityId> srcs;
    for (size_t si = 0; si < nl->states.size(); ++si) {
      SV_RETURN_IF_ERROR(cancel.Check("DesignGraph::MergeDesign"));
      const ir_rtl::State& st = nl->states[si];
      const EntityId dst_id = state_entities[si];
      if (st.next.IsValid()) {
        srcs.clear();
        collect_upstream(st.next, dst_id, srcs);
        for (const EntityId src_id : srcs) {
          if (src_id != dst_id) {
            AddEdge(src_id, dst_id, "drives");
          }
        }
      }
      if (st.async_reset.has_value() && st.async_reset->value.IsValid()) {
        srcs.clear();
        collect_upstream(st.async_reset->value, dst_id, srcs);
        for (const EntityId src_id : srcs) {
          if (src_id != dst_id) {
            AddEdge(src_id, dst_id, "drives");
          }
        }
      }
    }

    // Emit memory write-port driver edges.
    for (size_t mi = 0; mi < nl->memories.size(); ++mi) {
      const ir_rtl::Memory& mem = nl->memories[mi];
      const EntityId mem_id = mem_entities[mi];
      for (const ir_rtl::MemWritePort& wp : mem.writes) {
        for (const ir_rtl::ValueId vid : {wp.enable, wp.addr, wp.data}) {
          if (!vid.IsValid()) {
            continue;
          }
          srcs.clear();
          collect_upstream(vid, mem_id, srcs);
          for (const EntityId src_id : srcs) {
            if (src_id != mem_id) {
              AddEdge(src_id, mem_id, "drives");
            }
          }
        }
      }
    }

    // Emit combinational named-wire driver edges.
    for (size_t wi = 0; wi < nl->wires.size(); ++wi) {
      SV_RETURN_IF_ERROR(cancel.Check("DesignGraph::MergeDesign"));
      const ir_rtl::NamedWire& w = nl->wires[wi];
      const EntityId dst_id = wire_entities[wi];
      if (!w.value.IsValid() || w.value.Index() >= nl->values.size()) {
        continue;
      }
      const ir_rtl::ValueNode& vn = nl->values[w.value.Index()];
      if (vn.kind == ir_rtl::ValueKind::kOp || vn.kind == ir_rtl::ValueKind::kMemRead) {
        srcs.clear();
        collect_upstream(w.value, dst_id, srcs);
        for (const EntityId src_id : srcs) {
          if (src_id != dst_id) {
            AddEdge(src_id, dst_id, "drives");
          }
        }
      }
    }

    // Emit output port driver edges.
    for (size_t pi = 0; pi < nl->ports.size(); ++pi) {
      const ir_rtl::TopPort& p = nl->ports[pi];
      if (p.dir != syntax::PortDir::kOutput && p.dir != syntax::PortDir::kInout) {
        continue;
      }
      const EntityId dst_id = port_entities[pi];
      srcs.clear();
      collect_upstream(p.value, dst_id, srcs);
      for (const EntityId src_id : srcs) {
        if (src_id != dst_id) {
          AddEdge(src_id, dst_id, "drives");
        }
      }
    }
  }

  return OkStatus();
}

Status DesignGraph::ApplyPowerIntent(const ir_power::PowerIntent& upf, std::string source_uri,
                                     const CancellationToken& cancel) {
  SV_RETURN_IF_ERROR(cancel.Check("DesignGraph::ApplyPowerIntent"));
  const EntityId root_id = EnsureRoot();
  const LayerId upf_layer =
      overlays_.AddLayer("upf", LayerPrecedence::kSocSublayer, std::move(source_uri));

  // Collect top-level module entities for `-include_scope` when UPF scope is empty.
  std::vector<EntityId> top_modules;
  for (const EntityId ch : Children(root_id)) {
    if (entities_[ch.Index()].kind == EntityKind::kModule) {
      top_modules.push_back(ch);
    }
  }

  auto resolve_scope_entity = [&](std::string_view scope) -> EntityId {
    if (scope.empty() || scope == "." || scope == "/") {
      return top_modules.empty() ? root_id : top_modules.front();
    }
    if (const auto found = FindByPath(scope); found.has_value()) {
      return *found;
    }
    // Fallback: match by leaf name under top modules or anywhere in the hierarchy.
    for (const EntityId tm : top_modules) {
      const CanonicalPath candidate = entities_[tm.Index()].path.JoinChild(scope);
      if (const auto found = FindByPath(candidate.Str()); found.has_value()) {
        return *found;
      }
    }
    for (const EntityRecord& rec : entities_) {
      if ((rec.kind == EntityKind::kModule || rec.kind == EntityKind::kInstance) &&
          rec.name == scope) {
        return rec.id;
      }
    }
    return root_id;
  };

  auto resolve_element_entity = [&](std::string_view scope,
                                    std::string_view elem) -> std::optional<EntityId> {
    if (elem.empty() || elem == ".") {
      return resolve_scope_entity(scope);
    }
    if (!scope.empty()) {
      const std::string combined = std::string(scope) + "/" + std::string(elem);
      if (const auto found = FindByPath(combined); found.has_value()) {
        return found;
      }
    }
    if (const auto found = FindByPath(elem); found.has_value()) {
      return found;
    }
    for (const EntityId tm : top_modules) {
      const CanonicalPath candidate = entities_[tm.Index()].path.JoinChild(elem);
      if (const auto found = FindByPath(candidate.Str()); found.has_value()) {
        return found;
      }
    }
    for (const EntityRecord& rec : entities_) {
      if (rec.name == elem && rec.kind != EntityKind::kPowerDomain &&
          rec.kind != EntityKind::kPowerSwitch && rec.kind != EntityKind::kIsolationRule) {
        return rec.id;
      }
    }
    return std::nullopt;
  };

  std::unordered_map<std::string, EntityId> domain_entities;
  std::unordered_map<std::string, std::vector<EntityId>> domain_targets;

  // 1. Power domains.
  for (const ir_power::PowerDomain& pd : upf.domains) {
    SV_RETURN_IF_ERROR(cancel.Check("DesignGraph::ApplyPowerIntent"));
    const EntityId scope_id = resolve_scope_entity(pd.scope);
    const EntityId dom_id = AddEntity(scope_id, EntityKind::kPowerDomain, pd.name, 0u, false,
                                      pd.name, SourceLoc::Unknown());
    domain_entities[pd.name] = dom_id;

    const bool switchable = upf.HasSwitchableDomain(pd.name);
    auto apply_dom_overlays = [&](EntityId target) {
      overlays_.ApplyOpinion(upf_layer, target, "upf.power_domain", "domain", pd.name,
                             SourceLoc::Unknown(), "create_power_domain");
      overlays_.ApplyOpinion(upf_layer, target, "upf.power_domain", "switchable", switchable,
                             SourceLoc::Unknown(), "create_power_domain");
      if (!pd.primary_supply_set.empty()) {
        overlays_.ApplyOpinion(upf_layer, target, "upf.power_domain", "primary_supply_set",
                               pd.primary_supply_set);
      }
      if (!pd.primary_power_net.empty()) {
        overlays_.ApplyOpinion(upf_layer, target, "upf.power_domain", "primary_power_net",
                               pd.primary_power_net);
      }
      if (!pd.primary_ground_net.empty()) {
        overlays_.ApplyOpinion(upf_layer, target, "upf.power_domain", "primary_ground_net",
                               pd.primary_ground_net);
      }
    };

    apply_dom_overlays(dom_id);
    std::vector<EntityId>& targets = domain_targets[pd.name];
    auto add_target = [&](EntityId tid) {
      if (!tid.IsValid() || tid == dom_id) {
        return;
      }
      if (std::ranges::find(targets, tid) == targets.end()) {
        targets.push_back(tid);
      }
      entities_[tid.Index()].domain_tag = pd.name;
      apply_dom_overlays(tid);
      AddEdge(tid, dom_id, "power_domain");
    };

    if (pd.include_scope) {
      add_target(scope_id);
    }
    for (const std::string& elem : pd.elements) {
      if (const auto tid = resolve_element_entity(pd.scope, elem); tid.has_value()) {
        add_target(*tid);
      }
    }
  }

  // 2. Power switches.
  for (const ir_power::PowerSwitch& sw : upf.switches) {
    SV_RETURN_IF_ERROR(cancel.Check("DesignGraph::ApplyPowerIntent"));
    EntityId parent_id = root_id;
    if (const auto dit = domain_entities.find(sw.domain); dit != domain_entities.end()) {
      parent_id = dit->second;
    }
    const EntityId sw_id = AddEntity(parent_id, EntityKind::kPowerSwitch, sw.name, 0u, false,
                                     sw.domain, SourceLoc::Unknown());
    overlays_.ApplyOpinion(upf_layer, sw_id, "upf.power_switch", "domain", sw.domain);
    overlays_.ApplyOpinion(upf_layer, sw_id, "upf.power_switch", "input_supply", sw.input_supply);
    overlays_.ApplyOpinion(upf_layer, sw_id, "upf.power_switch", "output_supply", sw.output_supply);
    overlays_.ApplyOpinion(upf_layer, sw_id, "upf.power_switch", "control_port", sw.control_port);
    overlays_.ApplyOpinion(upf_layer, sw_id, "upf.power_switch", "ack_port", sw.ack_port);
    overlays_.ApplyOpinion(upf_layer, sw_id, "upf.power_switch", "active_high", sw.active_high);
  }

  // 3. Isolation rules.
  for (const ir_power::IsolationRule& iso : upf.isolations) {
    SV_RETURN_IF_ERROR(cancel.Check("DesignGraph::ApplyPowerIntent"));
    EntityId parent_id = root_id;
    if (const auto dit = domain_entities.find(iso.domain); dit != domain_entities.end()) {
      parent_id = dit->second;
    }
    const EntityId iso_id = AddEntity(parent_id, EntityKind::kIsolationRule, iso.name, 0u, false,
                                      iso.domain, SourceLoc::Unknown());

    auto apply_iso_overlays = [&](EntityId target) {
      overlays_.ApplyOpinion(upf_layer, target, "upf.isolation", "rule_name", iso.name,
                             SourceLoc::Unknown(), "set_isolation");
      overlays_.ApplyOpinion(upf_layer, target, "upf.isolation", "domain", iso.domain);
      overlays_.ApplyOpinion(upf_layer, target, "upf.isolation", "clamp_value",
                             std::string(ClampValueName(iso.clamp_value)));
      overlays_.ApplyOpinion(upf_layer, target, "upf.isolation", "sense",
                             std::string(IsolationSenseName(iso.sense)));
      overlays_.ApplyOpinion(upf_layer, target, "upf.isolation", "isolation_signal",
                             iso.isolation_signal);
      overlays_.ApplyOpinion(upf_layer, target, "upf.isolation", "location", iso.location);
      overlays_.ApplyOpinion(upf_layer, target, "upf.isolation", "applies_to", iso.applies_to);
      if (!iso.isolation_supply_set.empty()) {
        overlays_.ApplyOpinion(upf_layer, target, "upf.isolation", "isolation_supply_set",
                               iso.isolation_supply_set);
      }
    };

    apply_iso_overlays(iso_id);
    if (parent_id != root_id) {
      apply_iso_overlays(parent_id);
    }

    if (!iso.elements.empty()) {
      for (const std::string& elem : iso.elements) {
        if (const auto tid = resolve_element_entity(upf.top_scope, elem); tid.has_value()) {
          apply_iso_overlays(*tid);
          AddEdge(*tid, iso_id, "isolated_by");
        }
      }
    } else if (const auto tit = domain_targets.find(iso.domain); tit != domain_targets.end()) {
      for (const EntityId tid : tit->second) {
        apply_iso_overlays(tid);
        AddEdge(tid, iso_id, "isolated_by");
      }
    }
  }

  // 4. Retention rules.
  for (const ir_power::RetentionRule& ret : upf.retentions) {
    SV_RETURN_IF_ERROR(cancel.Check("DesignGraph::ApplyPowerIntent"));
    auto apply_ret_overlays = [&](EntityId target) {
      overlays_.ApplyOpinion(upf_layer, target, "upf.retention", "rule_name", ret.name,
                             SourceLoc::Unknown(), "set_retention");
      overlays_.ApplyOpinion(upf_layer, target, "upf.retention", "domain", ret.domain);
      overlays_.ApplyOpinion(upf_layer, target, "upf.retention", "save_signal", ret.save_signal);
      overlays_.ApplyOpinion(upf_layer, target, "upf.retention", "restore_signal",
                             ret.restore_signal);
      overlays_.ApplyOpinion(upf_layer, target, "upf.retention", "save_active_high",
                             ret.save_active_high);
      overlays_.ApplyOpinion(upf_layer, target, "upf.retention", "restore_active_high",
                             ret.restore_active_high);
      if (!ret.retention_supply_set.empty()) {
        overlays_.ApplyOpinion(upf_layer, target, "upf.retention", "retention_supply_set",
                               ret.retention_supply_set);
      }
    };

    if (const auto dit = domain_entities.find(ret.domain); dit != domain_entities.end()) {
      apply_ret_overlays(dit->second);
    }
    if (!ret.elements.empty()) {
      for (const std::string& elem : ret.elements) {
        if (const auto tid = resolve_element_entity(upf.top_scope, elem); tid.has_value()) {
          apply_ret_overlays(*tid);
        }
      }
    } else if (const auto tit = domain_targets.find(ret.domain); tit != domain_targets.end()) {
      for (const EntityId tid : tit->second) {
        apply_ret_overlays(tid);
      }
    }
  }

  return OkStatus();
}

Result<DesignGraph> DesignGraph::Build(const sema::ElaboratedDesign* elab,
                                       const ir_rtl::Netlist* nl, const ir_power::PowerIntent* upf,
                                       const CancellationToken& cancel) {
  SV_RETURN_IF_ERROR(cancel.Check("DesignGraph::Build"));
  DesignGraph graph;
  (void)graph.EnsureRoot();
  SV_RETURN_IF_ERROR(graph.MergeDesign(elab, nl, cancel));
  if (upf != nullptr) {
    SV_RETURN_IF_ERROR(graph.ApplyPowerIntent(*upf, {}, cancel));
  }
  return graph;
}

const EntityRecord* DesignGraph::GetEntity(EntityId id) const noexcept {
  if (!id.IsValid() || id.Index() >= entities_.size()) {
    return nullptr;
  }
  return &entities_[id.Index()];
}

EntityRecord* DesignGraph::GetEntityMutable(EntityId id) noexcept {
  if (!id.IsValid() || id.Index() >= entities_.size()) {
    return nullptr;
  }
  return &entities_[id.Index()];
}

std::optional<EntityId> DesignGraph::FindByPath(std::string_view path) const {
  if (const auto it = path_index_.find(std::string(path)); it != path_index_.end()) {
    return it->second;
  }
  const CanonicalPath norm = CanonicalPath::Parse(path);
  if (const auto it = path_index_.find(std::string(norm.Str())); it != path_index_.end()) {
    return it->second;
  }
  return std::nullopt;
}

std::span<const EntityId> DesignGraph::Children(EntityId parent) const noexcept {
  if (!parent.IsValid() || parent.Index() >= children_.size()) {
    return {};
  }
  return children_[parent.Index()];
}

std::string DesignGraph::ResolvePowerDomain(EntityId id) const {
  EntityId cur = id;
  size_t guard = 0;
  while (cur.IsValid() && cur.Index() < entities_.size() && guard <= entities_.size()) {
    ++guard;
    if (const auto ov = GetOverlayString(overlays_, cur, "upf.power_domain", "domain");
        ov.has_value() && !ov->empty()) {
      return *ov;
    }
    const EntityRecord& rec = entities_[cur.Index()];
    if (!rec.domain_tag.empty()) {
      return rec.domain_tag;
    }
    cur = rec.parent;
  }
  return {};
}

Result<ConeSlice> DesignGraph::FaninCone(EntityId root, uint32_t max_depth, size_t max_nodes,
                                         const CancellationToken& cancel) const {
  SV_RETURN_IF_ERROR(cancel.Check("DesignGraph::FaninCone"));
  if (!root.IsValid() || root.Index() >= entities_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, "FaninCone: invalid root EntityId"));
  }

  ConeSlice slice{.root = root, .nodes = {}, .edges = {}, .truncated = false};
  if (max_nodes == 0) {
    slice.truncated = true;
    return slice;
  }

  std::unordered_set<EntityId> visited;
  std::unordered_set<size_t> added_edges;
  std::queue<std::pair<EntityId, uint32_t>> q;

  visited.insert(root);
  slice.nodes.push_back(root);
  q.emplace(root, 0u);

  while (!q.empty()) {
    SV_RETURN_IF_ERROR(cancel.Check("DesignGraph::FaninCone"));
    const auto [cur, depth] = q.front();
    q.pop();

    for (const size_t eidx : incoming_drives_[cur.Index()]) {
      const EdgeRecord& edge = edges_[eidx];
      const EntityId prev = edge.src;

      if (!visited.contains(prev)) {
        if (depth >= max_depth || slice.nodes.size() >= max_nodes) {
          slice.truncated = true;
          continue;
        }
        visited.insert(prev);
        slice.nodes.push_back(prev);
        q.emplace(prev, depth + 1u);
      }

      if (visited.contains(prev) && added_edges.insert(eidx).second) {
        slice.edges.push_back(edge);
      }
    }
  }
  return slice;
}

Result<ConeSlice> DesignGraph::FanoutCone(EntityId root, uint32_t max_depth, size_t max_nodes,
                                          const CancellationToken& cancel) const {
  SV_RETURN_IF_ERROR(cancel.Check("DesignGraph::FanoutCone"));
  if (!root.IsValid() || root.Index() >= entities_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, "FanoutCone: invalid root EntityId"));
  }

  ConeSlice slice{.root = root, .nodes = {}, .edges = {}, .truncated = false};
  if (max_nodes == 0) {
    slice.truncated = true;
    return slice;
  }

  std::unordered_set<EntityId> visited;
  std::unordered_set<size_t> added_edges;
  std::queue<std::pair<EntityId, uint32_t>> q;

  visited.insert(root);
  slice.nodes.push_back(root);
  q.emplace(root, 0u);

  while (!q.empty()) {
    SV_RETURN_IF_ERROR(cancel.Check("DesignGraph::FanoutCone"));
    const auto [cur, depth] = q.front();
    q.pop();

    for (const size_t eidx : outgoing_drives_[cur.Index()]) {
      const EdgeRecord& edge = edges_[eidx];
      const EntityId next = edge.dst;

      if (!visited.contains(next)) {
        if (depth >= max_depth || slice.nodes.size() >= max_nodes) {
          slice.truncated = true;
          continue;
        }
        visited.insert(next);
        slice.nodes.push_back(next);
        q.emplace(next, depth + 1u);
      }

      if (visited.contains(next) && added_edges.insert(eidx).second) {
        slice.edges.push_back(edge);
      }
    }
  }
  return slice;
}

std::vector<PowerCrossing> DesignGraph::FindPowerCrossings() const {
  std::vector<PowerCrossing> crossings;

  auto find_isolation_for = [&](EntityId start, std::string_view expected_domain,
                                bool is_src) -> std::optional<std::string> {
    EntityId cur = start;
    size_t guard = 0;
    while (cur.IsValid() && cur.Index() < entities_.size() && guard <= entities_.size()) {
      ++guard;
      // Stop walking if we crossed out of `expected_domain` into a different ancestor domain.
      const std::string cur_dom = ResolvePowerDomain(cur);
      if (!cur_dom.empty() && cur_dom != expected_domain) {
        break;
      }

      // Check direct `"upf.isolation"` overlay on `cur`.
      if (const auto rname = GetOverlayString(overlays_, cur, "upf.isolation", "rule_name");
          rname.has_value() && !rname->empty()) {
        const auto applies =
            GetOverlayString(overlays_, cur, "upf.isolation", "applies_to").value_or("outputs");
        const bool match = is_src ? (applies.empty() || applies == "outputs" || applies == "both")
                                  : (applies == "inputs" || applies == "both");
        if (match) {
          return rname;
        }
      }

      // Check explicit `"isolated_by"` edge on `cur`.
      for (const size_t eidx : isolated_by_edges_[cur.Index()]) {
        const EntityId iso_id = edges_[eidx].dst;
        if (iso_id.IsValid() && iso_id.Index() < entities_.size()) {
          const auto applies = GetOverlayString(overlays_, iso_id, "upf.isolation", "applies_to")
                                   .value_or("outputs");
          const bool match = is_src ? (applies.empty() || applies == "outputs" || applies == "both")
                                    : (applies == "inputs" || applies == "both");
          if (match) {
            return entities_[iso_id.Index()].name;
          }
        }
      }

      cur = entities_[cur.Index()].parent;
    }
    return std::nullopt;
  };

  for (const EdgeRecord& edge : edges_) {
    if (edge.kind != "drives") {
      continue;
    }
    const std::string src_dom = ResolvePowerDomain(edge.src);
    const std::string dst_dom = ResolvePowerDomain(edge.dst);
    if (src_dom.empty() || dst_dom.empty() || src_dom == dst_dom) {
      continue;
    }

    std::string iso_rule;
    bool has_iso = false;
    if (const auto r = find_isolation_for(edge.src, src_dom, /*is_src=*/true); r.has_value()) {
      has_iso = true;
      iso_rule = *r;
    } else if (const auto r2 = find_isolation_for(edge.dst, dst_dom, /*is_src=*/false);
               r2.has_value()) {
      has_iso = true;
      iso_rule = *r2;
    }

    crossings.push_back(PowerCrossing{
        .src = edge.src,
        .dst = edge.dst,
        .src_domain = src_dom,
        .dst_domain = dst_dom,
        .has_isolation = has_iso,
        .isolation_rule = std::move(iso_rule),
    });
  }

  return crossings;
}

std::string DesignGraph::ExportEntitiesJson(size_t max_entities, size_t budget_bytes) const {
  constexpr std::string_view kFooterFalse = "],\"truncated\":false}";
  constexpr std::string_view kFooterTrue = "],\"truncated\":true}";
  constexpr size_t kMaxFooterLen = kFooterFalse.size();

  const std::string header = sv::Format(R"({"total":{},"entities":[)", entities_.size());
  if (budget_bytes < header.size() + kMaxFooterLen) {
    return "{}";
  }

  std::string out;
  out.reserve(std::min(budget_bytes, size_t{4096}));
  out.append(header);

  const size_t limit = std::min(entities_.size(), max_entities);
  bool truncated = (limit < entities_.size());
  bool first = true;

  for (size_t i = 0; i < limit; ++i) {
    const EntityRecord& rec = entities_[i];
    std::string item;
    item.reserve(128);
    item.append("{\"id\":");
    item.append(std::to_string(rec.id.raw));
    item.append(",\"parent\":");
    if (rec.parent.IsValid()) {
      item.append(std::to_string(rec.parent.raw));
    } else {
      item.append("null");
    }
    item.append(",\"kind\":");
    item.append(EscapeJson(EntityKindName(rec.kind)));
    item.append(",\"name\":");
    item.append(EscapeJson(rec.name));
    item.append(",\"path\":");
    item.append(EscapeJson(rec.path.Str()));
    item.append(",\"width\":");
    item.append(std::to_string(rec.width));
    item.append(",\"signed\":");
    item.append(rec.is_signed ? "true" : "false");
    item.append(",\"domain\":");
    item.append(EscapeJson(ResolvePowerDomain(rec.id)));
    item.push_back('}');

    const size_t extra = (first ? 0u : 1u) + item.size();
    if (out.size() + extra + kMaxFooterLen > budget_bytes) {
      truncated = true;
      break;
    }
    if (!first) {
      out.push_back(',');
    }
    first = false;
    out.append(item);
  }

  out.append(truncated ? kFooterTrue : kFooterFalse);
  return out;
}

std::string DesignGraph::ExportConeJson(const ConeSlice& cone, size_t budget_bytes) const {
  constexpr std::string_view kMid = "],\"edges\":[";
  constexpr std::string_view kFooterFalse = "],\"truncated\":false}";
  constexpr std::string_view kFooterTrue = "],\"truncated\":true}";
  constexpr size_t kMaxFooterLen = kFooterFalse.size();

  const EntityRecord* root_rec = GetEntity(cone.root);
  const std::string_view root_path = (root_rec != nullptr) ? root_rec->path.Str() : "";
  const std::string header =
      sv::Format(R"({"root":{},"root_path":{},"nodes":[)", cone.root.raw, EscapeJson(root_path));
  if (budget_bytes < header.size() + kMid.size() + kMaxFooterLen) {
    return "{}";
  }

  std::string out;
  out.reserve(std::min(budget_bytes, size_t{4096}));
  out.append(header);

  bool truncated = cone.truncated;
  bool first_node = true;
  for (const EntityId nid : cone.nodes) {
    const EntityRecord* rec = GetEntity(nid);
    if (rec == nullptr) {
      continue;
    }
    std::string item;
    item.reserve(96);
    item.append("{\"id\":");
    item.append(std::to_string(rec->id.raw));
    item.append(",\"kind\":");
    item.append(EscapeJson(EntityKindName(rec->kind)));
    item.append(",\"path\":");
    item.append(EscapeJson(rec->path.Str()));
    item.append(",\"domain\":");
    item.append(EscapeJson(ResolvePowerDomain(rec->id)));
    item.push_back('}');

    const size_t extra = (first_node ? 0u : 1u) + item.size();
    if (out.size() + extra + kMid.size() + kMaxFooterLen > budget_bytes) {
      truncated = true;
      break;
    }
    if (!first_node) {
      out.push_back(',');
    }
    first_node = false;
    out.append(item);
  }

  out.append(kMid);

  bool first_edge = true;
  for (const EdgeRecord& edge : cone.edges) {
    std::string item;
    item.reserve(48);
    item.append("{\"src\":");
    item.append(std::to_string(edge.src.raw));
    item.append(",\"dst\":");
    item.append(std::to_string(edge.dst.raw));
    item.append(",\"kind\":");
    item.append(EscapeJson(edge.kind));
    item.push_back('}');

    const size_t extra = (first_edge ? 0u : 1u) + item.size();
    if (out.size() + extra + kMaxFooterLen > budget_bytes) {
      truncated = true;
      break;
    }
    if (!first_edge) {
      out.push_back(',');
    }
    first_edge = false;
    out.append(item);
  }

  out.append(truncated ? kFooterTrue : kFooterFalse);
  return out;
}

}  // namespace sv::spine
