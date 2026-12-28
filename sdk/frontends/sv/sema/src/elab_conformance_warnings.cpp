/// @file
/// @brief IEEE 1800-2023 elaborated-instance conformance checks (`default_nettype none`,
///        gate/switch UDNT restrictions) and structured semantic warnings (`W3507`/`W3508`).

#include <algorithm>
#include <charconv>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "elab_conformance_internal.hpp"
#include "sv/base/format.hpp"
#include "sv/sema/design_index.hpp"
#include "sv/sema/type_resolver.hpp"

namespace sv::sema::detail {

using namespace sv::syntax;
using sv::syntax::NetKind;

namespace {

// =============================================================================
// 5. Clause 28/29 Gate, UDP & Bidirectional Switch UDNT Connection Checks
// =============================================================================

std::string_view GateKindName(const GateInstDecl& g) noexcept {
  if (!g.primitive_kw.empty()) {
    return g.primitive_kw;
  }
  switch (g.kind) {
    case GateKind::kAnd:
      return "and";
    case GateKind::kNand:
      return "nand";
    case GateKind::kOr:
      return "or";
    case GateKind::kNor:
      return "nor";
    case GateKind::kXor:
      return "xor";
    case GateKind::kXnor:
      return "xnor";
    case GateKind::kBuf:
      return "buf";
    case GateKind::kNot:
      return "not";
    case GateKind::kBufif0:
      return "bufif0";
    case GateKind::kBufif1:
      return "bufif1";
    case GateKind::kNotif0:
      return "notif0";
    case GateKind::kNotif1:
      return "notif1";
    case GateKind::kSwitchBidi:
      return "tran";
    case GateKind::kSwitchUni:
      return "nmos";
    case GateKind::kPull:
      return "pullup";
  }
  return "gate";
}

const IdentExpr* BareIdentOf(const Expr* e) noexcept {
  if (e == nullptr) {
    return nullptr;
  }
  const auto* id = std::get_if<IdentExpr>(&e->node);
  if (id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
    return id;
  }
  return nullptr;
}

// =============================================================================
// 7. Structured Semantic Warnings: Port Width Mismatch (§23.3.3.2) & Shadowing (§23.9)
// =============================================================================

bool IsCheckableIntegralSignal(const ElaboratedSignal& sig) noexcept {
  if (sig.is_untyped || !sig.unpacked_dims.empty() || sig.type.is_user_nettype) {
    return false;
  }
  if (sig.type.net_kind == NetKind::kInterconnect) {
    return false;
  }
  switch (sig.type.kind) {
    case BaseTypeKind::kLogic:
    case BaseTypeKind::kBit:
    case BaseTypeKind::kInt:
    case BaseTypeKind::kInteger:
    case BaseTypeKind::kShortint:
    case BaseTypeKind::kLongint:
    case BaseTypeKind::kByte:
    case BaseTypeKind::kTime:
    case BaseTypeKind::kEnum:
    case BaseTypeKind::kStructPacked:
    case BaseTypeKind::kUnionPacked:
      return sig.type.is_packed && sig.type.width > 0u;
    default:
      return false;
  }
}

std::optional<uint32_t> ParsePlainDecimalU32(std::string_view s) noexcept {
  if (s.empty()) {
    return std::nullopt;
  }
  uint64_t val = 0;
  bool any_digit = false;
  for (const char ch : s) {
    if (ch == '_') {
      continue;
    }
    if (ch < '0' || ch > '9') {
      return std::nullopt;
    }
    any_digit = true;
    val = val * 10u + static_cast<uint64_t>(ch - '0');
    if (val > 0xFFFF'FFFFu) {
      return std::nullopt;
    }
  }
  if (!any_digit) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(val);
}

const ElaboratedSignal* LookupParentSignal(
    std::string_view name,
    const std::unordered_map<std::string_view, const ElaboratedSignal*>& parent_sigs,
    std::string_view gen_prefix) {
  if (!gen_prefix.empty()) {
    std::string scoped;
    scoped.reserve(gen_prefix.size() + 1u + name.size());
    scoped.append(gen_prefix);
    scoped.push_back('.');
    scoped.append(name);
    if (const auto sit = parent_sigs.find(scoped); sit != parent_sigs.end()) {
      return sit->second;
    }
  }
  if (const auto sit = parent_sigs.find(name); sit != parent_sigs.end()) {
    return sit->second;
  }
  return nullptr;
}

struct PortExprPackedShape {
  uint32_t width = 0;
  uint32_t packed_elem_width = 0;
  std::vector<std::pair<int32_t, int32_t>> packed_dims;
  const std::vector<ResolvedStructField>* struct_fields = nullptr;
  size_t unpacked_rank = 0;
  bool checkable_integral = false;
};

std::optional<PortExprPackedShape> InferPortConnPackedShape(
    const Expr* e, const std::unordered_map<std::string_view, const ElaboratedSignal*>& parent_sigs,
    std::string_view gen_prefix) {
  if (e == nullptr) {
    return std::nullopt;
  }
  if (const auto* id = BareIdentOf(e); id != nullptr) {
    const ElaboratedSignal* sig = LookupParentSignal(id->name, parent_sigs, gen_prefix);
    if (sig == nullptr) {
      return std::nullopt;
    }
    PortExprPackedShape sh;
    sh.width = sig->type.width;
    sh.packed_elem_width = sig->type.packed_elem_width;
    sh.packed_dims = sig->type.packed_dims;
    sh.struct_fields = &sig->type.struct_fields;
    sh.unpacked_rank = sig->unpacked_dims.size();
    ElaboratedSignal elem_sig = *sig;
    elem_sig.unpacked_dims.clear();
    sh.checkable_integral = IsCheckableIntegralSignal(elem_sig);
    return sh;
  }
  if (const auto* mem = std::get_if<MemberExpr>(&e->node); mem != nullptr) {
    auto base = InferPortConnPackedShape(mem->base.get(), parent_sigs, gen_prefix);
    if (!base.has_value() || base->unpacked_rank > 0u || base->packed_elem_width > 0u ||
        base->struct_fields == nullptr) {
      return std::nullopt;
    }
    for (const ResolvedStructField& sf : *base->struct_fields) {
      if (sf.name == mem->member) {
        PortExprPackedShape sh;
        sh.width = sf.width;
        sh.packed_elem_width = sf.packed_elem_width;
        sh.packed_dims = sf.packed_dims;
        sh.struct_fields = &sf.sub_fields;
        sh.unpacked_rank = sf.unpacked_dims.size();
        sh.checkable_integral =
            sf.is_packed && sf.width > 0u && !sf.is_real && !sf.is_string && !sf.is_void;
        return sh;
      }
    }
    return std::nullopt;
  }
  if (const auto* ix = std::get_if<IndexExpr>(&e->node); ix != nullptr) {
    auto base = InferPortConnPackedShape(ix->base.get(), parent_sigs, gen_prefix);
    if (!base.has_value()) {
      return std::nullopt;
    }
    if (base->unpacked_rank > 0u) {
      --base->unpacked_rank;
      return base;
    }
    if (!base->checkable_integral) {
      return std::nullopt;
    }
    const uint32_t elem_w = base->packed_elem_width > 0u ? base->packed_elem_width : 1u;
    const bool had_packed_dims = !base->packed_dims.empty();
    base->width = elem_w;
    if (had_packed_dims) {
      base->packed_dims.erase(base->packed_dims.begin());
    } else {
      base->struct_fields = nullptr;
    }
    if (!base->packed_dims.empty()) {
      const auto [n_msb, n_lsb] = base->packed_dims.front();
      const int64_t hi64 = std::max(n_msb, n_lsb);
      const int64_t lo64 = std::min(n_msb, n_lsb);
      const uint64_t span64 = static_cast<uint64_t>(hi64 - lo64) + 1u;
      const bool has_fields = base->struct_fields != nullptr && !base->struct_fields->empty();
      const bool still_multi = base->packed_dims.size() > 1u || has_fields || elem_w > span64;
      base->packed_elem_width =
          still_multi ? std::max<uint32_t>(1u, static_cast<uint32_t>(elem_w / span64)) : 0u;
    } else {
      base->packed_elem_width = 0u;
    }
    return base;
  }
  if (const auto* sl = std::get_if<SliceExpr>(&e->node); sl != nullptr) {
    auto base = InferPortConnPackedShape(sl->base.get(), parent_sigs, gen_prefix);
    if (!base.has_value() || base->unpacked_rank > 0u || !base->checkable_integral) {
      return std::nullopt;
    }
    std::optional<uint64_t> elem_cnt;
    if (sl->kind == SliceKind::kIndexedPlus || sl->kind == SliceKind::kIndexedMinus) {
      if (sl->rhs != nullptr) {
        if (const auto* rlit = std::get_if<IntLiteralExpr>(&sl->rhs->node); rlit != nullptr) {
          const auto cnt = ParsePlainDecimalU32(rlit->raw);
          if (cnt.has_value() && *cnt > 0u) {
            elem_cnt = *cnt;
          }
        }
      }
    } else if (sl->lhs != nullptr && sl->rhs != nullptr) {
      const auto* llit = std::get_if<IntLiteralExpr>(&sl->lhs->node);
      const auto* rlit = std::get_if<IntLiteralExpr>(&sl->rhs->node);
      if (llit != nullptr && rlit != nullptr) {
        const auto hi = ParsePlainDecimalU32(llit->raw);
        const auto lo = ParsePlainDecimalU32(rlit->raw);
        if (hi.has_value() && lo.has_value()) {
          const uint64_t hi64 = std::max(*hi, *lo);
          const uint64_t lo64 = std::min(*hi, *lo);
          elem_cnt = (hi64 - lo64) + 1u;
        }
      }
    }
    if (!elem_cnt.has_value()) {
      return std::nullopt;
    }
    const uint64_t elem_w = base->packed_elem_width > 0u ? base->packed_elem_width : 1u;
    if (*elem_cnt > 0xFFFF'FFFFu / elem_w) {
      return std::nullopt;
    }
    const uint64_t total_w = (*elem_cnt) * elem_w;
    if (total_w == 0u || total_w > 0xFFFF'FFFFu) {
      return std::nullopt;
    }
    base->width = static_cast<uint32_t>(total_w);
    if (!base->packed_dims.empty()) {
      base->packed_dims.front() = {static_cast<int32_t>(*elem_cnt - 1u), 0};
    } else {
      base->struct_fields = nullptr;
    }
    base->packed_elem_width = (elem_w > 1u) ? static_cast<uint32_t>(elem_w) : 0u;
    return base;
  }
  return std::nullopt;
}

std::optional<uint32_t> InferPortConnExprWidth(
    const Expr* e, const std::unordered_map<std::string_view, const ElaboratedSignal*>& parent_sigs,
    std::string_view gen_prefix) {
  if (e == nullptr) {
    return std::nullopt;
  }
  if (const auto* id = BareIdentOf(e); id != nullptr) {
    const ElaboratedSignal* sig = LookupParentSignal(id->name, parent_sigs, gen_prefix);
    if (sig != nullptr && IsCheckableIntegralSignal(*sig)) {
      return sig->type.width;
    }
    return std::nullopt;
  }
  if (const auto* lit = std::get_if<IntLiteralExpr>(&e->node); lit != nullptr) {
    // Only multi-bit explicitly sized literals (e.g. `8'hFF`, `4'b0`) are flagged; unsized
    // literals (`'0`, `'1`, `0`, `1`) and 1-bit scalar tie-offs (`1'b0`, `1'b1`) size implicitly.
    const size_t tick = lit->raw.find('\'');
    if (tick == std::string::npos || tick == 0u) {
      return std::nullopt;
    }
    const auto w = ParsePlainDecimalU32(std::string_view(lit->raw).substr(0, tick));
    if (w.has_value() && *w > 1u) {
      return w;
    }
    return std::nullopt;
  }
  if (const auto* sl = std::get_if<SliceExpr>(&e->node); sl != nullptr) {
    if (const auto sh = InferPortConnPackedShape(e, parent_sigs, gen_prefix);
        sh.has_value() && sh->unpacked_rank == 0u && sh->checkable_integral) {
      return sh->width;
    }
    // If the base resolved to a known signal/select (e.g. an unpacked array or non-checkable
    // signal), avoid guessing a 1-bit element width and emitting a false [W3507].
    if (const auto base_sh = InferPortConnPackedShape(sl->base.get(), parent_sigs, gen_prefix);
        base_sh.has_value()) {
      return std::nullopt;
    }
    // Fallback for indexed part-select on arbitrary non-signal expressions (e.g. `(a + b)[0 +:
    // 8]`).
    if (sl->kind == SliceKind::kIndexedPlus || sl->kind == SliceKind::kIndexedMinus) {
      if (sl->rhs != nullptr) {
        if (const auto* rlit = std::get_if<IntLiteralExpr>(&sl->rhs->node); rlit != nullptr) {
          const auto w = ParsePlainDecimalU32(rlit->raw);
          if (w.has_value() && *w > 0u) {
            return w;
          }
        }
      }
    }
    return std::nullopt;
  }
  if (const auto* ix = std::get_if<IndexExpr>(&e->node); ix != nullptr) {
    if (const auto sh = InferPortConnPackedShape(e, parent_sigs, gen_prefix);
        sh.has_value() && sh->unpacked_rank == 0u && sh->checkable_integral) {
      return sh->width;
    }
    return std::nullopt;
  }
  if (const auto* cat = std::get_if<ConcatExpr>(&e->node);
      cat != nullptr && !cat->elements.empty()) {
    uint64_t total = 0;
    for (const ExprPtr& el : cat->elements) {
      const auto ew = InferPortConnExprWidth(el.get(), parent_sigs, gen_prefix);
      if (!ew.has_value()) {
        return std::nullopt;
      }
      total += *ew;
      if (total > 0xFFFF'FFFFu) {
        return std::nullopt;
      }
    }
    return static_cast<uint32_t>(total);
  }
  return std::nullopt;
}

void CheckChildPortWidthMismatches(
    const ElaboratedInstance& parent, const ElaboratedInstance& child,
    const std::unordered_map<std::string_view, const ElaboratedSignal*>& parent_sigs,
    const EmitConformanceWarningFn& emit_warning,
    std::unordered_set<std::string>& reported_port_warns) {
  if (!emit_warning || child.inst_ast == nullptr || child.decl == nullptr ||
      child.decl->is_primitive || child.is_interface || child.is_checker ||
      child.array_elem_index.has_value()) {
    return;
  }
  std::unordered_map<std::string_view, const ElaboratedSignal*> child_ports;
  child_ports.reserve(child.Ports().size());
  for (const ElaboratedSignal& p : child.Ports()) {
    child_ports.emplace(p.name, &p);
  }
  const std::string_view gen_prefix =
      (child.gen_ctx != nullptr) ? std::string_view(child.gen_ctx->prefix) : std::string_view{};
  size_t pos_idx = 0;
  for (const NamedConn& nc : child.inst_ast->port_conns) {
    if (nc.is_wildcard) {
      continue;
    }
    const ElaboratedSignal* port = nullptr;
    if (!nc.port_name.empty()) {
      if (const auto pit = child_ports.find(nc.port_name); pit != child_ports.end()) {
        port = pit->second;
      }
    } else {
      if (pos_idx < child.Ports().size()) {
        port = &child.Ports()[pos_idx];
      }
      ++pos_idx;
    }
    if (nc.is_unconnected || nc.expr == nullptr || port == nullptr ||
        !IsCheckableIntegralSignal(*port)) {
      continue;
    }
    const std::optional<uint32_t> actual_w =
        InferPortConnExprWidth(nc.expr.get(), parent_sigs, gen_prefix);
    if (!actual_w.has_value() || *actual_w == port->type.width) {
      continue;
    }
    const SourceLoc wloc = nc.expr->loc.IsKnown() ? nc.expr->loc : child.inst_ast->loc;
    const std::string warn_key =
        sv::Format("{}:{}:{}:{}:{}:{}:{}", parent.module_name, child.inst_name, port->name,
                   port->type.width, *actual_w, wloc.file, wloc.line);
    if (!reported_port_warns.insert(warn_key).second) {
      continue;
    }
    emit_warning(
        DiagnosticCode::kWarnPortWidthMismatch,
        sv::Format("port '{}' of instance '{}' ({}) has width {}, but connected expression has "
                   "width {} (IEEE 1800-2023 §23.3.3.2)",
                   port->name, child.inst_name, child.module_name, port->type.width, *actual_w),
        wloc, static_cast<uint32_t>(port->name.size()));
  }
}

void CheckShadowedStmtDecls(const Stmt* s, const std::unordered_set<std::string>& mod_sig_names,
                            std::string_view module_name,
                            const EmitConformanceWarningFn& emit_warning) {
  if (s == nullptr || !emit_warning) {
    return;
  }
  auto check_var = [&](const VarDecl& lv) {
    if (!lv.name.empty() && mod_sig_names.contains(lv.name)) {
      emit_warning(
          DiagnosticCode::kWarnShadowedDecl,
          sv::Format("local variable '{}' shadows module-level declaration of the same name in "
                     "'{}' (IEEE 1800-2023 §23.9)",
                     lv.name, module_name),
          lv.loc, static_cast<uint32_t>(lv.name.size()));
    }
  };
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockStmt>) {
          for (const VarDecl& lv : node.local_vars) {
            check_var(lv);
          }
          for (const StmtPtr& sub : node.stmts) {
            CheckShadowedStmtDecls(sub.get(), mod_sig_names, module_name, emit_warning);
          }
        } else if constexpr (std::is_same_v<T, ForkStmt>) {
          for (const VarDecl& lv : node.locals) {
            check_var(lv);
          }
          for (const StmtPtr& br : node.branches) {
            CheckShadowedStmtDecls(br.get(), mod_sig_names, module_name, emit_warning);
          }
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          CheckShadowedStmtDecls(node.then_branch.get(), mod_sig_names, module_name, emit_warning);
          CheckShadowedStmtDecls(node.else_branch.get(), mod_sig_names, module_name, emit_warning);
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          for (const CaseItem& ci : node.items) {
            CheckShadowedStmtDecls(ci.body.get(), mod_sig_names, module_name, emit_warning);
          }
        } else if constexpr (std::is_same_v<T, ForStmt>) {
          for (const VarDecl& iv : node.init_vars) {
            check_var(iv);
          }
          CheckShadowedStmtDecls(node.body.get(), mod_sig_names, module_name, emit_warning);
        } else if constexpr (std::is_same_v<T, ForeachStmt> || std::is_same_v<T, WhileStmt> ||
                             std::is_same_v<T, RepeatStmt> || std::is_same_v<T, ForeverStmt> ||
                             std::is_same_v<T, DelayStmt> || std::is_same_v<T, EventCtrlStmt> ||
                             std::is_same_v<T, WaitStmt> || std::is_same_v<T, CycleDelayStmt>) {
          CheckShadowedStmtDecls(node.body.get(), mod_sig_names, module_name, emit_warning);
        } else if constexpr (std::is_same_v<T, ImmediateAssertStmt> ||
                             std::is_same_v<T, WaitOrderStmt> || std::is_same_v<T, ExpectStmt>) {
          CheckShadowedStmtDecls(node.pass_stmt.get(), mod_sig_names, module_name, emit_warning);
          CheckShadowedStmtDecls(node.fail_stmt.get(), mod_sig_names, module_name, emit_warning);
        }
      },
      s->node);
}

