/// @file
/// @brief Span-stripped BLAKE3 `ReducedInterfaceSummary` extraction.

#include "sv/syntax/interface_summary.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "sv/base/hash.hpp"
#include "sv/base/vfs.hpp"

namespace sv::syntax {

namespace {

constexpr std::string_view kInterfaceSummaryDomain = "sv.syntax.interface_summary.v1";
constexpr std::string_view kModuleInterfaceDomain = "sv.syntax.module_interface.v1";
constexpr std::string_view kPackageInterfaceDomain = "sv.syntax.package_interface.v1";

[[nodiscard]] std::string CanonicalizeIncludedPath(std::string_view raw) {
  if (raw.empty()) {
    return {};
  }
  std::string s =
      sv::NormalizeVfsPath(std::filesystem::path(raw).lexically_normal().generic_string());
  while (s.size() > 2u && s.ends_with("/.")) {
    s.erase(s.size() - 2u);
  }
  if (s.size() > 1u && s.back() == '/') {
    s.pop_back();
  }
  return s;
}

void HashBool(Blake3Hasher& h, bool v) noexcept {
  h.UpdateU8(v ? 1u : 0u);
}

void HashI32(Blake3Hasher& h, int32_t v) noexcept {
  h.UpdateU32(static_cast<uint32_t>(v));
}

void HashStr(Blake3Hasher& h, std::string_view s) noexcept {
  h.UpdateLengthPrefixed(s);
}

void HashExprSignature(Blake3Hasher& h, const Expr* expr) noexcept;
void HashDataTypeSignature(Blake3Hasher& h, const DataType& dt) noexcept;

void HashOverrideSpecifiers(Blake3Hasher& h, const OverrideSpecifiers& ov) noexcept {
  const auto bits = static_cast<uint8_t>((ov.is_initial ? 1u : 0u) | (ov.is_extends ? 2u : 0u) |
                                         (ov.is_final ? 4u : 0u));
  h.UpdateU8(bits);
}

void HashRangeDimSignature(Blake3Hasher& h, const RangeDim& d) noexcept {
  h.UpdateU8(static_cast<uint8_t>(d.kind));
  HashExprSignature(h, d.msb.get());
  HashExprSignature(h, d.lsb.get());
  HashStr(h, d.assoc_key_type);
}

void HashClassParamArgsSignature(Blake3Hasher& h, std::span<const ClassParamArg> args) noexcept {
  h.UpdateU64(static_cast<uint64_t>(args.size()));
  for (const ClassParamArg& arg : args) {
    HashStr(h, arg.param_name);
    HashBool(h, arg.is_type);
    HashBool(h, arg.type_val != nullptr);
    if (arg.type_val != nullptr) {
      HashDataTypeSignature(h, *arg.type_val);
    }
    HashExprSignature(h, arg.expr_val.get());
  }
}

void HashScopeChainSignature(Blake3Hasher& h, std::span<const ScopeSegment> chain) noexcept {
  h.UpdateU64(static_cast<uint64_t>(chain.size()));
  for (const ScopeSegment& seg : chain) {
    HashStr(h, seg.name);
    HashClassParamArgsSignature(h, seg.param_args);
  }
}

void HashEventControlSignature(Blake3Hasher& h, const EventControl& ec) noexcept {
  HashBool(h, ec.is_star);
  h.UpdateU64(static_cast<uint64_t>(ec.terms.size()));
  for (const EventTerm& term : ec.terms) {
    h.UpdateU8(static_cast<uint8_t>(term.edge));
    HashExprSignature(h, term.expr.get());
    HashExprSignature(h, term.iff_expr.get());
  }
}

void HashExprSignature(Blake3Hasher& h, const Expr* expr) noexcept {
  if (expr == nullptr) {
    h.UpdateU8(0u);
    return;
  }
  h.UpdateU8(static_cast<uint8_t>(expr->node.index() + 1u));
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IntLiteralExpr> || std::is_same_v<T, TimeLiteralExpr>) {
          HashStr(h, node.raw);
        } else if constexpr (std::is_same_v<T, RealLiteralExpr>) {
          h.UpdateU64(std::bit_cast<uint64_t>(node.value));
        } else if constexpr (std::is_same_v<T, StringLiteralExpr>) {
          HashStr(h, node.value);
        } else if constexpr (std::is_same_v<T, DollarExpr> || std::is_same_v<T, NullExpr> ||
                             std::is_same_v<T, ThisExpr> || std::is_same_v<T, SuperExpr>) {
          // Discriminator tag already hashed above.
        } else if constexpr (std::is_same_v<T, IdentExpr>) {
          HashStr(h, node.package_scope);
          HashScopeChainSignature(h, node.scope_chain);
          HashStr(h, node.name);
        } else if constexpr (std::is_same_v<T, MemberExpr>) {
          HashExprSignature(h, node.base.get());
          HashStr(h, node.member);
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          HashExprSignature(h, node.base.get());
          HashExprSignature(h, node.index.get());
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          h.UpdateU8(static_cast<uint8_t>(node.kind));
          HashExprSignature(h, node.base.get());
          HashExprSignature(h, node.lhs.get());
          HashExprSignature(h, node.rhs.get());
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          h.UpdateU64(static_cast<uint64_t>(node.elements.size()));
          for (const ExprPtr& el : node.elements) {
            HashExprSignature(h, el.get());
          }
        } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
          HashExprSignature(h, node.count.get());
          h.UpdateU64(static_cast<uint64_t>(node.elements.size()));
          for (const ExprPtr& el : node.elements) {
            HashExprSignature(h, el.get());
          }
        } else if constexpr (std::is_same_v<T, AssignPatternExpr>) {
          HashStr(h, node.target_type);
          HashStr(h, node.package_scope);
          HashScopeChainSignature(h, node.scope_chain);
          HashBool(h, node.target_data_type != nullptr);
          if (node.target_data_type != nullptr) {
            HashDataTypeSignature(h, *node.target_data_type);
          }
          HashExprSignature(h, node.size_expr.get());
          h.UpdateU64(static_cast<uint64_t>(node.items.size()));
          for (const PatternItem& item : node.items) {
            HashBool(h, item.key.has_value());
            if (item.key.has_value()) {
              HashStr(h, *item.key);
            }
            HashExprSignature(h, item.key_expr.get());
            HashBool(h, item.is_replication);
            HashExprSignature(h, item.value.get());
          }
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          h.UpdateU8(static_cast<uint8_t>(node.op));
          HashExprSignature(h, node.operand.get());
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          h.UpdateU8(static_cast<uint8_t>(node.op));
          HashExprSignature(h, node.lhs.get());
          HashExprSignature(h, node.rhs.get());
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          HashExprSignature(h, node.cond.get());
          HashExprSignature(h, node.then_expr.get());
          HashExprSignature(h, node.else_expr.get());
        } else if constexpr (std::is_same_v<T, InsideExpr>) {
          HashExprSignature(h, node.value.get());
          h.UpdateU64(static_cast<uint64_t>(node.ranges.size()));
          for (const InsideRange& r : node.ranges) {
            HashExprSignature(h, r.low.get());
            HashExprSignature(h, r.high.get());
            HashBool(h, r.is_tol_plus_minus);
            HashBool(h, r.is_tol_plus_pct);
          }
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          HashExprSignature(h, node.callee.get());
          h.UpdateU64(static_cast<uint64_t>(node.args.size()));
          for (const ExprPtr& arg : node.args) {
            HashExprSignature(h, arg.get());
          }
          h.UpdateU64(static_cast<uint64_t>(node.arg_names.size()));
          for (const std::string& an : node.arg_names) {
            HashStr(h, an);
          }
          HashBool(h, node.clocking_arg != nullptr);
          if (node.clocking_arg != nullptr) {
            HashEventControlSignature(h, *node.clocking_arg);
          }
          HashBool(h, node.has_array_with);
          if (node.has_array_with) {
            HashStr(h, node.array_with_iter);
            HashExprSignature(h, node.array_with_expr.get());
          }
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          HashStr(h, node.target_type);
          HashStr(h, node.package_scope);
          HashScopeChainSignature(h, node.scope_chain);
          HashBool(h, node.target_data_type != nullptr);
          if (node.target_data_type != nullptr) {
            HashDataTypeSignature(h, *node.target_data_type);
          }
          HashExprSignature(h, node.width_expr.get());
          HashExprSignature(h, node.operand.get());
        } else if constexpr (std::is_same_v<T, NewExpr>) {
          HashExprSignature(h, node.array_size.get());
          h.UpdateU64(static_cast<uint64_t>(node.args.size()));
          for (const ExprPtr& arg : node.args) {
            HashExprSignature(h, arg.get());
          }
          h.UpdateU64(static_cast<uint64_t>(node.arg_names.size()));
          for (const std::string& an : node.arg_names) {
            HashStr(h, an);
          }
          HashStr(h, node.class_scope);
          HashScopeChainSignature(h, node.scope_chain);
          HashBool(h, node.is_shallow_copy);
        } else if constexpr (std::is_same_v<T, TypeArgExpr>) {
          HashBool(h, node.type != nullptr);
          if (node.type != nullptr) {
            HashDataTypeSignature(h, *node.type);
          }
        } else if constexpr (std::is_same_v<T, TypeOpExpr>) {
          HashBool(h, node.data_type != nullptr);
          if (node.data_type != nullptr) {
            HashDataTypeSignature(h, *node.data_type);
          }
          HashExprSignature(h, node.expr.get());
        } else if constexpr (std::is_same_v<T, TaggedExpr>) {
          HashStr(h, node.member);
          HashExprSignature(h, node.value.get());
        } else if constexpr (std::is_same_v<T, MatchesExpr>) {
          HashExprSignature(h, node.expr.get());
          HashStr(h, node.member);
          HashStr(h, node.bind_var);
          h.UpdateU64(static_cast<uint64_t>(node.extra_bind_vars.size()));
          for (const std::string& bv : node.extra_bind_vars) {
            HashStr(h, bv);
          }
          HashExprSignature(h, node.literal_pat.get());
          HashBool(h, node.is_wildcard);
        } else if constexpr (std::is_same_v<T, StreamExpr>) {
          HashBool(h, node.is_left);
          HashBool(h, node.slice_type != nullptr);
          if (node.slice_type != nullptr) {
            HashDataTypeSignature(h, *node.slice_type);
          }
          HashExprSignature(h, node.slice_expr.get());
          h.UpdateU64(static_cast<uint64_t>(node.elements.size()));
          for (const ExprPtr& el : node.elements) {
            HashExprSignature(h, el.get());
          }
        } else if constexpr (std::is_same_v<T, AssignExpr>) {
          HashBool(h, node.compound_op.has_value());
          if (node.compound_op.has_value()) {
            h.UpdateU8(static_cast<uint8_t>(*node.compound_op));
          }
          HashExprSignature(h, node.lhs.get());
          HashExprSignature(h, node.rhs.get());
        }
      },
      expr->node);
}