Status ValidateDefaultNettypeNoneInstance(const ElaboratedInstance& inst,
                                          const EmitConformanceCodedErrorFn& emit_coded) {
  if (inst.is_interface || inst.is_program || inst.is_checker ||
      (inst.decl != nullptr && (inst.decl->is_primitive || inst.decl->is_extern))) {
    return OkStatus();
  }
  std::unordered_set<std::string_view> declared;
  declared.reserve(inst.Ports().size() + inst.Signals().size() + inst.Params().size() +
                   inst.EnumConstants().size() + inst.children.size() + 16u);
  for (const ElaboratedSignal& p : inst.Ports()) {
    declared.insert(p.name);
  }
  for (const ElaboratedSignal& s : inst.Signals()) {
    declared.insert(s.name);
    if (const size_t dot = s.name.rfind('.'); dot != std::string::npos) {
      declared.insert(std::string_view(s.name).substr(dot + 1u));
    }
  }
  for (const auto& [k, _] : inst.Params()) {
    declared.insert(k);
  }
  for (const auto& [k, _] : inst.ArrayParams()) {
    declared.insert(k);
  }
  for (const auto& [k, _] : inst.AggregateParams()) {
    declared.insert(k);
  }
  for (const auto& [k, _] : inst.EnumConstants()) {
    declared.insert(k);
  }
  for (const SubprogramDecl* sub : inst.Subprograms()) {
    if (sub != nullptr) {
      declared.insert(sub->name);
    }
  }
  for (const ClockingDecl* cb : inst.Clockings()) {
    if (cb != nullptr && !cb->name.empty()) {
      declared.insert(cb->name);
    }
  }
  for (const ElaboratedInstance& ch : inst.children) {
    declared.insert(ch.inst_name);
    if (const size_t br = ch.inst_name.find('['); br != std::string::npos) {
      declared.insert(std::string_view(ch.inst_name).substr(0, br));
    }
    if (const size_t dot = ch.inst_name.rfind('.'); dot != std::string::npos) {
      declared.insert(std::string_view(ch.inst_name).substr(dot + 1u));
    }
  }
  if (inst.decl != nullptr) {
    for (const ModuleItem& item : inst.decl->items) {
      if (const auto* gv = std::get_if<GenvarDecl>(&item.node); gv != nullptr) {
        for (const std::string& gname : gv->names) {
          declared.insert(gname);
        }
      }
    }
  }

  auto is_known = [&](std::string_view name, const GenerateContext* gctx) -> bool {
    if (declared.contains(name)) {
      return true;
    }
    const std::string key(name);
    if (inst.FindParam(key) != nullptr || inst.FindArrayParam(key) != nullptr ||
        inst.FindAggregateParam(key) != nullptr || inst.FindEnumConstant(key) != nullptr) {
      return true;
    }
    if (gctx != nullptr) {
      if (gctx->params.contains(key) || gctx->array_params.contains(key) ||
          gctx->aggregate_params.contains(key)) {
        return true;
      }
    }
    return false;
  };

  auto check_net_expr = [&](const Expr* e, const GenerateContext* gctx, SourceLoc fallback_loc,
                            auto& self) -> Status {
    if (e == nullptr) {
      return OkStatus();
    }
    return std::visit(
        [&](const auto& node) -> Status {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, IdentExpr>) {
            if (node.package_scope.empty() && node.scope_chain.empty() && !node.name.empty() &&
                node.name[0] != '$' && !is_known(node.name, gctx)) {
              return emit_coded(
                  DiagnosticCode::kElabDefaultNettypeNone,
                  sv::Format("implicit net '{}' is not allowed when `default_nettype is 'none' "
                             "(IEEE 1800-2023 §22.8)",
                             node.name),
                  e->loc.IsKnown() ? e->loc : fallback_loc);
            }
          } else if constexpr (std::is_same_v<T, IndexExpr>) {
            return self(node.base.get(), gctx, fallback_loc, self);
          } else if constexpr (std::is_same_v<T, SliceExpr>) {
            return self(node.base.get(), gctx, fallback_loc, self);
          } else if constexpr (std::is_same_v<T, MemberExpr>) {
            return self(node.base.get(), gctx, fallback_loc, self);
          } else if constexpr (std::is_same_v<T, ConcatExpr>) {
            for (const ExprPtr& el : node.elements) {
              SV_RETURN_IF_ERROR(self(el.get(), gctx, fallback_loc, self));
            }
          } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
            for (const ExprPtr& el : node.elements) {
              SV_RETURN_IF_ERROR(self(el.get(), gctx, fallback_loc, self));
            }
          }
          return OkStatus();
        },
        e->node);
  };

  for (size_t i = 0; i < inst.Assigns().size(); ++i) {
    const ContinuousAssignDecl* ca = inst.Assigns()[i];
    if (ca == nullptr) {
      continue;
    }
    const GenerateContext* gctx =
        (i < inst.AssignGenCtxs().size()) ? inst.AssignGenCtxs()[i].get() : nullptr;
    SV_RETURN_IF_ERROR(check_net_expr(ca->lhs.get(), gctx, ca->loc, check_net_expr));
  }
  for (size_t i = 0; i < inst.Aliases().size(); ++i) {
    const AliasDecl* al = inst.Aliases()[i];
    if (al == nullptr) {
      continue;
    }
    const GenerateContext* gctx =
        (i < inst.AliasGenCtxs().size()) ? inst.AliasGenCtxs()[i].get() : nullptr;
    for (const ExprPtr& net : al->nets) {
      SV_RETURN_IF_ERROR(check_net_expr(net.get(), gctx, al->loc, check_net_expr));
    }
  }
  for (size_t i = 0; i < inst.Gates().size(); ++i) {
    const GateInstDecl* g = inst.Gates()[i];
    if (g == nullptr) {
      continue;
    }
    const GenerateContext* gctx =
        (i < inst.GateGenCtxs().size()) ? inst.GateGenCtxs()[i].get() : nullptr;
    for (const ExprPtr& term : g->terminals) {
      SV_RETURN_IF_ERROR(check_net_expr(term.get(), gctx, g->loc, check_net_expr));
    }
  }
  for (const ElaboratedInstance& child : inst.children) {
    if (child.inst_ast == nullptr) {
      continue;
    }
    const GenerateContext* gctx = child.gen_ctx.get();
    for (const NamedConn& nc : child.inst_ast->port_conns) {
      if (nc.is_wildcard || nc.is_unconnected) {
        continue;
      }
      if (nc.expr != nullptr) {
        SV_RETURN_IF_ERROR(
            check_net_expr(nc.expr.get(), gctx, child.inst_ast->loc, check_net_expr));
      } else if (!nc.port_name.empty() && !is_known(nc.port_name, gctx)) {
        SV_RETURN_IF_ERROR(emit_coded(
            DiagnosticCode::kElabDefaultNettypeNone,
            sv::Format("implicit net '{}' in port connection is not allowed when `default_nettype "
                       "is 'none' (IEEE 1800-2023 §22.8)",
                       nc.port_name),
            child.inst_ast->loc));
      }
    }
  }
  return OkStatus();
}