void HashDataTypeSignature(Blake3Hasher& h, const DataType& dt) noexcept {
  h.UpdateU8(static_cast<uint8_t>(dt.kind));
  h.UpdateU8(static_cast<uint8_t>(dt.net_kind));
  h.UpdateU8(static_cast<uint8_t>(dt.drive_strength.strength0));
  h.UpdateU8(static_cast<uint8_t>(dt.drive_strength.strength1));
  h.UpdateU8(static_cast<uint8_t>(dt.charge_strength));
  const uint32_t flags = (dt.is_packed ? 1u : 0u) | (dt.is_signed ? 2u : 0u) |
                         (dt.explicit_unsigned ? 4u : 0u) | (dt.is_shortreal ? 8u : 0u) |
                         (dt.is_realtime ? 16u : 0u) | (dt.is_vectored ? 32u : 0u) |
                         (dt.is_type_op ? 64u : 0u);
  h.UpdateU32(flags);
  HashStr(h, dt.package_name);
  HashScopeChainSignature(h, dt.scope_segments);
  HashStr(h, dt.type_name);
  HashStr(h, dt.modport_name);
  HashClassParamArgsSignature(h, dt.class_param_args);

  h.UpdateU64(static_cast<uint64_t>(dt.packed_dims.size()));
  for (const RangeDim& d : dt.packed_dims) {
    HashRangeDimSignature(h, d);
  }

  h.UpdateU64(static_cast<uint64_t>(dt.struct_fields.size()));
  for (const StructFieldDecl& f : dt.struct_fields) {
    HashStr(h, f.name);
    h.UpdateU8(static_cast<uint8_t>(f.rand_qual));
    HashBool(h, f.type != nullptr);
    if (f.type != nullptr) {
      HashDataTypeSignature(h, *f.type);
    }
    h.UpdateU64(static_cast<uint64_t>(f.unpacked_dims.size()));
    for (const RangeDim& ud : f.unpacked_dims) {
      HashRangeDimSignature(h, ud);
    }
    HashExprSignature(h, f.default_init.get());
  }

  h.UpdateU64(static_cast<uint64_t>(dt.enum_members.size()));
  for (const EnumMemberDecl& em : dt.enum_members) {
    HashStr(h, em.name);
    HashExprSignature(h, em.value.get());
    HashExprSignature(h, em.range_start.get());
    HashExprSignature(h, em.range_end.get());
  }

  HashBool(h, dt.enum_base != nullptr);
  if (dt.enum_base != nullptr) {
    HashDataTypeSignature(h, *dt.enum_base);
  }
  HashExprSignature(h, dt.type_op_expr.get());
}

void HashParamSignature(Blake3Hasher& h, const ParamDecl& p) noexcept {
  const auto flags = static_cast<uint8_t>(
      (p.is_localparam ? 1u : 0u) | (p.is_type_param ? 2u : 0u) | (p.has_default_type ? 4u : 0u));
  h.UpdateU8(flags);
  h.UpdateU8(static_cast<uint8_t>(p.type_restriction));
  HashDataTypeSignature(h, p.type);
  HashStr(h, p.name);
  h.UpdateU64(static_cast<uint64_t>(p.unpacked_dims.size()));
  for (const RangeDim& ud : p.unpacked_dims) {
    HashRangeDimSignature(h, ud);
  }
  HashExprSignature(h, p.default_value.get());
}

void HashTypedefSignature(Blake3Hasher& h, const TypedefDecl& td) noexcept {
  HashStr(h, td.name);
  HashDataTypeSignature(h, td.type);
  HashBool(h, td.is_nettype);
  HashStr(h, td.nettype_resolve_pkg);
  HashStr(h, td.nettype_resolve_fn);
  h.UpdateU64(static_cast<uint64_t>(td.unpacked_dims.size()));
  for (const RangeDim& ud : td.unpacked_dims) {
    HashRangeDimSignature(h, ud);
  }
}

void HashVarSignature(Blake3Hasher& h, const VarDecl& v) noexcept {
  HashStr(h, v.name);
  HashDataTypeSignature(h, v.type);
  h.UpdateU8(static_cast<uint8_t>(v.rand_qual));
  const auto flags = static_cast<uint8_t>(
      (v.is_static ? 1u : 0u) | (v.is_automatic ? 2u : 0u) | (v.is_const ? 4u : 0u) |
      (v.is_local ? 8u : 0u) | (v.is_protected ? 16u : 0u) | (v.is_localparam ? 32u : 0u));
  h.UpdateU8(flags);
  h.UpdateU64(static_cast<uint64_t>(v.unpacked_dims.size()));
  for (const RangeDim& ud : v.unpacked_dims) {
    HashRangeDimSignature(h, ud);
  }
  HashExprSignature(h, v.init.get());
}

void HashSubprogramArgSignature(Blake3Hasher& h, const SubprogramArg& arg) noexcept {
  h.UpdateU8(static_cast<uint8_t>(arg.dir));
  HashBool(h, arg.is_const);
  HashDataTypeSignature(h, arg.type);
  HashStr(h, arg.name);
  h.UpdateU64(static_cast<uint64_t>(arg.unpacked_dims.size()));
  for (const RangeDim& ud : arg.unpacked_dims) {
    HashRangeDimSignature(h, ud);
  }
  HashExprSignature(h, arg.default_value.get());
}

void HashSubprogramSignature(Blake3Hasher& h, const SubprogramDecl& sub,
                             bool include_func_bodies = false) noexcept;
void HashStmtSignature(Blake3Hasher& h, const Stmt* stmt) noexcept;

void HashStmtSignature(Blake3Hasher& h, const Stmt* stmt) noexcept {
  if (stmt == nullptr) {
    h.UpdateU8(0u);
    return;
  }
  h.UpdateU8(static_cast<uint8_t>(stmt->node.index() + 1u));
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, EmptyStmt> || std::is_same_v<T, BreakStmt> ||
                      std::is_same_v<T, ContinueStmt>) {
          // Discriminator tag already hashed above.
        } else if constexpr (std::is_same_v<T, DisableStmt>) {
          HashStr(h, node.target_block);
        } else if constexpr (std::is_same_v<T, BlockStmt>) {
          HashStr(h, node.label);
          h.UpdateU64(static_cast<uint64_t>(node.local_imports.size()));
          for (const ImportDecl& imp : node.local_imports) {
            HashStr(h, imp.package_name);
            HashStr(h, imp.symbol_name);
          }
          h.UpdateU64(static_cast<uint64_t>(node.local_typedefs.size()));
          for (const auto& td : node.local_typedefs) {
            HashBool(h, td != nullptr);
            if (td != nullptr) {
              HashTypedefSignature(h, *td);
            }
          }
          h.UpdateU64(static_cast<uint64_t>(node.local_vars.size()));
          for (const VarDecl& lv : node.local_vars) {
            HashVarSignature(h, lv);
          }
          h.UpdateU64(static_cast<uint64_t>(node.stmts.size()));
          for (const StmtPtr& s : node.stmts) {
            HashStmtSignature(h, s.get());
          }
        } else if constexpr (std::is_same_v<T, ForkStmt>) {
          HashStr(h, node.label);
          h.UpdateU8(static_cast<uint8_t>(node.join_kind));
          h.UpdateU64(static_cast<uint64_t>(node.local_imports.size()));
          for (const ImportDecl& imp : node.local_imports) {
            HashStr(h, imp.package_name);
            HashStr(h, imp.symbol_name);
          }
          h.UpdateU64(static_cast<uint64_t>(node.locals.size()));
          for (const VarDecl& lv : node.locals) {
            HashVarSignature(h, lv);
          }
          h.UpdateU64(static_cast<uint64_t>(node.branches.size()));
          for (const StmtPtr& b : node.branches) {
            HashStmtSignature(h, b.get());
          }
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
          h.UpdateU8(static_cast<uint8_t>(node.kind));
          HashBool(h, node.compound_op.has_value());
          if (node.compound_op.has_value()) {
            h.UpdateU8(static_cast<uint8_t>(*node.compound_op));
          }
          HashExprSignature(h, node.lhs.get());
          HashExprSignature(h, node.rhs.get());
          HashExprSignature(h, node.intra_delay.get());
          HashExprSignature(h, node.intra_cycle_delay.get());
          HashBool(h, node.intra_ev.has_value());
          if (node.intra_ev.has_value()) {
            HashEventControlSignature(h, *node.intra_ev);
          }
        } else if constexpr (std::is_same_v<T, ForceReleaseStmt>) {
          h.UpdateU8(static_cast<uint8_t>(node.kind));
          HashExprSignature(h, node.lhs.get());
          HashExprSignature(h, node.rhs.get());
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
          HashExprSignature(h, node.expr.get());
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          h.UpdateU8(static_cast<uint8_t>(node.qualifier));
          HashExprSignature(h, node.cond.get());
          HashStmtSignature(h, node.then_branch.get());
          HashStmtSignature(h, node.else_branch.get());
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          h.UpdateU8(static_cast<uint8_t>(node.kind));
          h.UpdateU8(static_cast<uint8_t>(node.qualifier));
          HashExprSignature(h, node.selector.get());
          h.UpdateU64(static_cast<uint64_t>(node.items.size()));
          for (const CaseItem& ci : node.items) {
            HashBool(h, ci.is_default);
            h.UpdateU64(static_cast<uint64_t>(ci.patterns.size()));
            for (const ExprPtr& pat : ci.patterns) {
              HashExprSignature(h, pat.get());
            }
            HashStmtSignature(h, ci.body.get());
          }
        } else if constexpr (std::is_same_v<T, ForStmt>) {
          h.UpdateU64(static_cast<uint64_t>(node.init_vars.size()));
          for (const VarDecl& iv : node.init_vars) {
            HashVarSignature(h, iv);
          }
          h.UpdateU64(static_cast<uint64_t>(node.init_stmts.size()));
          for (const StmtPtr& s : node.init_stmts) {
            HashStmtSignature(h, s.get());
          }
          HashExprSignature(h, node.cond.get());
          h.UpdateU64(static_cast<uint64_t>(node.step_stmts.size()));
          for (const StmtPtr& s : node.step_stmts) {
            HashStmtSignature(h, s.get());
          }
          HashStmtSignature(h, node.body.get());
        } else if constexpr (std::is_same_v<T, ForeachStmt>) {
          HashExprSignature(h, node.array_expr.get());
          h.UpdateU64(static_cast<uint64_t>(node.loop_vars.size()));
          for (const std::string& lv : node.loop_vars) {
            HashStr(h, lv);
          }
          HashStmtSignature(h, node.body.get());
        } else if constexpr (std::is_same_v<T, WhileStmt>) {
          HashBool(h, node.is_do_while);
          HashExprSignature(h, node.cond.get());
          HashStmtSignature(h, node.body.get());
        } else if constexpr (std::is_same_v<T, RepeatStmt>) {
          HashExprSignature(h, node.count.get());
          HashStmtSignature(h, node.body.get());
        } else if constexpr (std::is_same_v<T, ForeverStmt>) {
          HashStmtSignature(h, node.body.get());
        } else if constexpr (std::is_same_v<T, DelayStmt>) {
          HashExprSignature(h, node.delay.get());
          HashStmtSignature(h, node.body.get());
        } else if constexpr (std::is_same_v<T, EventCtrlStmt>) {
          HashEventControlSignature(h, node.control);
          HashStmtSignature(h, node.body.get());
        } else if constexpr (std::is_same_v<T, WaitStmt>) {
          HashBool(h, node.is_wait_fork);
          HashExprSignature(h, node.cond.get());
          HashStmtSignature(h, node.body.get());
        } else if constexpr (std::is_same_v<T, WaitOrderStmt>) {
          h.UpdateU64(static_cast<uint64_t>(node.events.size()));
          for (const ExprPtr& ev : node.events) {
            HashExprSignature(h, ev.get());
          }
          HashStmtSignature(h, node.pass_stmt.get());
          HashStmtSignature(h, node.fail_stmt.get());
        } else if constexpr (std::is_same_v<T, TriggerStmt>) {
          HashBool(h, node.non_blocking);
          HashExprSignature(h, node.delay.get());
          HashExprSignature(h, node.event_expr.get());
        } else if constexpr (std::is_same_v<T, CycleDelayStmt>) {
          HashExprSignature(h, node.cycles.get());
          HashStmtSignature(h, node.body.get());
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
          HashExprSignature(h, node.value.get());
        } else if constexpr (std::is_same_v<T, ImmediateAssertStmt>) {
          h.UpdateU8(static_cast<uint8_t>(node.kind));
          h.UpdateU8(static_cast<uint8_t>(node.defer_kind));
          HashStr(h, node.label);
          HashExprSignature(h, node.cond.get());
          HashStmtSignature(h, node.pass_stmt.get());
          HashStmtSignature(h, node.fail_stmt.get());
        } else if constexpr (std::is_same_v<T, ExpectStmt>) {
          HashStmtSignature(h, node.pass_stmt.get());
          HashStmtSignature(h, node.fail_stmt.get());
        } else if constexpr (std::is_same_v<T, CheckerInstStmt>) {
          HashStr(h, node.checker_name);
          HashStr(h, node.inst_name);
          h.UpdateU64(static_cast<uint64_t>(node.port_conns.size()));
          for (const auto& [pname, pexpr] : node.port_conns) {
            HashStr(h, pname);
            HashExprSignature(h, pexpr.get());
          }
        }
      },
      stmt->node);
}

void HashSubprogramSignature(Blake3Hasher& h, const SubprogramDecl& sub,
                             bool include_func_bodies) noexcept {
  const uint32_t flags = (sub.is_task ? 1u : 0u) | (sub.is_automatic ? 2u : 0u) |
                         (sub.has_explicit_static_lifetime ? 4u : 0u) | (sub.is_virtual ? 8u : 0u) |
                         (sub.is_static ? 16u : 0u) | (sub.is_extern ? 32u : 0u) |
                         (sub.is_pure ? 64u : 0u) | (sub.is_local ? 128u : 0u) |
                         (sub.is_protected ? 256u : 0u) | (sub.is_let ? 512u : 0u) |
                         (sub.has_default_ctor_arg ? 1024u : 0u);
  h.UpdateU32(flags);
  HashOverrideSpecifiers(h, sub.override_specs);
  HashDataTypeSignature(h, sub.return_type);
  HashStr(h, sub.name);
  h.UpdateU64(static_cast<uint64_t>(sub.args.size()));
  for (const SubprogramArg& arg : sub.args) {
    HashSubprogramArgSignature(h, arg);
  }
  // IEEE 1800-2023 §11.12 `let` declarations expand inline at call sites, so their RHS
  // expression is part of the public interface surface. For semantic package `.svbmi` hashes
  // (`include_func_bodies == true`), non-task constant-callable package functions also hash
  // their local declarations and bodies while tasks and class methods remain excluded.
  if (sub.is_let) {
    h.UpdateU64(static_cast<uint64_t>(sub.body.size()));
    for (const StmtPtr& stmt : sub.body) {
      if (stmt != nullptr) {
        if (const auto* ret = std::get_if<ReturnStmt>(&stmt->node); ret != nullptr) {
          h.UpdateU8(1u);
          HashExprSignature(h, ret->value.get());
          continue;
        }
      }
      h.UpdateU8(0u);
    }
  } else if (include_func_bodies && !sub.is_task) {
    h.UpdateU64(static_cast<uint64_t>(sub.local_imports.size()));
    for (const ImportDecl& imp : sub.local_imports) {
      HashStr(h, imp.package_name);
      HashStr(h, imp.symbol_name);
    }
    h.UpdateU64(static_cast<uint64_t>(sub.local_typedefs.size()));
    for (const TypedefDecl& td : sub.local_typedefs) {
      HashTypedefSignature(h, td);
    }
    h.UpdateU64(static_cast<uint64_t>(sub.local_vars.size()));
    for (const VarDecl& lv : sub.local_vars) {
      HashVarSignature(h, lv);
    }
    h.UpdateU64(static_cast<uint64_t>(sub.body.size()));
    for (const StmtPtr& stmt : sub.body) {
      HashStmtSignature(h, stmt.get());
    }
  }
}

void HashConstraintHeader(Blake3Hasher& h, const ConstraintDecl& c) noexcept {
  HashStr(h, c.class_scope);
  HashStr(h, c.name);
  const auto flags = static_cast<uint8_t>((c.is_static ? 1u : 0u) | (c.is_extern ? 2u : 0u) |
                                          (c.is_soft ? 4u : 0u) | (c.has_extern_keyword ? 8u : 0u) |
                                          (c.is_pure ? 16u : 0u));
  h.UpdateU8(flags);
  HashOverrideSpecifiers(h, c.override_specs);
}

void HashSvaNamedSignature(Blake3Hasher& h, const SvaNamedDecl& sva) noexcept {
  HashBool(h, sva.is_sequence);
  HashStr(h, sva.name);
  h.UpdateU64(static_cast<uint64_t>(sva.formal_args.size()));
  for (const std::string& arg : sva.formal_args) {
    HashStr(h, arg);
  }
  h.UpdateU64(static_cast<uint64_t>(sva.local_vars.size()));
  for (const VarDecl& lv : sva.local_vars) {
    HashVarSignature(h, lv);
  }
}