struct CheckedChildPortKey {
  const CanonicalInstanceBody* parent_body = nullptr;
  size_t child_idx = 0;
  const CanonicalInstanceBody* child_body = nullptr;

  bool operator==(const CheckedChildPortKey&) const noexcept = default;
};

struct CheckedChildPortKeyHash {
  size_t operator()(const CheckedChildPortKey& k) const noexcept {
    size_t h = std::hash<const void*>{}(k.parent_body);
    h ^= std::hash<size_t>{}(k.child_idx) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    h ^= std::hash<const void*>{}(k.child_body) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
  }
};

using CheckedChildPortSet = std::unordered_set<CheckedChildPortKey, CheckedChildPortKeyHash>;

Status ValidateInstanceConformanceSemanticsRec(
    const ElaboratedInstance& inst, const EmitConformanceErrorFn& emit_error,
    const EmitConformanceWarningFn& emit_warning, std::string_view default_nettype,
    const EmitConformanceCodedErrorFn& emit_coded,
    std::unordered_set<const CanonicalInstanceBody*>& validated_bodies,
    std::unordered_set<std::string>& reported_port_warns,
    CheckedChildPortSet& checked_child_port_widths) {
  const CanonicalInstanceBody* body_ptr = inst.canonical_body.get();
  const bool same_children =
      (body_ptr != nullptr && inst.children.size() == body_ptr->child_specs.size());

  std::unordered_map<std::string_view, const ElaboratedSignal*> parent_sigs;
  bool parent_sigs_built = false;
  auto ensure_parent_sigs =
      [&]() -> const std::unordered_map<std::string_view, const ElaboratedSignal*>& {
    if (!parent_sigs_built) {
      parent_sigs_built = true;
      parent_sigs.reserve(inst.Ports().size() + inst.Signals().size());
      for (const ElaboratedSignal& p : inst.Ports()) {
        parent_sigs.insert_or_assign(p.name, &p);
      }
      for (const ElaboratedSignal& s : inst.Signals()) {
        parent_sigs.insert_or_assign(s.name, &s);
      }
    }
    return parent_sigs;
  };

  auto check_child_port_widths = [&](size_t child_idx, const ElaboratedInstance& child) {
    if (!emit_warning || child.inst_ast == nullptr || child.decl == nullptr ||
        child.decl->is_primitive || child.is_interface || child.is_checker ||
        child.array_elem_index.has_value()) {
      return;
    }
    const CanonicalInstanceBody* child_body_ptr = child.canonical_body.get();
    const bool can_cache = same_children && body_ptr != nullptr && child_body_ptr != nullptr &&
                           !child.is_bind &&
                           child.inst_ast == body_ptr->child_specs[child_idx].inst_ast &&
                           child.inst_name == body_ptr->child_specs[child_idx].inst_name;
    if (can_cache) {
      const CheckedChildPortKey key{
          .parent_body = body_ptr,
          .child_idx = child_idx,
          .child_body = child_body_ptr,
      };
      if (!checked_child_port_widths.insert(key).second) {
        return;
      }
    }
    CheckChildPortWidthMismatches(inst, child, ensure_parent_sigs(), emit_warning,
                                  reported_port_warns);
  };

  if (same_children && validated_bodies.contains(body_ptr)) {
    for (size_t ci = 0; ci < inst.children.size(); ++ci) {
      const ElaboratedInstance& child = inst.children[ci];
      check_child_port_widths(ci, child);
      SV_RETURN_IF_ERROR(ValidateInstanceConformanceSemanticsRec(
          child, emit_error, emit_warning, default_nettype, emit_coded, validated_bodies,
          reported_port_warns, checked_child_port_widths));
    }
    return OkStatus();
  }

  bool emitted_local = false;
  const EmitConformanceErrorFn tracked_emit = [&](std::string msg, SourceLoc loc) -> Status {
    emitted_local = true;
    return emit_error(std::move(msg), loc);
  };

  if (default_nettype == "none") {
    const EmitConformanceCodedErrorFn tracked_coded = [&](DiagnosticCode code, std::string msg,
                                                          SourceLoc loc) -> Status {
      emitted_local = true;
      return emit_coded(code, std::move(msg), loc);
    };
    SV_RETURN_IF_ERROR(ValidateDefaultNettypeNoneInstance(inst, tracked_coded));
  }

  // Map signal/port name -> optional user-defined nettype name (`std::nullopt` for built-in nets).
  std::unordered_map<std::string, std::optional<std::string>> sig_nettypes;
  auto record_sig = [&](const ElaboratedSignal& s) {
    if (s.type.is_user_nettype) {
      std::string nt_name =
          !s.type.user_nettype_name.empty() ? s.type.user_nettype_name : s.type.type_name;
      sig_nettypes.insert_or_assign(s.name, std::move(nt_name));
    } else {
      sig_nettypes.insert_or_assign(s.name, std::nullopt);
    }
  };
  for (const ElaboratedSignal& p : inst.Ports()) {
    record_sig(p);
  }
  for (const ElaboratedSignal& s : inst.Signals()) {
    record_sig(s);
  }

  // Clause 28: Gate and bidirectional switch user-defined nettype checks.
  for (const GateInstDecl* g : inst.Gates()) {
    if (g == nullptr) {
      continue;
    }
    const std::string_view gw = GateKindName(*g);
    const bool is_bidi = (gw == "tran" || gw == "tranif0" || gw == "tranif1");
    if (is_bidi) {
      if (g->terminals.size() >= 2u) {
        const IdentExpr* id0 = BareIdentOf(g->terminals[0].get());
        const IdentExpr* id1 = BareIdentOf(g->terminals[1].get());
        if (id0 != nullptr && id1 != nullptr) {
          const auto it0 = sig_nettypes.find(id0->name);
          const auto it1 = sig_nettypes.find(id1->name);
          if (it0 != sig_nettypes.end() && it1 != sig_nettypes.end() &&
              it0->second != it1->second) {
            SV_RETURN_IF_ERROR(tracked_emit(
                sv::Format("bidirectional switch '{}' terminals must have matching nettypes", gw),
                g->loc));
          }
        }
      }
    } else {
      for (const ExprPtr& term : g->terminals) {
        const IdentExpr* id = BareIdentOf(term.get());
        if (id == nullptr) {
          continue;
        }
        if (const auto it = sig_nettypes.find(id->name); it != sig_nettypes.end()) {
          if (const std::optional<std::string>& udnt = it->second; udnt.has_value()) {
            SV_RETURN_IF_ERROR(tracked_emit(
                sv::Format("gate '{}' terminal cannot connect to user-defined nettype '{}'", gw,
                           *udnt),
                term->loc));
          }
        }
      }
    }
  }

  // Clause 29: User-Defined Primitive (UDP) terminal UDNT check.
  for (size_t ci = 0; ci < inst.children.size(); ++ci) {
    const ElaboratedInstance& child = inst.children[ci];
    if (child.decl != nullptr && child.decl->is_primitive && child.inst_ast != nullptr) {
      for (const NamedConn& nc : child.inst_ast->port_conns) {
        const IdentExpr* id = BareIdentOf(nc.expr.get());
        if (id == nullptr) {
          continue;
        }
        if (const auto it = sig_nettypes.find(id->name); it != sig_nettypes.end()) {
          if (const std::optional<std::string>& udnt = it->second; udnt.has_value()) {
            SV_RETURN_IF_ERROR(tracked_emit(
                sv::Format("UDP '{}' terminal cannot connect to user-defined nettype '{}'",
                           child.module_name, *udnt),
                nc.expr->loc));
          }
        }
      }
    }
    check_child_port_widths(ci, child);
    SV_RETURN_IF_ERROR(ValidateInstanceConformanceSemanticsRec(
        child, emit_error, emit_warning, default_nettype, emit_coded, validated_bodies,
        reported_port_warns, checked_child_port_widths));
  }

  // IEEE 1800-2023 §23.9: Warn when a procedural local variable shadows a module-level signal/port.
  if (emit_warning && !inst.Processes().empty()) {
    std::unordered_set<std::string> mod_sig_names;
    mod_sig_names.reserve(inst.Ports().size() + inst.Signals().size());
    for (const ElaboratedSignal& p : inst.Ports()) {
      mod_sig_names.insert(p.name);
    }
    for (const ElaboratedSignal& s : inst.Signals()) {
      if (s.gen_ctx == nullptr) {
        mod_sig_names.insert(s.name);
      }
    }
    for (const ProcessDecl* proc : inst.Processes()) {
      if (proc != nullptr) {
        CheckShadowedStmtDecls(proc->body.get(), mod_sig_names, inst.module_name, emit_warning);
      }
    }
  }

  // Sensitivity-list undeclared identifier check & IEEE 1800-2023 §6.5 variable driver checks.
  {
    std::unordered_set<std::string> known_names;
    std::unordered_set<std::string> var_names;
    for (const ElaboratedSignal& p : inst.Ports()) {
      known_names.insert(p.name);
      if (p.type.net_kind == NetKind::kNone && !p.type.is_user_nettype &&
          p.port_dir != PortDir::kInout) {
        var_names.insert(p.name);
      }
    }
    for (const ElaboratedSignal& s : inst.Signals()) {
      known_names.insert(s.name);
      if (s.type.net_kind == NetKind::kNone && !s.type.is_user_nettype) {
        var_names.insert(s.name);
      }
    }
    for (const auto& [pname, _] : inst.Params()) {
      known_names.insert(pname);
    }
    for (const auto& [pname, _] : inst.ArrayParams()) {
      known_names.insert(pname);
    }
    for (const auto& [ename, _] : inst.EnumConstants()) {
      known_names.insert(ename);
    }
    for (const ClockingDecl* cb : inst.Clockings()) {
      if (cb != nullptr && !cb->name.empty()) {
        known_names.insert(cb->name);
      }
    }
    for (const ElaboratedInstance& ch : inst.children) {
      known_names.insert(ch.inst_name);
    }
    bool has_wildcard_import = false;
    if (inst.decl != nullptr) {
      for (const ModuleItem& it : inst.decl->items) {
        if (const auto* imp = std::get_if<ImportDecl>(&it.node); imp != nullptr) {
          if (imp->symbol_name == "*") {
            has_wildcard_import = true;
          } else if (!imp->symbol_name.empty()) {
            known_names.insert(imp->symbol_name);
          }
        } else if (const auto* gv = std::get_if<GenvarDecl>(&it.node); gv != nullptr) {
          for (const std::string& nm : gv->names) {
            known_names.insert(nm);
          }
        }
      }
    }

    // 1. Check undeclared bare identifiers in sensitivity lists `@(posedge clkk)`.
    if (!has_wildcard_import) {
      for (size_t pi = 0; pi < inst.Processes().size(); ++pi) {
        const ProcessDecl* proc = inst.Processes()[pi];
        if (proc == nullptr || proc->body == nullptr) {
          continue;
        }
        const auto* ec = std::get_if<EventCtrlStmt>(&proc->body->node);
        if (ec == nullptr || ec->control.is_star) {
          continue;
        }
        const GenerateContext* gctx =
            (pi < inst.ProcessGenCtxs().size()) ? inst.ProcessGenCtxs()[pi].get() : nullptr;
        for (const EventTerm& term : ec->control.terms) {
          const Expr* base = StripSelectBase(term.expr.get());
          const IdentExpr* id = BareIdentOf(base);
          if (id == nullptr || id->name.empty() || id->name[0] == '$') {
            continue;
          }
          if (known_names.contains(id->name) || inst.FindParam(id->name) != nullptr ||
              inst.FindArrayParam(id->name) != nullptr ||
              inst.FindEnumConstant(id->name) != nullptr) {
            continue;
          }
          if (gctx != nullptr &&
              (gctx->params.contains(id->name) ||
               (!gctx->prefix.empty() && known_names.contains(gctx->prefix + "." + id->name)))) {
            continue;
          }
          SV_RETURN_IF_ERROR(
              tracked_emit(sv::Format("undeclared identifier '{}' in sensitivity list", id->name),
                           base != nullptr ? base->loc : proc->loc));
        }
      }
    }

    // 2. IEEE 1800-2023 §6.5: a variable cannot have multiple whole continuous assignments
    //    nor mix continuous and procedural assignments on overlapping bits.
    std::unordered_map<std::string, uint32_t> whole_cont_drivers;
    std::unordered_set<std::string> whole_cont_driven;
    std::unordered_set<std::string> any_cont_driven;
    for (const ContinuousAssignDecl* ca : inst.Assigns()) {
      if (ca == nullptr || ca->lhs == nullptr) {
        continue;
      }
      if (const IdentExpr* bare = BareIdentOf(ca->lhs.get());
          bare != nullptr && var_names.contains(bare->name)) {
        const uint32_t cnt = ++whole_cont_drivers[bare->name];
        if (cnt == 2u) {
          SV_RETURN_IF_ERROR(tracked_emit(
              sv::Format("cannot have multiple continuous assignments to variable '{}' "
                         "(IEEE 1800-2023 §6.5)",
                         bare->name),
              ca->loc));
        }
        whole_cont_driven.insert(bare->name);
        any_cont_driven.insert(bare->name);
      } else if (const IdentExpr* base = BareIdentOf(StripSelectBase(ca->lhs.get()));
                 base != nullptr && var_names.contains(base->name)) {
        any_cont_driven.insert(base->name);
      }
    }

    if (!any_cont_driven.empty()) {
      std::unordered_set<std::string> reported_mixed;
      auto check_proc_writes = [&](const Stmt* s, const std::unordered_set<std::string>& shadowed,
                                   auto& self) -> Status {
        if (s == nullptr) {
          return OkStatus();
        }
        return std::visit(
            [&](const auto& node) -> Status {
              using T = std::decay_t<decltype(node)>;
              if constexpr (std::is_same_v<T, AssignStmt>) {
                const IdentExpr* bare_lhs = BareIdentOf(node.lhs.get());
                const IdentExpr* base =
                    (bare_lhs != nullptr) ? bare_lhs : BareIdentOf(StripSelectBase(node.lhs.get()));
                const bool overlaps =
                    (base != nullptr && !shadowed.contains(base->name)) &&
                    ((bare_lhs != nullptr && any_cont_driven.contains(base->name)) ||
                     whole_cont_driven.contains(base->name));
                if (overlaps && reported_mixed.insert(base->name).second) {
                  SV_RETURN_IF_ERROR(tracked_emit(
                      sv::Format("cannot mix continuous and procedural assignments to variable "
                                 "'{}' (IEEE 1800-2023 §6.5)",
                                 base->name),
                      node.lhs != nullptr ? node.lhs->loc : s->loc));
                }
              } else if constexpr (std::is_same_v<T, BlockStmt>) {
                auto inner = shadowed;
                for (const VarDecl& lv : node.local_vars) {
                  inner.insert(lv.name);
                }
                for (const StmtPtr& sub : node.stmts) {
                  SV_RETURN_IF_ERROR(self(sub.get(), inner, self));
                }
              } else if constexpr (std::is_same_v<T, ForkStmt>) {
                auto inner = shadowed;
                for (const VarDecl& lv : node.locals) {
                  inner.insert(lv.name);
                }
                for (const StmtPtr& br : node.branches) {
                  SV_RETURN_IF_ERROR(self(br.get(), inner, self));
                }
              } else if constexpr (std::is_same_v<T, IfStmt>) {
                SV_RETURN_IF_ERROR(self(node.then_branch.get(), shadowed, self));
                SV_RETURN_IF_ERROR(self(node.else_branch.get(), shadowed, self));
              } else if constexpr (std::is_same_v<T, CaseStmt>) {
                for (const CaseItem& ci : node.items) {
                  SV_RETURN_IF_ERROR(self(ci.body.get(), shadowed, self));
                }
              } else if constexpr (std::is_same_v<T, ForStmt>) {
                auto inner = shadowed;
                for (const VarDecl& iv : node.init_vars) {
                  inner.insert(iv.name);
                }
                SV_RETURN_IF_ERROR(self(node.body.get(), inner, self));
              } else if constexpr (std::is_same_v<T, ForeachStmt>) {
                auto inner = shadowed;
                for (const std::string& lv : node.loop_vars) {
                  if (!lv.empty()) {
                    inner.insert(lv);
                  }
                }
                SV_RETURN_IF_ERROR(self(node.body.get(), inner, self));
              } else if constexpr (std::is_same_v<T, WhileStmt> || std::is_same_v<T, RepeatStmt> ||
                                   std::is_same_v<T, ForeverStmt> || std::is_same_v<T, DelayStmt> ||
                                   std::is_same_v<T, EventCtrlStmt> ||
                                   std::is_same_v<T, WaitStmt> ||
                                   std::is_same_v<T, CycleDelayStmt>) {
                SV_RETURN_IF_ERROR(self(node.body.get(), shadowed, self));
              } else if constexpr (std::is_same_v<T, WaitOrderStmt> ||
                                   std::is_same_v<T, ImmediateAssertStmt> ||
                                   std::is_same_v<T, ExpectStmt>) {
                SV_RETURN_IF_ERROR(self(node.pass_stmt.get(), shadowed, self));
                SV_RETURN_IF_ERROR(self(node.fail_stmt.get(), shadowed, self));
              }
              return OkStatus();
            },
            s->node);
      };
      const std::unordered_set<std::string> empty_shadow;
      for (const ProcessDecl* proc : inst.Processes()) {
        if (proc != nullptr) {
          SV_RETURN_IF_ERROR(check_proc_writes(proc->body.get(), empty_shadow, check_proc_writes));
        }
      }
    }
  }
  if (same_children && !emitted_local) {
    validated_bodies.insert(body_ptr);
  }
  return OkStatus();
}

}  // namespace

Status ValidateInstanceConformanceSemantics(const ElaboratedInstance& inst,
                                            const EmitConformanceErrorFn& emit_error,
                                            const EmitConformanceWarningFn& emit_warning,
                                            std::string_view default_nettype,
                                            const EmitConformanceCodedErrorFn& emit_coded) {
  const EmitConformanceCodedErrorFn coded_fn =
      emit_coded ? emit_coded
                 : EmitConformanceCodedErrorFn(
                       [&](DiagnosticCode /*code*/, std::string msg, SourceLoc loc) -> Status {
                         return emit_error(std::move(msg), loc);
                       });
  std::unordered_set<const CanonicalInstanceBody*> validated_bodies;
  std::unordered_set<std::string> reported_port_warns;
  CheckedChildPortSet checked_child_port_widths;
  return ValidateInstanceConformanceSemanticsRec(inst, emit_error, emit_warning, default_nettype,
                                                 coded_fn, validated_bodies, reported_port_warns,
                                                 checked_child_port_widths);
}

}  // namespace sv::sema::detail