void HashCovergroupHeader(Blake3Hasher& h, const CovergroupDecl& cg) noexcept {
  HashStr(h, cg.name);
  HashBool(h, cg.is_extends);
  h.UpdateU64(static_cast<uint64_t>(cg.args.size()));
  for (const SubprogramArg& arg : cg.args) {
    HashSubprogramArgSignature(h, arg);
  }
  h.UpdateU64(static_cast<uint64_t>(cg.sample_args.size()));
  for (const SubprogramArg& arg : cg.sample_args) {
    HashSubprogramArgSignature(h, arg);
  }
  HashBool(h, cg.event.has_value());
  if (cg.event.has_value()) {
    HashEventControlSignature(h, *cg.event);
  }
  h.UpdateU64(static_cast<uint64_t>(cg.typedefs.size()));
  for (const TypedefDecl& td : cg.typedefs) {
    HashTypedefSignature(h, td);
  }
  h.UpdateU64(static_cast<uint64_t>(cg.functions.size()));
  for (const SubprogramDecl& fn : cg.functions) {
    HashSubprogramSignature(h, fn);
  }
  h.UpdateU64(static_cast<uint64_t>(cg.coverpoints.size()));
  for (const AstCoverpointDecl& cp : cg.coverpoints) {
    HashStr(h, cp.name);
  }
  h.UpdateU64(static_cast<uint64_t>(cg.crosses.size()));
  for (const AstCrossDecl& cr : cg.crosses) {
    HashStr(h, cr.name);
  }
}

void HashClassHeader(Blake3Hasher& h, const ClassDecl& cls) noexcept {
  HashStr(h, cls.name);
  HashStr(h, cls.base_name);
  HashClassParamArgsSignature(h, cls.base_param_args);
  const auto flags =
      static_cast<uint8_t>((cls.is_virtual ? 1u : 0u) | (cls.is_interface_class ? 2u : 0u));
  h.UpdateU8(flags);
  HashOverrideSpecifiers(h, cls.override_specs);

  h.UpdateU64(static_cast<uint64_t>(cls.extra_bases.size()));
  for (const ClassBaseRef& base : cls.extra_bases) {
    HashStr(h, base.name);
    HashClassParamArgsSignature(h, base.param_args);
  }
  h.UpdateU64(static_cast<uint64_t>(cls.implements_list.size()));
  for (const ClassBaseRef& impl : cls.implements_list) {
    HashStr(h, impl.name);
    HashClassParamArgsSignature(h, impl.param_args);
  }
  h.UpdateU64(static_cast<uint64_t>(cls.imports.size()));
  for (const ImportDecl& imp : cls.imports) {
    HashStr(h, imp.package_name);
    HashStr(h, imp.symbol_name);
  }
  h.UpdateU64(static_cast<uint64_t>(cls.params.size()));
  for (const ParamDecl& p : cls.params) {
    HashParamSignature(h, p);
  }
  h.UpdateU64(static_cast<uint64_t>(cls.local_params.size()));
  for (const ParamDecl& lp : cls.local_params) {
    HashParamSignature(h, lp);
  }
  h.UpdateU64(static_cast<uint64_t>(cls.typedefs.size()));
  for (const TypedefDecl& td : cls.typedefs) {
    HashTypedefSignature(h, td);
  }
  h.UpdateU64(static_cast<uint64_t>(cls.fields.size()));
  for (const VarDecl& f : cls.fields) {
    HashVarSignature(h, f);
  }
  h.UpdateU64(static_cast<uint64_t>(cls.methods.size()));
  for (const SubprogramDecl& m : cls.methods) {
    HashSubprogramSignature(h, m);
  }
  h.UpdateU64(static_cast<uint64_t>(cls.constraints.size()));
  for (const ConstraintDecl& c : cls.constraints) {
    HashConstraintHeader(h, c);
  }
  h.UpdateU64(static_cast<uint64_t>(cls.covergroups.size()));
  for (const CovergroupDecl& cg : cls.covergroups) {
    HashCovergroupHeader(h, cg);
  }
  h.UpdateU64(static_cast<uint64_t>(cls.nested_classes.size()));
  for (const ClassDecl& nested : cls.nested_classes) {
    HashClassHeader(h, nested);
  }
}

void HashDpiSignature(Blake3Hasher& h, const DpiImportDecl& dpi) noexcept {
  const auto flags = static_cast<uint8_t>((dpi.is_export ? 1u : 0u) | (dpi.is_task ? 2u : 0u) |
                                          (dpi.is_context ? 4u : 0u) | (dpi.is_pure ? 8u : 0u));
  h.UpdateU8(flags);
  HashStr(h, dpi.spec_string);
  HashStr(h, dpi.c_name);
  HashStr(h, dpi.sv_name);
  HashDataTypeSignature(h, dpi.return_type);
  h.UpdateU64(static_cast<uint64_t>(dpi.args.size()));
  for (const SubprogramArg& arg : dpi.args) {
    HashSubprogramArgSignature(h, arg);
  }
}

void HashModportSignature(Blake3Hasher& h, const ModportDecl& mp) noexcept {
  HashStr(h, mp.name);
  h.UpdateU64(static_cast<uint64_t>(mp.ports.size()));
  for (const ModportPort& p : mp.ports) {
    h.UpdateU8(static_cast<uint8_t>(p.dir));
    HashBool(h, p.is_clocking);
    HashStr(h, p.name);
  }
}

void HashClockingSignature(Blake3Hasher& h, const ClockingDecl& cb) noexcept {
  const auto flags = static_cast<uint8_t>((cb.is_default ? 1u : 0u) | (cb.is_global ? 2u : 0u) |
                                          (cb.is_default_ref ? 4u : 0u));
  h.UpdateU8(flags);
  HashStr(h, cb.default_ref_scope);
  HashStr(h, cb.name);
  HashEventControlSignature(h, cb.event);
  HashStr(h, cb.default_input_skew);
  HashStr(h, cb.default_output_skew);
  h.UpdateU64(static_cast<uint64_t>(cb.signals.size()));
  for (const ClockingSignalDecl& sig : cb.signals) {
    h.UpdateU8(static_cast<uint8_t>(sig.dir));
    HashStr(h, sig.skew_text);
    HashStr(h, sig.out_skew_text);
    HashStr(h, sig.name);
    HashExprSignature(h, sig.target_expr.get());
  }
}

void HashDefparamSignature(Blake3Hasher& h, const DefparamDecl& dp) noexcept {
  h.UpdateU64(static_cast<uint64_t>(dp.overrides.size()));
  for (const DefparamOverride& ov : dp.overrides) {
    HashStr(h, ov.target_path);
    HashExprSignature(h, ov.value.get());
  }
}

void HashBindSignature(Blake3Hasher& h, const BindDecl& bd) noexcept {
  HashStr(h, bd.target_scope);
  h.UpdateU64(static_cast<uint64_t>(bd.target_instances.size()));
  for (const std::string& ti : bd.target_instances) {
    HashStr(h, ti);
  }
  HashStr(h, bd.inst.module_type);
  HashStr(h, bd.inst.inst_name);
  HashBool(h, bd.inst.array_range.has_value());
  if (bd.inst.array_range.has_value()) {
    HashRangeDimSignature(h, *bd.inst.array_range);
  }
  h.UpdateU64(static_cast<uint64_t>(bd.inst.param_overrides.size()));
  for (const NamedConn& po : bd.inst.param_overrides) {
    HashStr(h, po.port_name);
    HashBool(h, po.is_wildcard);
    HashBool(h, po.is_unconnected);
    HashExprSignature(h, po.expr.get());
  }
  h.UpdateU64(static_cast<uint64_t>(bd.inst.port_conns.size()));
  for (const NamedConn& pc : bd.inst.port_conns) {
    HashStr(h, pc.port_name);
    HashBool(h, pc.is_wildcard);
    HashBool(h, pc.is_unconnected);
    HashExprSignature(h, pc.expr.get());
  }
}

[[nodiscard]] bool IsModuleSurfaceItem(const ModuleItem& item, bool is_interface) noexcept;

void HashSurfaceItem(Blake3Hasher& h, const ModuleItem& mi, bool include_vars,
                     bool include_func_bodies = false) noexcept {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ParamDecl>) {
          h.UpdateU8(1u);
          HashParamSignature(h, node);
        } else if constexpr (std::is_same_v<T, TypedefDecl>) {
          h.UpdateU8(2u);
          HashTypedefSignature(h, node);
        } else if constexpr (std::is_same_v<T, ImportDecl>) {
          h.UpdateU8(3u);
          HashStr(h, node.package_name);
          HashStr(h, node.symbol_name);
        } else if constexpr (std::is_same_v<T, PackageExportDecl>) {
          h.UpdateU8(4u);
          HashStr(h, node.package_name);
          HashStr(h, node.symbol_name);
        } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
          h.UpdateU8(5u);
          HashSubprogramSignature(h, node, include_func_bodies);
        } else if constexpr (std::is_same_v<T, ClassDecl>) {
          h.UpdateU8(6u);
          HashClassHeader(h, node);
        } else if constexpr (std::is_same_v<T, DpiImportDecl>) {
          h.UpdateU8(7u);
          HashDpiSignature(h, node);
        } else if constexpr (std::is_same_v<T, VarDecl>) {
          if (!include_vars) {
            return;
          }
          h.UpdateU8(8u);
          HashVarSignature(h, node);
        } else if constexpr (std::is_same_v<T, ModportDecl>) {
          h.UpdateU8(9u);
          HashModportSignature(h, node);
        } else if constexpr (std::is_same_v<T, ClockingDecl>) {
          h.UpdateU8(10u);
          HashClockingSignature(h, node);
        } else if constexpr (std::is_same_v<T, CovergroupDecl>) {
          h.UpdateU8(11u);
          HashCovergroupHeader(h, node);
        } else if constexpr (std::is_same_v<T, SvaNamedDecl>) {
          h.UpdateU8(12u);
          HashSvaNamedSignature(h, node);
        } else if constexpr (std::is_same_v<T, ConstraintDecl>) {
          h.UpdateU8(13u);
          HashConstraintHeader(h, node);
        } else if constexpr (std::is_same_v<T, DefparamDecl>) {
          h.UpdateU8(14u);
          HashDefparamSignature(h, node);
        } else if constexpr (std::is_same_v<T, BindDecl>) {
          h.UpdateU8(15u);
          HashBindSignature(h, node);
        } else if constexpr (std::is_same_v<T, GenerateIfDecl>) {
          h.UpdateU8(16u);
          HashExprSignature(h, node.cond.get());
          HashStr(h, node.then_label);
          HashStr(h, node.else_label);
          uint64_t then_count = 0u;
          for (const ModuleItem& sub : node.then_items) {
            if (IsModuleSurfaceItem(sub, include_vars)) {
              ++then_count;
            }
          }
          h.UpdateU64(then_count);
          for (const ModuleItem& sub : node.then_items) {
            if (IsModuleSurfaceItem(sub, include_vars)) {
              HashSurfaceItem(h, sub, include_vars, include_func_bodies);
            }
          }
          uint64_t else_count = 0u;
          for (const ModuleItem& sub : node.else_items) {
            if (IsModuleSurfaceItem(sub, include_vars)) {
              ++else_count;
            }
          }
          h.UpdateU64(else_count);
          for (const ModuleItem& sub : node.else_items) {
            if (IsModuleSurfaceItem(sub, include_vars)) {
              HashSurfaceItem(h, sub, include_vars, include_func_bodies);
            }
          }
        } else if constexpr (std::is_same_v<T, GenerateForDecl>) {
          h.UpdateU8(17u);
          HashStr(h, node.var_name);
          HashStr(h, node.block_label);
          HashExprSignature(h, node.init_expr.get());
          HashExprSignature(h, node.cond_expr.get());
          HashExprSignature(h, node.step_expr.get());
          uint64_t body_count = 0u;
          for (const ModuleItem& sub : node.body_items) {
            if (IsModuleSurfaceItem(sub, include_vars)) {
              ++body_count;
            }
          }
          h.UpdateU64(body_count);
          for (const ModuleItem& sub : node.body_items) {
            if (IsModuleSurfaceItem(sub, include_vars)) {
              HashSurfaceItem(h, sub, include_vars, include_func_bodies);
            }
          }
        } else if constexpr (std::is_same_v<T, NonAnsiPortRef>) {
          h.UpdateU8(18u);
          h.UpdateU64(static_cast<uint64_t>(node.port_index));
        }
      },
      mi.node);
}

void AddImportedPkg(std::set<std::string>& imported_pkgs, std::string_view pkg) {
  if (!pkg.empty() && pkg != "std" && pkg != "$unit") {
    imported_pkgs.emplace(pkg);
  }
}

void CollectDataTypePkgRefs(const DataType& dt, std::set<std::string>& imported_pkgs);
void CollectExprPkgRefs(const Expr* expr, std::set<std::string>& imported_pkgs);

void CollectRangeDimsPkgRefs(std::span<const RangeDim> dims, std::set<std::string>& imported_pkgs) {
  for (const RangeDim& d : dims) {
    CollectExprPkgRefs(d.msb.get(), imported_pkgs);
    CollectExprPkgRefs(d.lsb.get(), imported_pkgs);
  }
}

void CollectClassParamArgsPkgRefs(std::span<const ClassParamArg> args,
                                  std::set<std::string>& imported_pkgs) {
  for (const ClassParamArg& arg : args) {
    if (arg.type_val != nullptr) {
      CollectDataTypePkgRefs(*arg.type_val, imported_pkgs);
    }
    CollectExprPkgRefs(arg.expr_val.get(), imported_pkgs);
  }
}

void CollectEventControlPkgRefs(const EventControl& ec, std::set<std::string>& imported_pkgs) {
  for (const EventTerm& term : ec.terms) {
    CollectExprPkgRefs(term.expr.get(), imported_pkgs);
    CollectExprPkgRefs(term.iff_expr.get(), imported_pkgs);
  }
}

void CollectExprPkgRefs(const Expr* expr, std::set<std::string>& imported_pkgs) {
  if (expr == nullptr) {
    return;
  }
  auto collect_scope_chain = [&](std::span<const ScopeSegment> chain) {
    if (!chain.empty() && chain.front().param_args.empty()) {
      AddImportedPkg(imported_pkgs, chain.front().name);
    }
    for (const ScopeSegment& seg : chain) {
      CollectClassParamArgsPkgRefs(seg.param_args, imported_pkgs);
    }
  };
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IdentExpr>) {
          AddImportedPkg(imported_pkgs, node.package_scope);
          collect_scope_chain(node.scope_chain);
        } else if constexpr (std::is_same_v<T, MemberExpr>) {
          CollectExprPkgRefs(node.base.get(), imported_pkgs);
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          CollectExprPkgRefs(node.base.get(), imported_pkgs);
          CollectExprPkgRefs(node.index.get(), imported_pkgs);
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          CollectExprPkgRefs(node.base.get(), imported_pkgs);
          CollectExprPkgRefs(node.lhs.get(), imported_pkgs);
          CollectExprPkgRefs(node.rhs.get(), imported_pkgs);
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          for (const ExprPtr& el : node.elements) {
            CollectExprPkgRefs(el.get(), imported_pkgs);
          }
        } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
          CollectExprPkgRefs(node.count.get(), imported_pkgs);
          for (const ExprPtr& el : node.elements) {
            CollectExprPkgRefs(el.get(), imported_pkgs);
          }
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          CollectExprPkgRefs(node.operand.get(), imported_pkgs);
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          CollectExprPkgRefs(node.lhs.get(), imported_pkgs);
          CollectExprPkgRefs(node.rhs.get(), imported_pkgs);
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          CollectExprPkgRefs(node.cond.get(), imported_pkgs);
          CollectExprPkgRefs(node.then_expr.get(), imported_pkgs);
          CollectExprPkgRefs(node.else_expr.get(), imported_pkgs);
        } else if constexpr (std::is_same_v<T, InsideExpr>) {
          CollectExprPkgRefs(node.value.get(), imported_pkgs);
          for (const InsideRange& r : node.ranges) {
            CollectExprPkgRefs(r.low.get(), imported_pkgs);
            CollectExprPkgRefs(r.high.get(), imported_pkgs);
          }
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          CollectExprPkgRefs(node.callee.get(), imported_pkgs);
          for (const ExprPtr& a : node.args) {
            CollectExprPkgRefs(a.get(), imported_pkgs);
          }
          if (node.clocking_arg != nullptr) {
            CollectEventControlPkgRefs(*node.clocking_arg, imported_pkgs);
          }
          CollectExprPkgRefs(node.array_with_expr.get(), imported_pkgs);
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          AddImportedPkg(imported_pkgs, node.package_scope);
          collect_scope_chain(node.scope_chain);
          if (node.target_data_type != nullptr) {
            CollectDataTypePkgRefs(*node.target_data_type, imported_pkgs);
          }
          CollectExprPkgRefs(node.width_expr.get(), imported_pkgs);
          CollectExprPkgRefs(node.operand.get(), imported_pkgs);
        } else if constexpr (std::is_same_v<T, AssignPatternExpr>) {
          AddImportedPkg(imported_pkgs, node.package_scope);
          collect_scope_chain(node.scope_chain);
          if (node.target_data_type != nullptr) {
            CollectDataTypePkgRefs(*node.target_data_type, imported_pkgs);
          }
          CollectExprPkgRefs(node.size_expr.get(), imported_pkgs);
          for (const PatternItem& it : node.items) {
            CollectExprPkgRefs(it.key_expr.get(), imported_pkgs);
            CollectExprPkgRefs(it.value.get(), imported_pkgs);
          }
        } else if constexpr (std::is_same_v<T, TypeArgExpr>) {
          if (node.type != nullptr) {
            CollectDataTypePkgRefs(*node.type, imported_pkgs);
          }
        } else if constexpr (std::is_same_v<T, TypeOpExpr>) {
          if (node.data_type != nullptr) {
            CollectDataTypePkgRefs(*node.data_type, imported_pkgs);
          }
          CollectExprPkgRefs(node.expr.get(), imported_pkgs);
        } else if constexpr (std::is_same_v<T, NewExpr>) {
          collect_scope_chain(node.scope_chain);
          CollectExprPkgRefs(node.array_size.get(), imported_pkgs);
          for (const ExprPtr& a : node.args) {
            CollectExprPkgRefs(a.get(), imported_pkgs);
          }
        } else if constexpr (std::is_same_v<T, TaggedExpr>) {
          CollectExprPkgRefs(node.value.get(), imported_pkgs);
        } else if constexpr (std::is_same_v<T, MatchesExpr>) {
          CollectExprPkgRefs(node.expr.get(), imported_pkgs);
          CollectExprPkgRefs(node.literal_pat.get(), imported_pkgs);
        } else if constexpr (std::is_same_v<T, StreamExpr>) {
          if (node.slice_type != nullptr) {
            CollectDataTypePkgRefs(*node.slice_type, imported_pkgs);
          }
          CollectExprPkgRefs(node.slice_expr.get(), imported_pkgs);
          for (const ExprPtr& el : node.elements) {
            CollectExprPkgRefs(el.get(), imported_pkgs);
          }
        } else if constexpr (std::is_same_v<T, AssignExpr>) {
          CollectExprPkgRefs(node.lhs.get(), imported_pkgs);
          CollectExprPkgRefs(node.rhs.get(), imported_pkgs);
        }
      },
      expr->node);
}

void CollectDataTypePkgRefs(const DataType& dt, std::set<std::string>& imported_pkgs) {
  AddImportedPkg(imported_pkgs, dt.package_name);
  for (const ScopeSegment& seg : dt.scope_segments) {
    CollectClassParamArgsPkgRefs(seg.param_args, imported_pkgs);
  }
  CollectClassParamArgsPkgRefs(dt.class_param_args, imported_pkgs);
  CollectRangeDimsPkgRefs(dt.packed_dims, imported_pkgs);
  for (const StructFieldDecl& f : dt.struct_fields) {
    if (f.type != nullptr) {
      CollectDataTypePkgRefs(*f.type, imported_pkgs);
    }
    CollectRangeDimsPkgRefs(f.unpacked_dims, imported_pkgs);
    CollectExprPkgRefs(f.default_init.get(), imported_pkgs);
  }
  for (const EnumMemberDecl& em : dt.enum_members) {
    CollectExprPkgRefs(em.value.get(), imported_pkgs);
    CollectExprPkgRefs(em.range_start.get(), imported_pkgs);
    CollectExprPkgRefs(em.range_end.get(), imported_pkgs);
  }
  if (dt.enum_base != nullptr) {
    CollectDataTypePkgRefs(*dt.enum_base, imported_pkgs);
  }
  CollectExprPkgRefs(dt.type_op_expr.get(), imported_pkgs);
}

void CollectVarDeclPkgRefs(const VarDecl& v, std::set<std::string>& imported_pkgs) {
  CollectDataTypePkgRefs(v.type, imported_pkgs);
  CollectRangeDimsPkgRefs(v.unpacked_dims, imported_pkgs);
  CollectExprPkgRefs(v.init.get(), imported_pkgs);
}

void CollectStmtRefs(const Stmt* stmt, std::set<std::string>& imported_pkgs,
                     std::set<std::string>& referenced_units) {
  if (stmt == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockStmt>) {
          for (const ImportDecl& imp : node.local_imports) {
            AddImportedPkg(imported_pkgs, imp.package_name);
          }
          for (const auto& td : node.local_typedefs) {
            if (td != nullptr) {
              CollectDataTypePkgRefs(td->type, imported_pkgs);
              CollectRangeDimsPkgRefs(td->unpacked_dims, imported_pkgs);
            }
          }
          for (const VarDecl& lv : node.local_vars) {
            CollectVarDeclPkgRefs(lv, imported_pkgs);
          }
          for (const StmtPtr& s : node.stmts) {
            CollectStmtRefs(s.get(), imported_pkgs, referenced_units);
          }
        } else if constexpr (std::is_same_v<T, ForkStmt>) {
          for (const ImportDecl& imp : node.local_imports) {
            AddImportedPkg(imported_pkgs, imp.package_name);
          }
          for (const VarDecl& lv : node.locals) {
            CollectVarDeclPkgRefs(lv, imported_pkgs);
          }
          for (const StmtPtr& b : node.branches) {
            CollectStmtRefs(b.get(), imported_pkgs, referenced_units);
          }
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
          CollectExprPkgRefs(node.lhs.get(), imported_pkgs);
          CollectExprPkgRefs(node.rhs.get(), imported_pkgs);
          CollectExprPkgRefs(node.intra_delay.get(), imported_pkgs);
          CollectExprPkgRefs(node.intra_cycle_delay.get(), imported_pkgs);
          if (node.intra_ev.has_value()) {
            CollectEventControlPkgRefs(*node.intra_ev, imported_pkgs);
          }
        } else if constexpr (std::is_same_v<T, ForceReleaseStmt>) {
          CollectExprPkgRefs(node.lhs.get(), imported_pkgs);
          CollectExprPkgRefs(node.rhs.get(), imported_pkgs);
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
          CollectExprPkgRefs(node.expr.get(), imported_pkgs);
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          CollectExprPkgRefs(node.cond.get(), imported_pkgs);
          CollectStmtRefs(node.then_branch.get(), imported_pkgs, referenced_units);
          CollectStmtRefs(node.else_branch.get(), imported_pkgs, referenced_units);
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          CollectExprPkgRefs(node.selector.get(), imported_pkgs);
          for (const CaseItem& ci : node.items) {
            for (const ExprPtr& pat : ci.patterns) {
              CollectExprPkgRefs(pat.get(), imported_pkgs);
            }
            CollectStmtRefs(ci.body.get(), imported_pkgs, referenced_units);
          }
        } else if constexpr (std::is_same_v<T, ForStmt>) {
          for (const VarDecl& iv : node.init_vars) {
            CollectVarDeclPkgRefs(iv, imported_pkgs);
          }
          for (const StmtPtr& s : node.init_stmts) {
            CollectStmtRefs(s.get(), imported_pkgs, referenced_units);
          }
          CollectExprPkgRefs(node.cond.get(), imported_pkgs);
          for (const StmtPtr& s : node.step_stmts) {
            CollectStmtRefs(s.get(), imported_pkgs, referenced_units);
          }
          CollectStmtRefs(node.body.get(), imported_pkgs, referenced_units);
        } else if constexpr (std::is_same_v<T, ForeachStmt>) {
          CollectExprPkgRefs(node.array_expr.get(), imported_pkgs);
          CollectStmtRefs(node.body.get(), imported_pkgs, referenced_units);
        } else if constexpr (std::is_same_v<T, WhileStmt>) {
          CollectExprPkgRefs(node.cond.get(), imported_pkgs);
          CollectStmtRefs(node.body.get(), imported_pkgs, referenced_units);
        } else if constexpr (std::is_same_v<T, RepeatStmt>) {
          CollectExprPkgRefs(node.count.get(), imported_pkgs);
          CollectStmtRefs(node.body.get(), imported_pkgs, referenced_units);
        } else if constexpr (std::is_same_v<T, ForeverStmt>) {
          CollectStmtRefs(node.body.get(), imported_pkgs, referenced_units);
        } else if constexpr (std::is_same_v<T, DelayStmt>) {
          CollectExprPkgRefs(node.delay.get(), imported_pkgs);
          CollectStmtRefs(node.body.get(), imported_pkgs, referenced_units);
        } else if constexpr (std::is_same_v<T, EventCtrlStmt>) {
          CollectEventControlPkgRefs(node.control, imported_pkgs);
          CollectStmtRefs(node.body.get(), imported_pkgs, referenced_units);
        } else if constexpr (std::is_same_v<T, WaitStmt>) {
          CollectExprPkgRefs(node.cond.get(), imported_pkgs);
          CollectStmtRefs(node.body.get(), imported_pkgs, referenced_units);
        } else if constexpr (std::is_same_v<T, WaitOrderStmt>) {
          for (const ExprPtr& ev : node.events) {
            CollectExprPkgRefs(ev.get(), imported_pkgs);
          }
          CollectStmtRefs(node.pass_stmt.get(), imported_pkgs, referenced_units);
          CollectStmtRefs(node.fail_stmt.get(), imported_pkgs, referenced_units);
        } else if constexpr (std::is_same_v<T, TriggerStmt>) {
          CollectExprPkgRefs(node.delay.get(), imported_pkgs);
          CollectExprPkgRefs(node.event_expr.get(), imported_pkgs);
        } else if constexpr (std::is_same_v<T, CycleDelayStmt>) {
          CollectExprPkgRefs(node.cycles.get(), imported_pkgs);
          CollectStmtRefs(node.body.get(), imported_pkgs, referenced_units);
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
          CollectExprPkgRefs(node.value.get(), imported_pkgs);
        } else if constexpr (std::is_same_v<T, ImmediateAssertStmt>) {
          CollectExprPkgRefs(node.cond.get(), imported_pkgs);
          CollectStmtRefs(node.pass_stmt.get(), imported_pkgs, referenced_units);
          CollectStmtRefs(node.fail_stmt.get(), imported_pkgs, referenced_units);
        } else if constexpr (std::is_same_v<T, ExpectStmt>) {
          CollectStmtRefs(node.pass_stmt.get(), imported_pkgs, referenced_units);
          CollectStmtRefs(node.fail_stmt.get(), imported_pkgs, referenced_units);
        } else if constexpr (std::is_same_v<T, CheckerInstStmt>) {
          if (!node.checker_name.empty()) {
            referenced_units.insert(node.checker_name);
          }
          for (const auto& [pname, pexpr] : node.port_conns) {
            CollectExprPkgRefs(pexpr.get(), imported_pkgs);
          }
        }
      },
      stmt->node);
}

void CollectClassRefs(const ClassDecl& cls, std::set<std::string>& imported_pkgs,
                      std::set<std::string>& referenced_units) {
  CollectClassParamArgsPkgRefs(cls.base_param_args, imported_pkgs);
  for (const ClassBaseRef& base : cls.extra_bases) {
    CollectClassParamArgsPkgRefs(base.param_args, imported_pkgs);
  }
  for (const ClassBaseRef& impl : cls.implements_list) {
    CollectClassParamArgsPkgRefs(impl.param_args, imported_pkgs);
  }
  for (const ImportDecl& imp : cls.imports) {
    AddImportedPkg(imported_pkgs, imp.package_name);
  }
  for (const ParamDecl& p : cls.params) {
    CollectDataTypePkgRefs(p.type, imported_pkgs);
    CollectRangeDimsPkgRefs(p.unpacked_dims, imported_pkgs);
    CollectExprPkgRefs(p.default_value.get(), imported_pkgs);
  }
  for (const ParamDecl& lp : cls.local_params) {
    CollectDataTypePkgRefs(lp.type, imported_pkgs);
    CollectRangeDimsPkgRefs(lp.unpacked_dims, imported_pkgs);
    CollectExprPkgRefs(lp.default_value.get(), imported_pkgs);
  }
  for (const TypedefDecl& td : cls.typedefs) {
    CollectDataTypePkgRefs(td.type, imported_pkgs);
    CollectRangeDimsPkgRefs(td.unpacked_dims, imported_pkgs);
  }
  for (const VarDecl& f : cls.fields) {
    CollectVarDeclPkgRefs(f, imported_pkgs);
  }
  for (const SubprogramDecl& m : cls.methods) {
    CollectDataTypePkgRefs(m.return_type, imported_pkgs);
    for (const SubprogramArg& arg : m.args) {
      CollectDataTypePkgRefs(arg.type, imported_pkgs);
      CollectRangeDimsPkgRefs(arg.unpacked_dims, imported_pkgs);
      CollectExprPkgRefs(arg.default_value.get(), imported_pkgs);
    }
    for (const ImportDecl& imp : m.local_imports) {
      AddImportedPkg(imported_pkgs, imp.package_name);
    }
    for (const StmtPtr& s : m.body) {
      CollectStmtRefs(s.get(), imported_pkgs, referenced_units);
    }
  }
  for (const ClassDecl& nested : cls.nested_classes) {
    CollectClassRefs(nested, imported_pkgs, referenced_units);
  }
}

void CollectItemRefs(const ModuleItem& mi, std::set<std::string>& imported_pkgs,
                     std::set<std::string>& referenced_units) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ImportDecl>) {
          AddImportedPkg(imported_pkgs, node.package_name);
        } else if constexpr (std::is_same_v<T, PackageExportDecl>) {
          if (node.package_name != "*") {
            AddImportedPkg(imported_pkgs, node.package_name);
          }
        } else if constexpr (std::is_same_v<T, ParamDecl>) {
          CollectDataTypePkgRefs(node.type, imported_pkgs);
          CollectRangeDimsPkgRefs(node.unpacked_dims, imported_pkgs);
          CollectExprPkgRefs(node.default_value.get(), imported_pkgs);
        } else if constexpr (std::is_same_v<T, VarDecl>) {
          CollectVarDeclPkgRefs(node, imported_pkgs);
        } else if constexpr (std::is_same_v<T, TypedefDecl>) {
          CollectDataTypePkgRefs(node.type, imported_pkgs);
          CollectRangeDimsPkgRefs(node.unpacked_dims, imported_pkgs);
          AddImportedPkg(imported_pkgs, node.nettype_resolve_pkg);
        } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
          CollectDataTypePkgRefs(node.return_type, imported_pkgs);
          for (const SubprogramArg& arg : node.args) {
            CollectDataTypePkgRefs(arg.type, imported_pkgs);
            CollectRangeDimsPkgRefs(arg.unpacked_dims, imported_pkgs);
            CollectExprPkgRefs(arg.default_value.get(), imported_pkgs);
          }
          for (const ImportDecl& imp : node.local_imports) {
            AddImportedPkg(imported_pkgs, imp.package_name);
          }
          for (const StmtPtr& s : node.body) {
            CollectStmtRefs(s.get(), imported_pkgs, referenced_units);
          }
        } else if constexpr (std::is_same_v<T, DpiImportDecl>) {
          CollectDataTypePkgRefs(node.return_type, imported_pkgs);
          for (const SubprogramArg& arg : node.args) {
            CollectDataTypePkgRefs(arg.type, imported_pkgs);
            CollectRangeDimsPkgRefs(arg.unpacked_dims, imported_pkgs);
          }
        } else if constexpr (std::is_same_v<T, ClassDecl>) {
          CollectClassRefs(node, imported_pkgs, referenced_units);
        } else if constexpr (std::is_same_v<T, ContinuousAssignDecl>) {
          CollectExprPkgRefs(node.lhs.get(), imported_pkgs);
          CollectExprPkgRefs(node.rhs.get(), imported_pkgs);
          CollectExprPkgRefs(node.delay.get(), imported_pkgs);
        } else if constexpr (std::is_same_v<T, ProcessDecl>) {
          CollectStmtRefs(node.body.get(), imported_pkgs, referenced_units);
        } else if constexpr (std::is_same_v<T, ClockingDecl>) {
          CollectEventControlPkgRefs(node.event, imported_pkgs);
          for (const ClockingSignalDecl& sig : node.signals) {
            CollectExprPkgRefs(sig.target_expr.get(), imported_pkgs);
          }
        } else if constexpr (std::is_same_v<T, ModuleInstDecl>) {
          if (!node.module_type.empty()) {
            referenced_units.insert(node.module_type);
          }
          for (const NamedConn& c : node.param_overrides) {
            CollectExprPkgRefs(c.expr.get(), imported_pkgs);
          }
          for (const NamedConn& c : node.port_conns) {
            CollectExprPkgRefs(c.expr.get(), imported_pkgs);
          }
        } else if constexpr (std::is_same_v<T, BindDecl>) {
          if (!node.inst.module_type.empty()) {
            referenced_units.insert(node.inst.module_type);
          }
        } else if constexpr (std::is_same_v<T, GenerateIfDecl>) {
          CollectExprPkgRefs(node.cond.get(), imported_pkgs);
          for (const ModuleItem& sub : node.then_items) {
            CollectItemRefs(sub, imported_pkgs, referenced_units);
          }
          for (const ModuleItem& sub : node.else_items) {
            CollectItemRefs(sub, imported_pkgs, referenced_units);
          }
        } else if constexpr (std::is_same_v<T, GenerateForDecl>) {
          for (const ModuleItem& sub : node.body_items) {
            CollectItemRefs(sub, imported_pkgs, referenced_units);
          }
        }
      },
      mi.node);
}

[[nodiscard]] bool ContainsNonLocalSurfaceItems(std::span<const ModuleItem> items) noexcept {
  for (const ModuleItem& sub : items) {
    if (std::holds_alternative<DefparamDecl>(sub.node) ||
        std::holds_alternative<BindDecl>(sub.node)) {
      return true;
    }
    if (const auto* gi = std::get_if<GenerateIfDecl>(&sub.node); gi != nullptr) {
      if (ContainsNonLocalSurfaceItems(gi->then_items) ||
          ContainsNonLocalSurfaceItems(gi->else_items)) {
        return true;
      }
    } else if (const auto* gf = std::get_if<GenerateForDecl>(&sub.node); gf != nullptr) {
      if (ContainsNonLocalSurfaceItems(gf->body_items)) {
        return true;
      }
    }
  }
  return false;
}

[[nodiscard]] bool IsModuleSurfaceItem(const ModuleItem& item, bool is_interface) noexcept {
  if (std::holds_alternative<ImportDecl>(item.node) ||
      std::holds_alternative<ModportDecl>(item.node) ||
      std::holds_alternative<ClockingDecl>(item.node) ||
      std::holds_alternative<ParamDecl>(item.node) ||
      std::holds_alternative<TypedefDecl>(item.node) ||
      std::holds_alternative<SvaNamedDecl>(item.node) ||
      std::holds_alternative<ConstraintDecl>(item.node) ||
      std::holds_alternative<DefparamDecl>(item.node) ||
      std::holds_alternative<BindDecl>(item.node) ||
      std::holds_alternative<NonAnsiPortRef>(item.node)) {
    return true;
  }
  if (const auto* sub = std::get_if<SubprogramDecl>(&item.node);
      sub != nullptr && (sub->is_let || !sub->is_task)) {
    return true;
  }
  if (const auto* gi = std::get_if<GenerateIfDecl>(&item.node); gi != nullptr) {
    return is_interface || ContainsNonLocalSurfaceItems(gi->then_items) ||
           ContainsNonLocalSurfaceItems(gi->else_items);
  }
  if (const auto* gf = std::get_if<GenerateForDecl>(&item.node); gf != nullptr) {
    return is_interface || ContainsNonLocalSurfaceItems(gf->body_items);
  }
  if (is_interface) {
    return std::holds_alternative<VarDecl>(item.node) ||
           std::holds_alternative<SubprogramDecl>(item.node) ||
           std::holds_alternative<ClassDecl>(item.node) ||
           std::holds_alternative<DpiImportDecl>(item.node) ||
           std::holds_alternative<CovergroupDecl>(item.node);
  }
  return false;
}

void HashModuleDeclSurface(Blake3Hasher& h, const ModuleDecl& mod) noexcept {
  HashStr(h, mod.name);
  HashStr(h, mod.library_name);
  const uint32_t mod_flags =
      (mod.is_interface ? 1u : 0u) | (mod.is_program ? 2u : 0u) | (mod.is_checker ? 4u : 0u) |
      (mod.is_primitive ? 8u : 0u) | (mod.is_nested ? 16u : 0u) | (mod.is_automatic ? 32u : 0u) |
      (mod.is_extern ? 64u : 0u) | (mod.is_cell ? 128u : 0u) |
      (mod.has_param_port_list ? 256u : 0u) | (mod.has_non_ansi_ports ? 512u : 0u);
  h.UpdateU32(mod_flags);
  HashBool(h, mod.timescale.has_value());
  if (mod.timescale.has_value()) {
    HashI32(h, mod.timescale->unit_exp);
    HashI32(h, mod.timescale->precision_exp);
  }

  h.UpdateU64(static_cast<uint64_t>(mod.params.size()));
  for (const ParamDecl& p : mod.params) {
    HashParamSignature(h, p);
  }

  h.UpdateU64(static_cast<uint64_t>(mod.ports.size()));
  for (const PortDecl& port : mod.ports) {
    h.UpdateU8(static_cast<uint8_t>(port.dir));
    HashBool(h, port.has_explicit_dir);
    HashBool(h, port.is_untyped);
    HashDataTypeSignature(h, port.type);
    HashStr(h, port.name);
    h.UpdateU64(static_cast<uint64_t>(port.unpacked_dims.size()));
    for (const RangeDim& ud : port.unpacked_dims) {
      HashRangeDimSignature(h, ud);
    }
    HashExprSignature(h, port.default_value.get());
  }

  uint64_t exported_count = 0;
  for (const ModuleItem& item : mod.items) {
    if (IsModuleSurfaceItem(item, mod.is_interface)) {
      ++exported_count;
    }
  }
  h.UpdateU64(exported_count);
  for (const ModuleItem& item : mod.items) {
    if (IsModuleSurfaceItem(item, mod.is_interface)) {
      HashSurfaceItem(h, item, /*include_vars=*/mod.is_interface, /*include_func_bodies=*/true);
    }
  }
}

}  // namespace

StableHash128 ComputeModuleInterfaceHash(const ModuleDecl& mod) noexcept {
  Blake3Hasher h = Blake3Hasher::WithDomain(kModuleInterfaceDomain);
  HashModuleDeclSurface(h, mod);
  return h.Finalize128();
}

StableHash128 ComputePackageInterfaceHash(const PackageDecl& pkg) noexcept {
  Blake3Hasher h = Blake3Hasher::WithDomain(kPackageInterfaceDomain);
  HashBool(h, pkg.is_automatic);
  HashStr(h, pkg.name);
  h.UpdateU64(static_cast<uint64_t>(pkg.items.size()));
  for (const ModuleItem& item : pkg.items) {
    HashSurfaceItem(h, item, /*include_vars=*/true, /*include_func_bodies=*/true);
  }
  return h.Finalize128();
}

ReducedInterfaceSummary ExtractReducedInterfaceSummary(const CompilationUnit& unit,
                                                       std::span<const std::string> included_files,
                                                       bool had_errors) {
  Blake3Hasher h = Blake3Hasher::WithDomain(kInterfaceSummaryDomain);

  // Compilation-unit global directives & error state.
  HashBool(h, had_errors);
  HashI32(h, unit.timescale.unit_exp);
  HashI32(h, unit.timescale.precision_exp);
  HashBool(h, unit.unit_timeunit_exp.has_value());
  if (unit.unit_timeunit_exp.has_value()) {
    HashI32(h, *unit.unit_timeunit_exp);
  }
  HashBool(h, unit.unit_timeprecision_exp.has_value());
  if (unit.unit_timeprecision_exp.has_value()) {
    HashI32(h, *unit.unit_timeprecision_exp);
  }
  HashStr(h, unit.default_nettype);

  std::set<std::string> def_pkgs;
  std::set<std::string> imp_pkgs;
  std::set<std::string> def_units;
  std::set<std::string> ref_units;
  std::map<std::string, StableHash128> pkg_iface_hashes;
  std::map<std::string, StableHash128> mod_iface_hashes;

  // Packages.
  h.UpdateU64(static_cast<uint64_t>(unit.packages.size()));
  for (const PackageDecl& pkg : unit.packages) {
    if (!pkg.name.empty()) {
      def_pkgs.insert(pkg.name);
      pkg_iface_hashes.insert_or_assign(pkg.name, ComputePackageInterfaceHash(pkg));
    }
    HashBool(h, pkg.is_automatic);
    HashStr(h, pkg.name);
    h.UpdateU64(static_cast<uint64_t>(pkg.items.size()));
    for (const ModuleItem& item : pkg.items) {
      HashSurfaceItem(h, item, /*include_vars=*/true, /*include_func_bodies=*/false);
      CollectItemRefs(item, imp_pkgs, ref_units);
    }
  }

  // Modules, interfaces, programs, checkers, and UDPs.
  h.UpdateU64(static_cast<uint64_t>(unit.modules.size()));
  for (const ModuleDecl& mod : unit.modules) {
    if (!mod.name.empty()) {
      def_units.insert(mod.name);
      mod_iface_hashes.insert_or_assign(mod.name, ComputeModuleInterfaceHash(mod));
    }
    HashModuleDeclSurface(h, mod);
    for (const ParamDecl& p : mod.params) {
      CollectDataTypePkgRefs(p.type, imp_pkgs);
      CollectRangeDimsPkgRefs(p.unpacked_dims, imp_pkgs);
      CollectExprPkgRefs(p.default_value.get(), imp_pkgs);
    }
    for (const PortDecl& port : mod.ports) {
      CollectDataTypePkgRefs(port.type, imp_pkgs);
      CollectRangeDimsPkgRefs(port.unpacked_dims, imp_pkgs);
      CollectExprPkgRefs(port.default_value.get(), imp_pkgs);
    }
    for (const ModuleItem& item : mod.items) {
      CollectItemRefs(item, imp_pkgs, ref_units);
    }
  }

  // `$unit` public declarations.
  h.UpdateU64(static_cast<uint64_t>(unit.unit_items.size()));
  for (const ModuleItem& item : unit.unit_items) {
    HashSurfaceItem(h, item, /*include_vars=*/true);
    CollectItemRefs(item, imp_pkgs, ref_units);
  }

  h.UpdateU64(static_cast<uint64_t>(unit.isolated_unit_items.size()));
  for (const std::vector<ModuleItem>& iso_items : unit.isolated_unit_items) {
    h.UpdateU64(static_cast<uint64_t>(iso_items.size()));
    for (const ModuleItem& item : iso_items) {
      HashSurfaceItem(h, item, /*include_vars=*/true);
      CollectItemRefs(item, imp_pkgs, ref_units);
    }
  }

  // Clause 33 `config` declarations.
  h.UpdateU64(static_cast<uint64_t>(unit.configs.size()));
  for (const ConfigDecl& cfg : unit.configs) {
    if (!cfg.name.empty()) {
      def_units.insert(cfg.name);
    }
    HashStr(h, cfg.name);
    h.UpdateU64(static_cast<uint64_t>(cfg.design_cells.size()));
    for (const auto& [lib, cell] : cfg.design_cells) {
      HashStr(h, lib);
      HashStr(h, cell);
    }
    h.UpdateU64(static_cast<uint64_t>(cfg.rules.size()));
    for (const ConfigRuleDecl& rule : cfg.rules) {
      h.UpdateU8(static_cast<uint8_t>(rule.kind));
      HashStr(h, rule.target);
      HashStr(h, rule.use_lib);
      HashStr(h, rule.use_cell);
      h.UpdateU64(static_cast<uint64_t>(rule.liblist.size()));
      for (const std::string& lib : rule.liblist) {
        HashStr(h, lib);
      }
    }
  }

  ReducedInterfaceSummary summary;
  summary.interface_hash = h.Finalize128();
  summary.defined_packages.assign(def_pkgs.begin(), def_pkgs.end());
  summary.imported_packages.assign(imp_pkgs.begin(), imp_pkgs.end());
  summary.defined_units.assign(def_units.begin(), def_units.end());
  summary.referenced_units.assign(ref_units.begin(), ref_units.end());
  summary.module_interface_hashes.reserve(mod_iface_hashes.size());
  for (auto& [mname, mhash] : mod_iface_hashes) {
    summary.module_interface_hashes.emplace_back(mname, mhash);
  }
  summary.package_interface_hashes.reserve(pkg_iface_hashes.size());
  for (auto& [pname, phash] : pkg_iface_hashes) {
    summary.package_interface_hashes.emplace_back(pname, phash);
  }
  summary.had_errors = had_errors;

  std::set<std::string> canonical_includes;
  for (const std::string& inc : included_files) {
    std::string norm = CanonicalizeIncludedPath(inc);
    if (!norm.empty()) {
      canonical_includes.insert(std::move(norm));
    }
  }
  summary.included_files.assign(canonical_includes.begin(), canonical_includes.end());
  return summary;
}

}  // namespace sv::syntax
