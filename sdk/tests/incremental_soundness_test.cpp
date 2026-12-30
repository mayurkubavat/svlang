// =============================================================================
// tests/incremental_soundness_test.cpp — Differential Incremental Cutoff
// Soundness Verifier (AnalysisHost + WorkspaceDriver + Elaborate + Analysis)
// =============================================================================
//
// Design Pattern: Differential Oracle Mutation Harness.
//
// For every mutation across six hardware-specific edit classes (comment/trivia,
// internal combinational/sequential body logic, port signatures, shared `.svh`
// preprocessor macros, imported package typedefs/localparams, and parameterized
// `generate if`/`generate for` structures) plus real-RTL corpus mutations:
//
//   - Model A (Incremental): persistent `sv::query::AnalysisHost` +
//     `sv::syntax::WorkspaceDriver` (`worker_count = 4`) applying
//     `ApplyFileEdit` -> incremental `ParseAll` -> `Elaborate` ->
//     `AnalysisManager::Analyze` (`worker_count = 4`).
//   - Model B (Clean Oracle): fresh `sv::query::AnalysisHost` +
//     `sv::syntax::WorkspaceDriver` (`worker_count = 1`) built from scratch on
//     identical VFS contents -> `ParseAll` -> `Elaborate` ->
//     `AnalysisManager::Analyze` (`worker_count = 1`).
//
// Asserts zero semantic divergence (`ComputeDesignFingerprint(A) ==
// ComputeDesignFingerprint(B)`) alongside early-cutoff invariants,
// interface-hash stability/change invariants, and IEEE 1800-2023 static
// analysis finding accuracy.
// =============================================================================

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "sv/analysis/manager.hpp"
#include "sv/analysis/types.hpp"
#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/base/logic4.hpp"
#include "sv/base/vfs.hpp"
#include "sv/query/filelist.hpp"
#include "sv/query/host.hpp"
#include "sv/query/workspace.hpp"
#include "sv/sema/elab.hpp"
#include "sv/sema/elab_const_value.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/workspace_driver.hpp"

namespace {

int g_failures = 0;
size_t g_total_mutations_verified = 0u;

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, line, expr);
    ++g_failures;
  }
}

#define EXPECT_TRUE(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

#define EXPECT_EQ(a, b)                                                             \
  do {                                                                              \
    const auto lhs_val = (a);                                                       \
    const auto rhs_val = (b);                                                       \
    if (!(lhs_val == rhs_val)) {                                                    \
      std::fprintf(stderr, "FAIL [%s:%d]: %s != %s\n", __FILE__, __LINE__, #a, #b); \
      ++g_failures;                                                                 \
    }                                                                               \
  } while (0)

[[nodiscard]] bool ContainsStr(const std::vector<std::string>& vec, std::string_view target) {
  for (const auto& s : vec) {
    if (s == target) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] size_t CountFindingCode(const sv::analysis::AnalysisReport& report,
                                      std::string_view code) {
  size_t count = 0u;
  for (const auto& finding : report.findings) {
    if (finding.code == code) {
      ++count;
    }
  }
  return count;
}

// =============================================================================
// 1. Exhaustive AST Deep-Cloner & Multi-Unit Artifact Merger
// =============================================================================
// `WorkspaceDriver::ParseAll` returns immutable cached `ParsedUnitArtifact`s.
// Deep-cloning merges the exact cached/incremental ASTs into a single
// `CompilationUnit` for `sv::sema::Elaborate` without mutating cached artifacts
// or re-parsing source text.

namespace ast_clone {

using namespace sv::syntax;

[[nodiscard]] ExprPtr CloneExpr(const Expr* expr);
[[nodiscard]] StmtPtr CloneStmt(const Stmt* stmt);
[[nodiscard]] DataType CloneDataType(const DataType& dt);
[[nodiscard]] ModuleItem CloneModuleItem(const ModuleItem& item);
[[nodiscard]] ClassDecl CloneClassDecl(const ClassDecl& cls);
[[nodiscard]] AstConstraintItem CloneConstraintItem(const AstConstraintItem& item);
[[nodiscard]] SvaSeqExprPtr CloneSvaSeqExpr(const SvaSeqExpr* seq);
[[nodiscard]] SvaPropExprPtr CloneSvaPropExpr(const SvaPropExpr* prop);
[[nodiscard]] AstCrossSelectExprPtr CloneCrossSelectExpr(const AstCrossSelectExpr* sel);

[[nodiscard]] RangeDim CloneRangeDim(const RangeDim& d) {
  return RangeDim{
      .kind = d.kind,
      .msb = CloneExpr(d.msb.get()),
      .lsb = CloneExpr(d.lsb.get()),
      .assoc_key_type = d.assoc_key_type,
  };
}

[[nodiscard]] CompactVector<RangeDim> CloneRangeDims(const CompactVector<RangeDim>& dims) {
  CompactVector<RangeDim> out;
  out.reserve(dims.size());
  for (const RangeDim& d : dims) {
    out.push_back(CloneRangeDim(d));
  }
  return out;
}

[[nodiscard]] std::unique_ptr<DataType> CloneDataTypePtr(const std::unique_ptr<DataType>& dt) {
  if (dt == nullptr) {
    return nullptr;
  }
  return std::make_unique<DataType>(CloneDataType(*dt));
}

[[nodiscard]] ClassParamArg CloneClassParamArg(const ClassParamArg& arg) {
  return ClassParamArg{
      .param_name = arg.param_name,
      .is_type = arg.is_type,
      .type_val = CloneDataTypePtr(arg.type_val),
      .expr_val = CloneExpr(arg.expr_val.get()),
  };
}

[[nodiscard]] CompactVector<ClassParamArg> CloneClassParamArgs(
    const CompactVector<ClassParamArg>& args) {
  CompactVector<ClassParamArg> out;
  out.reserve(args.size());
  for (const ClassParamArg& a : args) {
    out.push_back(CloneClassParamArg(a));
  }
  return out;
}

[[nodiscard]] ScopeSegment CloneScopeSegment(const ScopeSegment& seg) {
  return ScopeSegment{
      .name = seg.name,
      .param_args = CloneClassParamArgs(seg.param_args),
  };
}

[[nodiscard]] CompactVector<ScopeSegment> CloneScopeChain(
    const CompactVector<ScopeSegment>& chain) {
  CompactVector<ScopeSegment> out;
  out.reserve(chain.size());
  for (const ScopeSegment& seg : chain) {
    out.push_back(CloneScopeSegment(seg));
  }
  return out;
}

[[nodiscard]] DataType CloneDataType(const DataType& dt) {
  DataType out;
  out.kind = dt.kind;
  out.net_kind = dt.net_kind;
  out.is_packed = dt.is_packed;
  out.is_signed = dt.is_signed;
  out.explicit_unsigned = dt.explicit_unsigned;
  out.is_shortreal = dt.is_shortreal;
  out.is_realtime = dt.is_realtime;
  out.is_type_op = dt.is_type_op;
  out.type_name = dt.type_name;
  out.modport_name = dt.modport_name;
  out.package_name = dt.package_name;
  out.scope_segments = CloneScopeChain(dt.scope_segments);
  out.class_param_args = CloneClassParamArgs(dt.class_param_args);
  out.packed_dims = CloneRangeDims(dt.packed_dims);
  out.struct_fields.reserve(dt.struct_fields.size());
  for (const StructFieldDecl& f : dt.struct_fields) {
    out.struct_fields.push_back(StructFieldDecl{
        .type = CloneDataTypePtr(f.type),
        .name = f.name,
        .unpacked_dims = CloneRangeDims(f.unpacked_dims),
        .default_init = CloneExpr(f.default_init.get()),
        .rand_qual = f.rand_qual,
        .loc = f.loc,
    });
  }
  out.enum_members.reserve(dt.enum_members.size());
  for (const EnumMemberDecl& em : dt.enum_members) {
    out.enum_members.push_back(EnumMemberDecl{
        .name = em.name,
        .value = CloneExpr(em.value.get()),
        .range_start = CloneExpr(em.range_start.get()),
        .range_end = CloneExpr(em.range_end.get()),
        .loc = em.loc,
    });
  }
  out.enum_base = CloneDataTypePtr(dt.enum_base);
  out.type_op_expr = CloneExpr(dt.type_op_expr.get());
  out.loc = dt.loc;
  return out;
}

[[nodiscard]] EventControl CloneEventControl(const EventControl& ev) {
  EventControl out;
  out.is_star = ev.is_star;
  out.terms.reserve(ev.terms.size());
  for (const EventTerm& t : ev.terms) {
    out.terms.push_back(EventTerm{.edge = t.edge, .expr = CloneExpr(t.expr.get())});
  }
  return out;
}

[[nodiscard]] CompactOptional<EventControl> CloneOptEventControl(
    const CompactOptional<EventControl>& ev) {
  if (!ev.has_value()) {
    return std::nullopt;
  }
  return CloneEventControl(*ev);
}

[[nodiscard]] AstConstraintItem CloneConstraintItem(const AstConstraintItem& item) {
  AstConstraintItemVariant node = std::visit(
      [](const auto& n) -> AstConstraintItemVariant {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, AstConstraintExpr>) {
          return AstConstraintExpr{.expr = CloneExpr(n.expr.get()), .is_soft = n.is_soft};
        } else if constexpr (std::is_same_v<T, AstDistConstraint>) {
          AstDistConstraint out;
          out.target = CloneExpr(n.target.get());
          out.is_soft = n.is_soft;
          out.items.reserve(n.items.size());
          for (const AstDistItem& di : n.items) {
            out.items.push_back(AstDistItem{
                .low = CloneExpr(di.low.get()),
                .high = CloneExpr(di.high.get()),
                .weight = CloneExpr(di.weight.get()),
                .is_per_range = di.is_per_range,
                .is_default = di.is_default,
            });
          }
          return out;
        } else if constexpr (std::is_same_v<T, AstSolveOrder>) {
          AstSolveOrder out;
          out.before = n.before;
          out.after = n.after;
          out.before_exprs.reserve(n.before_exprs.size());
          for (const ExprPtr& e : n.before_exprs) {
            out.before_exprs.push_back(CloneExpr(e.get()));
          }
          out.after_exprs.reserve(n.after_exprs.size());
          for (const ExprPtr& e : n.after_exprs) {
            out.after_exprs.push_back(CloneExpr(e.get()));
          }
          return out;
        } else if constexpr (std::is_same_v<T, AstImplicationConstraint>) {
          AstImplicationConstraint out;
          out.cond = CloneExpr(n.cond.get());
          out.body.reserve(n.body.size());
          for (const AstConstraintItem& sub : n.body) {
            out.body.push_back(CloneConstraintItem(sub));
          }
          return out;
        } else if constexpr (std::is_same_v<T, AstIfElseConstraint>) {
          AstIfElseConstraint out;
          out.cond = CloneExpr(n.cond.get());
          out.then_body.reserve(n.then_body.size());
          for (const AstConstraintItem& sub : n.then_body) {
            out.then_body.push_back(CloneConstraintItem(sub));
          }
          out.else_body.reserve(n.else_body.size());
          for (const AstConstraintItem& sub : n.else_body) {
            out.else_body.push_back(CloneConstraintItem(sub));
          }
          return out;
        } else if constexpr (std::is_same_v<T, AstUniqueConstraint>) {
          AstUniqueConstraint out;
          out.targets.reserve(n.targets.size());
          for (const ExprPtr& t : n.targets) {
            out.targets.push_back(CloneExpr(t.get()));
          }
          return out;
        } else if constexpr (std::is_same_v<T, AstForeachConstraint>) {
          AstForeachConstraint out;
          out.array_name = n.array_name;
          out.array_expr = CloneExpr(n.array_expr.get());
          out.iter_var = n.iter_var;
          out.iter_vars = n.iter_vars;
          out.body.reserve(n.body.size());
          for (const AstConstraintItem& sub : n.body) {
            out.body.push_back(CloneConstraintItem(sub));
          }
          return out;
        }
      },
      item.node);
  return AstConstraintItem{.node = std::move(node), .loc = item.loc};
}

[[nodiscard]] ExprPtr CloneExpr(const Expr* expr) {
  if (expr == nullptr) {
    return nullptr;
  }
  ExprVariant node = std::visit(
      [](const auto& n) -> ExprVariant {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, IntLiteralExpr> || std::is_same_v<T, RealLiteralExpr> ||
                      std::is_same_v<T, TimeLiteralExpr> || std::is_same_v<T, StringLiteralExpr> ||
                      std::is_same_v<T, DollarExpr> || std::is_same_v<T, NullExpr> ||
                      std::is_same_v<T, ThisExpr> || std::is_same_v<T, SuperExpr>) {
          return n;
        } else if constexpr (std::is_same_v<T, IdentExpr>) {
          return IdentExpr{
              .package_scope = n.package_scope,
              .scope_chain = CloneScopeChain(n.scope_chain),
              .name = n.name,
          };
        } else if constexpr (std::is_same_v<T, MemberExpr>) {
          return MemberExpr{.base = CloneExpr(n.base.get()), .member = n.member};
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          return IndexExpr{.base = CloneExpr(n.base.get()), .index = CloneExpr(n.index.get())};
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          return SliceExpr{
              .base = CloneExpr(n.base.get()),
              .kind = n.kind,
              .lhs = CloneExpr(n.lhs.get()),
              .rhs = CloneExpr(n.rhs.get()),
          };
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          ConcatExpr out;
          out.elements.reserve(n.elements.size());
          for (const ExprPtr& el : n.elements) {
            out.elements.push_back(CloneExpr(el.get()));
          }
          return out;
        } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
          ReplicateExpr out;
          out.count = CloneExpr(n.count.get());
          out.elements.reserve(n.elements.size());
          for (const ExprPtr& el : n.elements) {
            out.elements.push_back(CloneExpr(el.get()));
          }
          return out;
        } else if constexpr (std::is_same_v<T, AssignPatternExpr>) {
          AssignPatternExpr out;
          out.target_type = n.target_type;
          out.package_scope = n.package_scope;
          out.scope_chain = CloneScopeChain(n.scope_chain);
          out.target_data_type = CloneDataTypePtr(n.target_data_type);
          out.size_expr = CloneExpr(n.size_expr.get());
          out.items.reserve(n.items.size());
          for (const PatternItem& pi : n.items) {
            out.items.push_back(PatternItem{.key = pi.key,
                                            .key_expr = CloneExpr(pi.key_expr.get()),
                                            .is_replication = pi.is_replication,
                                            .value = CloneExpr(pi.value.get())});
          }
          return out;
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          return UnaryExpr{.op = n.op, .operand = CloneExpr(n.operand.get())};
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          return BinaryExpr{
              .op = n.op,
              .lhs = CloneExpr(n.lhs.get()),
              .rhs = CloneExpr(n.rhs.get()),
          };
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          return TernaryExpr{
              .cond = CloneExpr(n.cond.get()),
              .then_expr = CloneExpr(n.then_expr.get()),
              .else_expr = CloneExpr(n.else_expr.get()),
          };
        } else if constexpr (std::is_same_v<T, InsideExpr>) {
          InsideExpr out;
          out.value = CloneExpr(n.value.get());
          out.ranges.reserve(n.ranges.size());
          for (const InsideRange& r : n.ranges) {
            out.ranges.push_back(InsideRange{
                .low = CloneExpr(r.low.get()),
                .high = CloneExpr(r.high.get()),
                .is_tol_plus_minus = r.is_tol_plus_minus,
                .is_tol_plus_pct = r.is_tol_plus_pct,
            });
          }
          return out;
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          CallExpr out;
          out.callee = CloneExpr(n.callee.get());
          out.args.reserve(n.args.size());
          for (const ExprPtr& a : n.args) {
            out.args.push_back(CloneExpr(a.get()));
          }
          out.arg_names = n.arg_names;
          if (n.clocking_arg != nullptr) {
            out.clocking_arg = std::make_unique<EventControl>(CloneEventControl(*n.clocking_arg));
          }
          out.with_constraints.reserve(n.with_constraints.size());
          for (const AstConstraintItem& ci : n.with_constraints) {
            out.with_constraints.push_back(CloneConstraintItem(ci));
          }
          out.array_with_iter = n.array_with_iter;
          out.array_with_expr = CloneExpr(n.array_with_expr.get());
          out.has_with_clause = n.has_with_clause;
          out.has_array_with = n.has_array_with;
          return out;
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          return CastExpr{
              .target_type = n.target_type,
              .package_scope = n.package_scope,
              .scope_chain = CloneScopeChain(n.scope_chain),
              .target_data_type = CloneDataTypePtr(n.target_data_type),
              .width_expr = CloneExpr(n.width_expr.get()),
              .operand = CloneExpr(n.operand.get()),
          };
        } else if constexpr (std::is_same_v<T, NewExpr>) {
          NewExpr out;
          out.array_size = CloneExpr(n.array_size.get());
          out.args.reserve(n.args.size());
          for (const ExprPtr& a : n.args) {
            out.args.push_back(CloneExpr(a.get()));
          }
          out.arg_names = n.arg_names;
          out.class_scope = n.class_scope;
          out.scope_chain = CloneScopeChain(n.scope_chain);
          return out;
        } else if constexpr (std::is_same_v<T, TypeArgExpr>) {
          return TypeArgExpr{.type = CloneDataTypePtr(n.type)};
        } else if constexpr (std::is_same_v<T, TypeOpExpr>) {
          return TypeOpExpr{.data_type = CloneDataTypePtr(n.data_type),
                            .expr = CloneExpr(n.expr.get())};
        } else if constexpr (std::is_same_v<T, TaggedExpr>) {
          return TaggedExpr{.member = n.member, .value = CloneExpr(n.value.get())};
        } else if constexpr (std::is_same_v<T, MatchesExpr>) {
          return MatchesExpr{
              .expr = CloneExpr(n.expr.get()),
              .member = n.member,
              .bind_var = n.bind_var,
              .extra_bind_vars = n.extra_bind_vars,
              .literal_pat = CloneExpr(n.literal_pat.get()),
              .is_wildcard = n.is_wildcard,
          };
        } else if constexpr (std::is_same_v<T, StreamExpr>) {
          StreamExpr out;
          out.slice_type = CloneDataTypePtr(n.slice_type);
          out.slice_expr = CloneExpr(n.slice_expr.get());
          out.elements.reserve(n.elements.size());
          for (const ExprPtr& el : n.elements) {
            out.elements.push_back(CloneExpr(el.get()));
          }
          out.is_left = n.is_left;
          return out;
        } else if constexpr (std::is_same_v<T, AssignExpr>) {
          return AssignExpr{
              .compound_op = n.compound_op,
              .lhs = CloneExpr(n.lhs.get()),
              .rhs = CloneExpr(n.rhs.get()),
          };
        }
      },
      expr->node);
  return std::make_unique<Expr>(
      Expr{.node = std::move(node), .loc = expr->loc, .span = expr->span});
}

[[nodiscard]] VarDecl CloneVarDecl(const VarDecl& v) {
  return VarDecl{
      .type = CloneDataType(v.type),
      .name = v.name,
      .unpacked_dims = CloneRangeDims(v.unpacked_dims),
      .init = CloneExpr(v.init.get()),
      .rand_qual = v.rand_qual,
      .is_static = v.is_static,
      .is_automatic = v.is_automatic,
      .is_const = v.is_const,
      .is_local = v.is_local,
      .is_protected = v.is_protected,
      .is_localparam = v.is_localparam,
      .loc = v.loc,
      .span = v.span,
  };
}

[[nodiscard]] TypedefDecl CloneTypedefDecl(const TypedefDecl& td) {
  return TypedefDecl{
      .type = CloneDataType(td.type),
      .name = td.name,
      .unpacked_dims = CloneRangeDims(td.unpacked_dims),
      .is_nettype = td.is_nettype,
      .nettype_resolve_fn = td.nettype_resolve_fn,
      .nettype_resolve_pkg = td.nettype_resolve_pkg,
      .loc = td.loc,
  };
}

[[nodiscard]] ParamDecl CloneParamDecl(const ParamDecl& p) {
  return ParamDecl{
      .is_localparam = p.is_localparam,
      .is_type_param = p.is_type_param,
      .type = CloneDataType(p.type),
      .name = p.name,
      .unpacked_dims = CloneRangeDims(p.unpacked_dims),
      .default_value = CloneExpr(p.default_value.get()),
      .loc = p.loc,
  };
}

[[nodiscard]] PortDecl ClonePortDecl(const PortDecl& p) {
  return PortDecl{
      .dir = p.dir,
      .type = CloneDataType(p.type),
      .name = p.name,
      .unpacked_dims = CloneRangeDims(p.unpacked_dims),
      .default_value = CloneExpr(p.default_value.get()),
      .is_untyped = p.is_untyped,
      .has_explicit_dir = p.has_explicit_dir,
      .loc = p.loc,
  };
}

[[nodiscard]] SubprogramArg CloneSubprogramArg(const SubprogramArg& a) {
  return SubprogramArg{
      .dir = a.dir,
      .is_const = a.is_const,
      .type = CloneDataType(a.type),
      .name = a.name,
      .unpacked_dims = CloneRangeDims(a.unpacked_dims),
      .default_value = CloneExpr(a.default_value.get()),
      .loc = a.loc,
  };
}

[[nodiscard]] SubprogramDecl CloneSubprogramDecl(const SubprogramDecl& sub) {
  SubprogramDecl out;
  out.is_task = sub.is_task;
  out.is_automatic = sub.is_automatic;
  out.has_explicit_static_lifetime = sub.has_explicit_static_lifetime;
  out.is_virtual = sub.is_virtual;
  out.is_static = sub.is_static;
  out.is_extern = sub.is_extern;
  out.is_pure = sub.is_pure;
  out.is_local = sub.is_local;
  out.is_protected = sub.is_protected;
  out.has_default_ctor_arg = sub.has_default_ctor_arg;
  out.override_specs = sub.override_specs;
  out.return_type = CloneDataType(sub.return_type);
  out.name = sub.name;
  out.args.reserve(sub.args.size());
  for (const SubprogramArg& a : sub.args) {
    out.args.push_back(CloneSubprogramArg(a));
  }
  out.local_imports = sub.local_imports;
  out.local_typedefs.reserve(sub.local_typedefs.size());
  for (const TypedefDecl& td : sub.local_typedefs) {
    out.local_typedefs.push_back(CloneTypedefDecl(td));
  }
  out.local_vars.reserve(sub.local_vars.size());
  for (const VarDecl& v : sub.local_vars) {
    out.local_vars.push_back(CloneVarDecl(v));
  }
  out.body.reserve(sub.body.size());
  for (const StmtPtr& s : sub.body) {
    out.body.push_back(CloneStmt(s.get()));
  }
  out.loc = sub.loc;
  out.span = sub.span;
  return out;
}

[[nodiscard]] StmtPtr CloneStmt(const Stmt* stmt) {
  if (stmt == nullptr) {
    return nullptr;
  }
  StmtVariant node = std::visit(
      [](const auto& n) -> StmtVariant {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, EmptyStmt> || std::is_same_v<T, DisableStmt> ||
                      std::is_same_v<T, BreakStmt> || std::is_same_v<T, ContinueStmt>) {
          return n;
        } else if constexpr (std::is_same_v<T, BlockStmt>) {
          BlockStmt out;
          out.label = n.label;
          out.local_imports = n.local_imports;
          out.local_typedefs.reserve(n.local_typedefs.size());
          for (const auto& td : n.local_typedefs) {
            out.local_typedefs.push_back(
                td != nullptr ? std::make_unique<TypedefDecl>(CloneTypedefDecl(*td)) : nullptr);
          }
          out.local_vars.reserve(n.local_vars.size());
          for (const VarDecl& v : n.local_vars) {
            out.local_vars.push_back(CloneVarDecl(v));
          }
          out.stmts.reserve(n.stmts.size());
          for (const StmtPtr& s : n.stmts) {
            out.stmts.push_back(CloneStmt(s.get()));
          }
          return out;
        } else if constexpr (std::is_same_v<T, ForkStmt>) {
          ForkStmt out;
          out.label = n.label;
          out.local_imports = n.local_imports;
          out.join_kind = n.join_kind;
          out.locals.reserve(n.locals.size());
          for (const VarDecl& v : n.locals) {
            out.locals.push_back(CloneVarDecl(v));
          }
          out.branches.reserve(n.branches.size());
          for (const StmtPtr& s : n.branches) {
            out.branches.push_back(CloneStmt(s.get()));
          }
          return out;
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
          return AssignStmt{
              .lhs = CloneExpr(n.lhs.get()),
              .rhs = CloneExpr(n.rhs.get()),
              .intra_delay = CloneExpr(n.intra_delay.get()),
              .intra_cycle_delay = CloneExpr(n.intra_cycle_delay.get()),
              .intra_ev = CloneOptEventControl(n.intra_ev),
              .kind = n.kind,
              .compound_op = n.compound_op,
          };
        } else if constexpr (std::is_same_v<T, ForceReleaseStmt>) {
          return ForceReleaseStmt{
              .kind = n.kind,
              .lhs = CloneExpr(n.lhs.get()),
              .rhs = CloneExpr(n.rhs.get()),
          };
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
          return ExprStmt{.expr = CloneExpr(n.expr.get())};
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          return IfStmt{
              .cond = CloneExpr(n.cond.get()),
              .then_branch = CloneStmt(n.then_branch.get()),
              .else_branch = CloneStmt(n.else_branch.get()),
          };
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          CaseStmt out;
          out.kind = n.kind;
          out.qualifier = n.qualifier;
          out.selector = CloneExpr(n.selector.get());
          out.items.reserve(n.items.size());
          for (const CaseItem& ci : n.items) {
            CaseItem item_out;
            item_out.is_default = ci.is_default;
            item_out.patterns.reserve(ci.patterns.size());
            for (const ExprPtr& p : ci.patterns) {
              item_out.patterns.push_back(CloneExpr(p.get()));
            }
            item_out.body = CloneStmt(ci.body.get());
            out.items.push_back(std::move(item_out));
          }
          return out;
        } else if constexpr (std::is_same_v<T, ForStmt>) {
          ForStmt out;
          out.init_vars.reserve(n.init_vars.size());
          for (const VarDecl& v : n.init_vars) {
            out.init_vars.push_back(CloneVarDecl(v));
          }
          out.init_stmts.reserve(n.init_stmts.size());
          for (const StmtPtr& s : n.init_stmts) {
            out.init_stmts.push_back(CloneStmt(s.get()));
          }
          out.cond = CloneExpr(n.cond.get());
          out.step_stmts.reserve(n.step_stmts.size());
          for (const StmtPtr& s : n.step_stmts) {
            out.step_stmts.push_back(CloneStmt(s.get()));
          }
          out.body = CloneStmt(n.body.get());
          return out;
        } else if constexpr (std::is_same_v<T, ForeachStmt>) {
          return ForeachStmt{
              .array_expr = CloneExpr(n.array_expr.get()),
              .loop_vars = n.loop_vars,
              .body = CloneStmt(n.body.get()),
          };
        } else if constexpr (std::is_same_v<T, WhileStmt>) {
          return WhileStmt{
              .is_do_while = n.is_do_while,
              .cond = CloneExpr(n.cond.get()),
              .body = CloneStmt(n.body.get()),
          };
        } else if constexpr (std::is_same_v<T, RepeatStmt>) {
          return RepeatStmt{
              .count = CloneExpr(n.count.get()),
              .body = CloneStmt(n.body.get()),
          };
        } else if constexpr (std::is_same_v<T, ForeverStmt>) {
          return ForeverStmt{.body = CloneStmt(n.body.get())};
        } else if constexpr (std::is_same_v<T, DelayStmt>) {
          return DelayStmt{
              .delay = CloneExpr(n.delay.get()),
              .body = CloneStmt(n.body.get()),
          };
        } else if constexpr (std::is_same_v<T, EventCtrlStmt>) {
          return EventCtrlStmt{
              .control = CloneEventControl(n.control),
              .body = CloneStmt(n.body.get()),
          };
        } else if constexpr (std::is_same_v<T, WaitStmt>) {
          return WaitStmt{
              .is_wait_fork = n.is_wait_fork,
              .cond = CloneExpr(n.cond.get()),
              .body = CloneStmt(n.body.get()),
          };
        } else if constexpr (std::is_same_v<T, WaitOrderStmt>) {
          std::vector<ExprPtr> events;
          events.reserve(n.events.size());
          for (const ExprPtr& ev : n.events) {
            events.push_back(CloneExpr(ev.get()));
          }
          return WaitOrderStmt{
              .events = std::move(events),
              .pass_stmt = CloneStmt(n.pass_stmt.get()),
              .fail_stmt = CloneStmt(n.fail_stmt.get()),
          };
        } else if constexpr (std::is_same_v<T, ExpectStmt>) {
          return ExpectStmt{
              .prop = n.prop != nullptr ? std::make_unique<SvaPropertyExpr>() : nullptr,
              .pass_stmt = CloneStmt(n.pass_stmt.get()),
              .fail_stmt = CloneStmt(n.fail_stmt.get()),
          };
        } else if constexpr (std::is_same_v<T, CheckerInstStmt>) {
          std::vector<std::pair<std::string, ExprPtr>> conns;
          conns.reserve(n.port_conns.size());
          for (const auto& [pname, pe] : n.port_conns) {
            conns.emplace_back(pname, CloneExpr(pe.get()));
          }
          return CheckerInstStmt{
              .checker_name = n.checker_name,
              .inst_name = n.inst_name,
              .port_conns = std::move(conns),
          };
        } else if constexpr (std::is_same_v<T, TriggerStmt>) {
          return TriggerStmt{
              .non_blocking = n.non_blocking,
              .delay = CloneExpr(n.delay.get()),
              .event_expr = CloneExpr(n.event_expr.get()),
          };
        } else if constexpr (std::is_same_v<T, CycleDelayStmt>) {
          return CycleDelayStmt{
              .cycles = CloneExpr(n.cycles.get()),
              .body = CloneStmt(n.body.get()),
          };
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
          return ReturnStmt{.value = CloneExpr(n.value.get())};
        } else if constexpr (std::is_same_v<T, ImmediateAssertStmt>) {
          return ImmediateAssertStmt{
              .label = n.label,
              .cond = CloneExpr(n.cond.get()),
              .pass_stmt = CloneStmt(n.pass_stmt.get()),
              .fail_stmt = CloneStmt(n.fail_stmt.get()),
              .kind = n.kind,
              .defer_kind = n.defer_kind,
          };
        }
      },
      stmt->node);
  return std::make_unique<Stmt>(
      Stmt{.node = std::move(node), .loc = stmt->loc, .span = stmt->span});
}

[[nodiscard]] NamedConn CloneNamedConn(const NamedConn& nc) {
  return NamedConn{
      .is_wildcard = nc.is_wildcard,
      .is_unconnected = nc.is_unconnected,
      .port_name = nc.port_name,
      .expr = CloneExpr(nc.expr.get()),
  };
}

[[nodiscard]] ModuleInstDecl CloneModuleInstDecl(const ModuleInstDecl& mi) {
  ModuleInstDecl out;
  out.module_type = mi.module_type;
  out.inst_name = mi.inst_name;
  if (mi.array_range.has_value()) {
    out.array_range = CloneRangeDim(*mi.array_range);
  }
  out.param_overrides.reserve(mi.param_overrides.size());
  for (const NamedConn& c : mi.param_overrides) {
    out.param_overrides.push_back(CloneNamedConn(c));
  }
  out.port_conns.reserve(mi.port_conns.size());
  for (const NamedConn& c : mi.port_conns) {
    out.port_conns.push_back(CloneNamedConn(c));
  }
  out.loc = mi.loc;
  return out;
}

[[nodiscard]] ConstraintDecl CloneConstraintDecl(const ConstraintDecl& cd) {
  ConstraintDecl out;
  out.class_scope = cd.class_scope;
  out.name = cd.name;
  out.is_static = cd.is_static;
  out.is_extern = cd.is_extern;
  out.is_soft = cd.is_soft;
  out.override_specs = cd.override_specs;
  out.items.reserve(cd.items.size());
  for (const AstConstraintItem& ci : cd.items) {
    out.items.push_back(CloneConstraintItem(ci));
  }
  out.loc = cd.loc;
  return out;
}

[[nodiscard]] AstBinRange CloneBinRange(const AstBinRange& r) {
  return AstBinRange{
      .low = CloneExpr(r.low.get()),
      .high = CloneExpr(r.high.get()),
      .is_range = r.is_range,
      .is_open_low = r.is_open_low,
      .is_open_high = r.is_open_high,
  };
}

[[nodiscard]] AstCrossSelectExprPtr CloneCrossSelectExpr(const AstCrossSelectExpr* sel) {
  if (sel == nullptr) {
    return nullptr;
  }
  auto node = std::visit(
      [](const auto& n) -> std::variant<AstCrossBinsof, AstCrossNot, AstCrossBinOp> {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, AstCrossBinsof>) {
          AstCrossBinsof out;
          out.coverpoint = n.coverpoint;
          out.bin_name = n.bin_name;
          out.has_intersect = n.has_intersect;
          out.intersect_ranges.reserve(n.intersect_ranges.size());
          for (const AstBinRange& r : n.intersect_ranges) {
            out.intersect_ranges.push_back(CloneBinRange(r));
          }
          return out;
        } else if constexpr (std::is_same_v<T, AstCrossNot>) {
          return AstCrossNot{.operand = CloneCrossSelectExpr(n.operand.get())};
        } else if constexpr (std::is_same_v<T, AstCrossBinOp>) {
          return AstCrossBinOp{
              .is_or = n.is_or,
              .lhs = CloneCrossSelectExpr(n.lhs.get()),
              .rhs = CloneCrossSelectExpr(n.rhs.get()),
          };
        }
      },
      sel->node);
  return std::make_unique<AstCrossSelectExpr>(AstCrossSelectExpr{.node = std::move(node)});
}

[[nodiscard]] CovergroupDecl CloneCovergroupDecl(const CovergroupDecl& cg) {
  CovergroupDecl out;
  out.name = cg.name;
  out.is_extends = cg.is_extends;
  out.args.reserve(cg.args.size());
  for (const SubprogramArg& a : cg.args) {
    out.args.push_back(CloneSubprogramArg(a));
  }
  out.sample_args.reserve(cg.sample_args.size());
  for (const SubprogramArg& a : cg.sample_args) {
    out.sample_args.push_back(CloneSubprogramArg(a));
  }
  out.event = CloneOptEventControl(cg.event);
  out.options.reserve(cg.options.size());
  for (const AstCovOptionAssign& o : cg.options) {
    out.options.push_back(AstCovOptionAssign{
        .is_type_option = o.is_type_option,
        .name = o.name,
        .value = CloneExpr(o.value.get()),
        .loc = o.loc,
    });
  }
  out.typedefs.reserve(cg.typedefs.size());
  for (const TypedefDecl& td : cg.typedefs) {
    out.typedefs.push_back(CloneTypedefDecl(td));
  }
  out.functions.reserve(cg.functions.size());
  for (const SubprogramDecl& f : cg.functions) {
    out.functions.push_back(CloneSubprogramDecl(f));
  }
  out.coverpoints.reserve(cg.coverpoints.size());
  for (const AstCoverpointDecl& cp : cg.coverpoints) {
    AstCoverpointDecl cp_out;
    cp_out.name = cp.name;
    cp_out.expr = CloneExpr(cp.expr.get());
    cp_out.iff_expr = CloneExpr(cp.iff_expr.get());
    cp_out.bins.reserve(cp.bins.size());
    for (const AstBinDecl& b : cp.bins) {
      AstBinDecl b_out;
      b_out.name = b.name;
      b_out.kind = b.kind;
      b_out.is_wildcard = b.is_wildcard;
      b_out.fixed_count = CloneExpr(b.fixed_count.get());
      b_out.ranges.reserve(b.ranges.size());
      for (const AstBinRange& r : b.ranges) {
        b_out.ranges.push_back(CloneBinRange(r));
      }
      b_out.set_expr = CloneExpr(b.set_expr.get());
      b_out.transitions.reserve(b.transitions.size());
      for (const auto& tseq : b.transitions) {
        std::vector<AstTransStep> seq_out;
        seq_out.reserve(tseq.size());
        for (const AstTransStep& ts : tseq) {
          AstTransStep ts_out;
          ts_out.values.reserve(ts.values.size());
          for (const AstBinRange& r : ts.values) {
            ts_out.values.push_back(CloneBinRange(r));
          }
          ts_out.repeat_kind = ts.repeat_kind;
          ts_out.min_rep = CloneExpr(ts.min_rep.get());
          ts_out.max_rep = CloneExpr(ts.max_rep.get());
          seq_out.push_back(std::move(ts_out));
        }
        b_out.transitions.push_back(std::move(seq_out));
      }
      b_out.with_expr = CloneExpr(b.with_expr.get());
      b_out.iff_expr = CloneExpr(b.iff_expr.get());
      b_out.loc = b.loc;
      cp_out.bins.push_back(std::move(b_out));
    }
    cp_out.options.reserve(cp.options.size());
    for (const AstCovOptionAssign& o : cp.options) {
      cp_out.options.push_back(AstCovOptionAssign{
          .is_type_option = o.is_type_option,
          .name = o.name,
          .value = CloneExpr(o.value.get()),
          .loc = o.loc,
      });
    }
    cp_out.loc = cp.loc;
    out.coverpoints.push_back(std::move(cp_out));
  }
  out.crosses.reserve(cg.crosses.size());
  for (const AstCrossDecl& cr : cg.crosses) {
    AstCrossDecl cr_out;
    cr_out.name = cr.name;
    cr_out.coverpoints = cr.coverpoints;
    cr_out.iff_expr = CloneExpr(cr.iff_expr.get());
    cr_out.bins.reserve(cr.bins.size());
    for (const AstCrossBinDecl& cb : cr.bins) {
      cr_out.bins.push_back(AstCrossBinDecl{
          .name = cb.name,
          .kind = cb.kind,
          .select = CloneCrossSelectExpr(cb.select.get()),
          .select_expr = CloneExpr(cb.select_expr.get()),
          .with_expr = CloneExpr(cb.with_expr.get()),
          .matches_expr = CloneExpr(cb.matches_expr.get()),
          .iff_expr = CloneExpr(cb.iff_expr.get()),
          .loc = cb.loc,
      });
    }
    cr_out.options.reserve(cr.options.size());
    for (const AstCovOptionAssign& o : cr.options) {
      cr_out.options.push_back(AstCovOptionAssign{
          .is_type_option = o.is_type_option,
          .name = o.name,
          .value = CloneExpr(o.value.get()),
          .loc = o.loc,
      });
    }
    cr_out.typedefs.reserve(cr.typedefs.size());
    for (const TypedefDecl& td : cr.typedefs) {
      cr_out.typedefs.push_back(CloneTypedefDecl(td));
    }
    cr_out.functions.reserve(cr.functions.size());
    for (const SubprogramDecl& f : cr.functions) {
      cr_out.functions.push_back(CloneSubprogramDecl(f));
    }
    cr_out.loc = cr.loc;
    out.crosses.push_back(std::move(cr_out));
  }
  out.loc = cg.loc;
  return out;
}

[[nodiscard]] ClassDecl CloneClassDecl(const ClassDecl& cls) {
  ClassDecl out;
  out.name = cls.name;
  out.base_name = cls.base_name;
  out.base_param_args = CloneClassParamArgs(cls.base_param_args);
  out.is_virtual = cls.is_virtual;
  out.is_interface_class = cls.is_interface_class;
  out.override_specs = cls.override_specs;
  out.extra_bases.reserve(cls.extra_bases.size());
  for (const ClassBaseRef& br : cls.extra_bases) {
    out.extra_bases.push_back(ClassBaseRef{
        .name = br.name,
        .param_args = CloneClassParamArgs(br.param_args),
        .loc = br.loc,
    });
  }
  out.implements_list.reserve(cls.implements_list.size());
  for (const ClassBaseRef& br : cls.implements_list) {
    out.implements_list.push_back(ClassBaseRef{
        .name = br.name,
        .param_args = CloneClassParamArgs(br.param_args),
        .loc = br.loc,
    });
  }
  out.imports = cls.imports;
  out.params.reserve(cls.params.size());
  for (const ParamDecl& p : cls.params) {
    out.params.push_back(CloneParamDecl(p));
  }
  out.local_params.reserve(cls.local_params.size());
  for (const ParamDecl& lp : cls.local_params) {
    out.local_params.push_back(CloneParamDecl(lp));
  }
  out.typedefs.reserve(cls.typedefs.size());
  for (const TypedefDecl& td : cls.typedefs) {
    out.typedefs.push_back(CloneTypedefDecl(td));
  }
  out.fields.reserve(cls.fields.size());
  for (const VarDecl& f : cls.fields) {
    out.fields.push_back(CloneVarDecl(f));
  }
  out.methods.reserve(cls.methods.size());
  for (const SubprogramDecl& m : cls.methods) {
    out.methods.push_back(CloneSubprogramDecl(m));
  }
  out.constraints.reserve(cls.constraints.size());
  for (const ConstraintDecl& c : cls.constraints) {
    out.constraints.push_back(CloneConstraintDecl(c));
  }
  out.covergroups.reserve(cls.covergroups.size());
  for (const CovergroupDecl& cg : cls.covergroups) {
    out.covergroups.push_back(CloneCovergroupDecl(cg));
  }
  out.nested_classes.reserve(cls.nested_classes.size());
  for (const ClassDecl& nested : cls.nested_classes) {
    out.nested_classes.push_back(CloneClassDecl(nested));
  }
  out.loc = cls.loc;
  out.span = cls.span;
  return out;
}

[[nodiscard]] SvaSeqExprPtr CloneSvaSeqExpr(const SvaSeqExpr* seq) {
  if (seq == nullptr) {
    return nullptr;
  }
  auto out = std::make_unique<SvaSeqExpr>();
  out->kind = seq->kind;
  out->expr = CloneExpr(seq->expr.get());
  out->lhs = CloneSvaSeqExpr(seq->lhs.get());
  out->rhs = CloneSvaSeqExpr(seq->rhs.get());
  out->min_val = seq->min_val;
  out->max_val = seq->max_val;
  out->min_expr = CloneExpr(seq->min_expr.get());
  out->max_expr = CloneExpr(seq->max_expr.get());
  out->repeat_kind = seq->repeat_kind;
  out->match_items.reserve(seq->match_items.size());
  for (const SvaLocalAssignAst& mi : seq->match_items) {
    out->match_items.push_back(SvaLocalAssignAst{
        .var_name = mi.var_name,
        .compound_op = mi.compound_op,
        .rhs = CloneExpr(mi.rhs.get()),
        .loc = mi.loc,
    });
  }
  out->loc = seq->loc;
  return out;
}

[[nodiscard]] SvaPropExprPtr CloneSvaPropExpr(const SvaPropExpr* prop) {
  if (prop == nullptr) {
    return nullptr;
  }
  auto out = std::make_unique<SvaPropExpr>();
  out->kind = prop->kind;
  out->is_strong = prop->is_strong;
  out->has_explicit_strength = prop->has_explicit_strength;
  out->has_range = prop->has_range;
  out->range_min = prop->range_min;
  out->range_max = prop->range_max;
  out->range_min_expr = CloneExpr(prop->range_min_expr.get());
  out->range_max_expr = CloneExpr(prop->range_max_expr.get());
  out->seq = CloneSvaSeqExpr(prop->seq.get());
  out->cond = CloneExpr(prop->cond.get());
  out->lhs = CloneSvaPropExpr(prop->lhs.get());
  out->rhs = CloneSvaPropExpr(prop->rhs.get());
  out->loc = prop->loc;
  return out;
}

[[nodiscard]] SvaSeqStep CloneSvaSeqStep(const SvaSeqStep& st) {
  SvaSeqStep out;
  out.min_delay = st.min_delay;
  out.max_delay = st.max_delay;
  out.min_delay_expr = CloneExpr(st.min_delay_expr.get());
  out.max_delay_expr = CloneExpr(st.max_delay_expr.get());
  out.expr = CloneExpr(st.expr.get());
  out.seq_ref = st.seq_ref;
  out.seq_args.reserve(st.seq_args.size());
  for (const ExprPtr& a : st.seq_args) {
    out.seq_args.push_back(CloneExpr(a.get()));
  }
  return out;
}

[[nodiscard]] SvaPropertyExpr CloneSvaPropertyExpr(const SvaPropertyExpr& p) {
  SvaPropertyExpr out;
  out.clock_event = CloneOptEventControl(p.clock_event);
  out.disable_iff = CloneExpr(p.disable_iff.get());
  out.ref_name = p.ref_name;
  out.ref_args.reserve(p.ref_args.size());
  for (const ExprPtr& a : p.ref_args) {
    out.ref_args.push_back(CloneExpr(a.get()));
  }
  out.implication = p.implication;
  out.antecedent.reserve(p.antecedent.size());
  for (const SvaSeqStep& st : p.antecedent) {
    out.antecedent.push_back(CloneSvaSeqStep(st));
  }
  out.consequent.reserve(p.consequent.size());
  for (const SvaSeqStep& st : p.consequent) {
    out.consequent.push_back(CloneSvaSeqStep(st));
  }
  out.root_prop = CloneSvaPropExpr(p.root_prop.get());
  out.root_seq = CloneSvaSeqExpr(p.root_seq.get());
  return out;
}

[[nodiscard]] ModuleItem CloneModuleItem(const ModuleItem& item) {
  ModuleItemVariant node = std::visit(
      [](const auto& n) -> ModuleItemVariant {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ParamDecl>) {
          return CloneParamDecl(n);
        } else if constexpr (std::is_same_v<T, VarDecl>) {
          return CloneVarDecl(n);
        } else if constexpr (std::is_same_v<T, TypedefDecl>) {
          return CloneTypedefDecl(n);
        } else if constexpr (std::is_same_v<T, ImportDecl> ||
                             std::is_same_v<T, PackageExportDecl> ||
                             std::is_same_v<T, GenvarDecl> || std::is_same_v<T, ModportDecl>) {
          return n;
        } else if constexpr (std::is_same_v<T, AliasDecl>) {
          AliasDecl out;
          out.nets.reserve(n.nets.size());
          for (const ExprPtr& net : n.nets) {
            out.nets.push_back(CloneExpr(net.get()));
          }
          out.loc = n.loc;
          return out;
        } else if constexpr (std::is_same_v<T, DefaultDisableIffDecl>) {
          return DefaultDisableIffDecl{.cond = CloneExpr(n.cond.get()), .loc = n.loc};
        } else if constexpr (std::is_same_v<T, ElabSeverityDecl>) {
          ElabSeverityDecl out;
          out.severity = n.severity;
          out.args.reserve(n.args.size());
          for (const ExprPtr& arg : n.args) {
            out.args.push_back(CloneExpr(arg.get()));
          }
          out.loc = n.loc;
          return out;
        } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
          return CloneSubprogramDecl(n);
        } else if constexpr (std::is_same_v<T, DpiImportDecl>) {
          DpiImportDecl out;
          out.is_export = n.is_export;
          out.is_task = n.is_task;
          out.is_context = n.is_context;
          out.is_pure = n.is_pure;
          out.spec_string = n.spec_string;
          out.c_name = n.c_name;
          out.sv_name = n.sv_name;
          out.return_type = CloneDataType(n.return_type);
          out.args.reserve(n.args.size());
          for (const SubprogramArg& a : n.args) {
            out.args.push_back(CloneSubprogramArg(a));
          }
          out.loc = n.loc;
          return out;
        } else if constexpr (std::is_same_v<T, ProcessDecl>) {
          return ProcessDecl{.kind = n.kind, .body = CloneStmt(n.body.get()), .loc = n.loc};
        } else if constexpr (std::is_same_v<T, ContinuousAssignDecl>) {
          return ContinuousAssignDecl{
              .lhs = CloneExpr(n.lhs.get()),
              .rhs = CloneExpr(n.rhs.get()),
              .delay = CloneExpr(n.delay.get()),
              .loc = n.loc,
          };
        } else if constexpr (std::is_same_v<T, GateInstDecl>) {
          GateInstDecl out;
          out.kind = n.kind;
          out.primitive_kw = n.primitive_kw;
          out.inst_name = n.inst_name;
          if (n.array_range.has_value()) {
            out.array_range = CloneRangeDim(*n.array_range);
          }
          out.terminals.reserve(n.terminals.size());
          for (const ExprPtr& t : n.terminals) {
            out.terminals.push_back(CloneExpr(t.get()));
          }
          out.loc = n.loc;
          return out;
        } else if constexpr (std::is_same_v<T, ModuleInstDecl>) {
          return CloneModuleInstDecl(n);
        } else if constexpr (std::is_same_v<T, BindDecl>) {
          return BindDecl{
              .target_scope = n.target_scope,
              .target_instances = n.target_instances,
              .inst = CloneModuleInstDecl(n.inst),
              .loc = n.loc,
          };
        } else if constexpr (std::is_same_v<T, DefparamDecl>) {
          DefparamDecl out;
          out.loc = n.loc;
          out.overrides.reserve(n.overrides.size());
          for (const DefparamOverride& ov : n.overrides) {
            out.overrides.push_back(DefparamOverride{
                .target_path = ov.target_path,
                .value = CloneExpr(ov.value.get()),
                .loc = ov.loc,
            });
          }
          return out;
        } else if constexpr (std::is_same_v<T, GenerateIfDecl>) {
          GenerateIfDecl out;
          out.cond = CloneExpr(n.cond.get());
          out.then_label = n.then_label;
          out.then_items.reserve(n.then_items.size());
          for (const ModuleItem& sub : n.then_items) {
            out.then_items.push_back(CloneModuleItem(sub));
          }
          out.else_label = n.else_label;
          out.else_items.reserve(n.else_items.size());
          for (const ModuleItem& sub : n.else_items) {
            out.else_items.push_back(CloneModuleItem(sub));
          }
          out.loc = n.loc;
          return out;
        } else if constexpr (std::is_same_v<T, GenerateForDecl>) {
          GenerateForDecl out;
          out.var_name = n.var_name;
          out.init_expr = CloneExpr(n.init_expr.get());
          out.cond_expr = CloneExpr(n.cond_expr.get());
          out.step_expr = CloneExpr(n.step_expr.get());
          out.block_label = n.block_label;
          out.body_items.reserve(n.body_items.size());
          for (const ModuleItem& sub : n.body_items) {
            out.body_items.push_back(CloneModuleItem(sub));
          }
          out.loc = n.loc;
          return out;
        } else if constexpr (std::is_same_v<T, ClockingDecl>) {
          ClockingDecl out;
          out.is_default = n.is_default;
          out.is_global = n.is_global;
          out.is_default_ref = n.is_default_ref;
          out.default_ref_scope = n.default_ref_scope;
          out.name = n.name;
          out.event = CloneEventControl(n.event);
          out.default_input_skew = n.default_input_skew;
          out.default_output_skew = n.default_output_skew;
          out.signals.reserve(n.signals.size());
          for (const ClockingSignalDecl& cs : n.signals) {
            out.signals.push_back(ClockingSignalDecl{
                .dir = cs.dir,
                .skew_text = cs.skew_text,
                .out_skew_text = cs.out_skew_text,
                .name = cs.name,
                .target_expr = CloneExpr(cs.target_expr.get()),
            });
          }
          out.loc = n.loc;
          return out;
        } else if constexpr (std::is_same_v<T, ClassDecl>) {
          return CloneClassDecl(n);
        } else if constexpr (std::is_same_v<T, ConstraintDecl>) {
          return CloneConstraintDecl(n);
        } else if constexpr (std::is_same_v<T, CovergroupDecl>) {
          return CloneCovergroupDecl(n);
        } else if constexpr (std::is_same_v<T, SvaNamedDecl>) {
          SvaNamedDecl out;
          out.is_sequence = n.is_sequence;
          out.name = n.name;
          out.formal_args = n.formal_args;
          out.local_vars.reserve(n.local_vars.size());
          for (const VarDecl& v : n.local_vars) {
            out.local_vars.push_back(CloneVarDecl(v));
          }
          out.body = CloneSvaPropertyExpr(n.body);
          out.loc = n.loc;
          return out;
        } else if constexpr (std::is_same_v<T, ConcurrentAssertDecl>) {
          return ConcurrentAssertDecl{
              .kind = n.kind,
              .label = n.label,
              .prop = CloneSvaPropertyExpr(n.prop),
              .pass_stmt = CloneStmt(n.pass_stmt.get()),
              .fail_stmt = CloneStmt(n.fail_stmt.get()),
              .loc = n.loc,
          };
        } else if constexpr (std::is_same_v<T, SpecifyBlockDecl>) {
          SpecifyBlockDecl out;
          out.loc = n.loc;
          out.timing_checks.reserve(n.timing_checks.size());
          for (const TimingCheckDecl& tc : n.timing_checks) {
            TimingCheckDecl c;
            c.kind = tc.kind;
            c.reference_event = tc.reference_event;
            c.data_event = tc.data_event;
            c.limit1 = CloneExpr(tc.limit1.get());
            c.limit2 = CloneExpr(tc.limit2.get());
            c.notifier = tc.notifier;
            c.notifier_loc = tc.notifier_loc;
            c.timestamp_condition = tc.timestamp_condition;
            c.timecheck_condition = tc.timecheck_condition;
            c.delayed_reference = tc.delayed_reference;
            c.delayed_reference_loc = tc.delayed_reference_loc;
            c.delayed_data = tc.delayed_data;
            c.delayed_data_loc = tc.delayed_data_loc;
            c.loc = tc.loc;
            out.timing_checks.push_back(std::move(c));
          }
          return out;
        } else if constexpr (std::is_same_v<T, NonAnsiPortRef>) {
          return NonAnsiPortRef{.port_index = n.port_index};
        }
      },
      item.node);
  return ModuleItem{.node = std::move(node), .loc = item.loc};
}

[[nodiscard]] PackageDecl ClonePackageDecl(const PackageDecl& pkg) {
  PackageDecl out;
  out.is_automatic = pkg.is_automatic;
  out.name = pkg.name;
  out.items.reserve(pkg.items.size());
  for (const ModuleItem& mi : pkg.items) {
    out.items.push_back(CloneModuleItem(mi));
  }
  out.loc = pkg.loc;
  out.span = pkg.span;
  return out;
}

[[nodiscard]] ModuleDecl CloneModuleDecl(const ModuleDecl& mod) {
  ModuleDecl out;
  out.is_interface = mod.is_interface;
  out.is_program = mod.is_program;
  out.is_checker = mod.is_checker;
  out.is_primitive = mod.is_primitive;
  out.is_nested = mod.is_nested;
  out.is_automatic = mod.is_automatic;
  out.has_non_ansi_ports = mod.has_non_ansi_ports;
  out.has_param_port_list = mod.has_param_port_list;
  out.name = mod.name;
  out.params.reserve(mod.params.size());
  for (const ParamDecl& p : mod.params) {
    out.params.push_back(CloneParamDecl(p));
  }
  out.ports.reserve(mod.ports.size());
  for (const PortDecl& port : mod.ports) {
    out.ports.push_back(ClonePortDecl(port));
  }
  out.items.reserve(mod.items.size());
  for (const ModuleItem& mi : mod.items) {
    out.items.push_back(CloneModuleItem(mi));
  }
  out.loc = mod.loc;
  out.span = mod.span;
  return out;
}

[[nodiscard]] CompilationUnit MergeArtifactsIntoUnit(
    const std::vector<std::shared_ptr<const ParsedUnitArtifact>>& artifacts) {
  CompilationUnit merged;
  for (const auto& art : artifacts) {
    if (art == nullptr) {
      continue;
    }
    const CompilationUnit& cu = art->unit;
    for (const PackageDecl& pkg : cu.packages) {
      merged.packages.push_back(ClonePackageDecl(pkg));
    }
    for (const ModuleDecl& mod : cu.modules) {
      merged.modules.push_back(CloneModuleDecl(mod));
    }
    for (const ModuleItem& ui : cu.unit_items) {
      merged.unit_items.push_back(CloneModuleItem(ui));
    }
    for (const ConfigDecl& cfg : cu.configs) {
      merged.configs.push_back(cfg);
    }
  }
  return merged;
}

}  // namespace ast_clone

// =============================================================================
// 2. Canonical Design Fingerprint
// =============================================================================

[[nodiscard]] uint64_t HashStr(uint64_t seed, std::string_view s) noexcept {
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(s.size()));
  return sv::query::HashCombine(seed, sv::Fnv1a64(s));
}

[[nodiscard]] uint64_t HashLogic4(uint64_t seed, const sv::Logic4& v) noexcept {
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(v.Width()));
  seed = sv::query::HashCombine(seed, v.IsSigned() ? 1ULL : 0ULL);
  for (const uint32_t w : v.ValWords()) {
    seed = sv::query::HashCombine(seed, static_cast<uint64_t>(w));
  }
  for (const uint32_t w : v.XzWords()) {
    seed = sv::query::HashCombine(seed, static_cast<uint64_t>(w));
  }
  return seed;
}

[[nodiscard]] uint64_t HashConstValue(uint64_t seed, const sv::sema::ConstValue& cv) noexcept {
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(cv.index()));
  std::visit(
      [&](const auto& val) {
        using T = std::decay_t<decltype(val)>;
        if constexpr (std::is_same_v<T, sv::Logic4>) {
          seed = HashLogic4(seed, val);
        } else if constexpr (std::is_same_v<T, std::string>) {
          seed = HashStr(seed, val);
        } else if constexpr (std::is_same_v<T, double>) {
          uint64_t bits = 0ULL;
          std::memcpy(&bits, &val, sizeof(bits));
          seed = sv::query::HashCombine(seed, bits);
        } else if constexpr (std::is_same_v<T, sv::sema::UnboundedConst>) {
          seed = sv::query::HashCombine(seed, 0xD011A4ULL);
        }
      },
      cv);
  return seed;
}

[[nodiscard]] uint64_t HashUnpackedDims(
    uint64_t seed, const std::vector<sv::sema::ResolvedUnpackedDim>& dims) noexcept {
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(dims.size()));
  for (const auto& d : dims) {
    seed = sv::query::HashCombine(seed, static_cast<uint64_t>(d.kind));
    seed = sv::query::HashCombine(seed, static_cast<uint64_t>(static_cast<uint32_t>(d.left)));
    seed = sv::query::HashCombine(seed, static_cast<uint64_t>(static_cast<uint32_t>(d.right)));
    seed = sv::query::HashCombine(seed, static_cast<uint64_t>(d.count));
    seed = HashStr(seed, d.assoc_key_type);
  }
  return seed;
}

[[nodiscard]] uint64_t HashResolvedType(uint64_t seed, const sv::sema::ResolvedType& rt) noexcept {
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(rt.kind));
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(rt.net_kind));
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(rt.width));
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(static_cast<uint32_t>(rt.msb)));
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(static_cast<uint32_t>(rt.lsb)));
  const uint64_t flags = (rt.is_signed ? 1ULL : 0ULL) | (rt.is_packed ? 2ULL : 0ULL) |
                         (rt.four_state ? 4ULL : 0ULL) | (rt.is_union ? 8ULL : 0ULL) |
                         (rt.is_tagged_union ? 16ULL : 0ULL);
  seed = sv::query::HashCombine(seed, flags);
  seed = HashStr(seed, rt.type_name);
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(rt.struct_fields.size()));
  for (const auto& sf : rt.struct_fields) {
    seed = HashStr(seed, sf.name);
    seed = sv::query::HashCombine(seed, static_cast<uint64_t>(sf.lsb_offset));
    seed = sv::query::HashCombine(seed, static_cast<uint64_t>(sf.width));
    seed = sv::query::HashCombine(seed, sf.is_signed ? 1ULL : 0ULL);
  }
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(rt.enum_members.size()));
  for (const auto& [ename, eval] : rt.enum_members) {
    seed = HashStr(seed, ename);
    seed = HashLogic4(seed, eval);
  }
  return seed;
}

[[nodiscard]] uint64_t HashInstanceRecursive(uint64_t seed,
                                             const sv::sema::ElaboratedInstance& inst) {
  seed = HashStr(seed, inst.full_path);
  seed = HashStr(seed, inst.module_name);
  const uint64_t kind_flags = (inst.is_interface ? 1ULL : 0ULL) | (inst.is_program ? 2ULL : 0ULL) |
                              (inst.is_checker ? 4ULL : 0ULL);
  seed = sv::query::HashCombine(seed, kind_flags);

  // Ports: (name, dir, width, is_signed, full resolved type, unpacked dims).
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(inst.Ports().size()));
  for (const auto& p : inst.Ports()) {
    seed = HashStr(seed, p.name);
    seed = sv::query::HashCombine(seed, static_cast<uint64_t>(p.port_dir));
    seed = sv::query::HashCombine(seed, static_cast<uint64_t>(p.type.width));
    seed = sv::query::HashCombine(seed, p.type.is_signed ? 1ULL : 0ULL);
    seed = HashResolvedType(seed, p.type);
    seed = HashUnpackedDims(seed, p.unpacked_dims);
  }

  // Signals: (name, width, net_kind, full resolved type, unpacked dims).
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(inst.Signals().size()));
  for (const auto& s : inst.Signals()) {
    seed = HashStr(seed, s.name);
    seed = sv::query::HashCombine(seed, static_cast<uint64_t>(s.type.width));
    seed = sv::query::HashCombine(seed, static_cast<uint64_t>(s.type.net_kind));
    seed = HashResolvedType(seed, s.type);
    seed = HashUnpackedDims(seed, s.unpacked_dims);
  }

  const sv::sema::UnitScopeTables* unit_scope = inst.UnitScope();

  // Parameters (sorted deterministically by parameter name, including inherited `$unit`).
  std::vector<std::string> param_keys;
  param_keys.reserve(inst.Params().size() +
                     (unit_scope != nullptr ? unit_scope->params.size() : 0u));
  for (const auto& [k, _] : inst.Params()) {
    param_keys.push_back(k);
  }
  if (unit_scope != nullptr) {
    for (const auto& [k, _] : unit_scope->params) {
      if (!inst.Params().contains(k)) {
        param_keys.push_back(k);
      }
    }
  }
  std::ranges::sort(param_keys);
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(param_keys.size()));
  for (const std::string& k : param_keys) {
    seed = HashStr(seed, k);
    seed = HashConstValue(seed, *inst.FindParam(k));
  }

  // Aggregate parameters (sorted by name, including inherited `$unit`).
  std::vector<std::string> agg_keys;
  agg_keys.reserve(inst.AggregateParams().size() +
                   (unit_scope != nullptr ? unit_scope->aggregate_params.size() : 0u));
  for (const auto& [k, _] : inst.AggregateParams()) {
    agg_keys.push_back(k);
  }
  if (unit_scope != nullptr) {
    for (const auto& [k, _] : unit_scope->aggregate_params) {
      if (!inst.AggregateParams().contains(k)) {
        agg_keys.push_back(k);
      }
    }
  }
  std::ranges::sort(agg_keys);
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(agg_keys.size()));
  for (const std::string& k : agg_keys) {
    seed = HashStr(seed, k);
    const auto* ptr = inst.FindAggregateParam(k);
    seed =
        sv::query::HashCombine(seed, (ptr != nullptr && *ptr != nullptr) ? (*ptr)->Hash() : 0ULL);
  }

  // Local typedefs & enum constants (sorted by name, including inherited `$unit`).
  std::vector<std::string> td_keys;
  td_keys.reserve(inst.Typedefs().size() +
                  (unit_scope != nullptr ? unit_scope->typedefs.size() : 0u));
  for (const auto& [k, _] : inst.Typedefs()) {
    td_keys.push_back(k);
  }
  if (unit_scope != nullptr) {
    for (const auto& [k, _] : unit_scope->typedefs) {
      if (!inst.Typedefs().contains(k)) {
        td_keys.push_back(k);
      }
    }
  }
  std::ranges::sort(td_keys);
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(td_keys.size()));
  for (const std::string& k : td_keys) {
    seed = HashStr(seed, k);
    seed = HashResolvedType(seed, *inst.FindTypedef(k));
  }

  std::vector<std::string> enum_keys;
  enum_keys.reserve(inst.EnumConstants().size() +
                    (unit_scope != nullptr ? unit_scope->enum_constants.size() : 0u));
  for (const auto& [k, _] : inst.EnumConstants()) {
    enum_keys.push_back(k);
  }
  if (unit_scope != nullptr) {
    for (const auto& [k, _] : unit_scope->enum_constants) {
      if (!inst.EnumConstants().contains(k)) {
        enum_keys.push_back(k);
      }
    }
  }
  std::ranges::sort(enum_keys);
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(enum_keys.size()));
  for (const std::string& k : enum_keys) {
    seed = HashStr(seed, k);
    seed = HashLogic4(seed, *inst.FindEnumConstant(k));
  }

  // Behavioral/structural item counts.
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(inst.Processes().size()));
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(inst.Assigns().size()));
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(inst.Gates().size()));
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(inst.Subprograms().size()));
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(inst.ConcurrentAsserts().size()));

  // Children (in elaboration order, hashing full_path recursively).
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(inst.children.size()));
  for (const auto& child : inst.children) {
    seed = HashInstanceRecursive(seed, child);
  }
  return seed;
}

[[nodiscard]] uint64_t ComputeDesignFingerprint(const sv::sema::ElaboratedDesign& elab,
                                                const sv::analysis::AnalysisReport& report) {
  uint64_t h = 14695981039346656037ULL;

  // 1. Hierarchy roots & full elaborated instance tree.
  h = sv::query::HashCombine(h, static_cast<uint64_t>(elab.roots.size()));
  for (const auto& root : elab.roots) {
    h = HashInstanceRecursive(h, root);
  }

  // 2. Package-level elaborated parameters, typedefs, and enums (sorted by package name).
  std::vector<std::string> pkg_names;
  pkg_names.reserve(elab.packages.size());
  for (const auto& [pname, _] : elab.packages) {
    pkg_names.push_back(pname);
  }
  std::ranges::sort(pkg_names);
  h = sv::query::HashCombine(h, static_cast<uint64_t>(pkg_names.size()));
  for (const std::string& pname : pkg_names) {
    h = HashStr(h, pname);
    if (const auto pit = elab.package_params.find(pname); pit != elab.package_params.end()) {
      std::vector<std::string> keys;
      keys.reserve(pit->second.size());
      for (const auto& [k, _] : pit->second) {
        keys.push_back(k);
      }
      std::ranges::sort(keys);
      h = sv::query::HashCombine(h, static_cast<uint64_t>(keys.size()));
      for (const std::string& k : keys) {
        h = HashStr(h, k);
        h = HashConstValue(h, pit->second.at(k));
      }
    }
    if (const auto tit = elab.package_typedefs.find(pname); tit != elab.package_typedefs.end()) {
      std::vector<std::string> keys;
      keys.reserve(tit->second.size());
      for (const auto& [k, _] : tit->second) {
        keys.push_back(k);
      }
      std::ranges::sort(keys);
      h = sv::query::HashCombine(h, static_cast<uint64_t>(keys.size()));
      for (const std::string& k : keys) {
        h = HashStr(h, k);
        h = HashResolvedType(h, tit->second.at(k));
      }
    }
    if (const auto eit = elab.package_enums.find(pname); eit != elab.package_enums.end()) {
      std::vector<std::string> keys;
      keys.reserve(eit->second.size());
      for (const auto& [k, _] : eit->second) {
        keys.push_back(k);
      }
      std::ranges::sort(keys);
      h = sv::query::HashCombine(h, static_cast<uint64_t>(keys.size()));
      for (const std::string& k : keys) {
        h = HashStr(h, k);
        h = HashLogic4(h, eit->second.at(k));
      }
    }
  }

  // 3. Static analysis summary counters & every finding `(code, instance_path, symbol_name)`.
  h = sv::query::HashCombine(h, static_cast<uint64_t>(report.instances_analyzed));
  h = sv::query::HashCombine(h, static_cast<uint64_t>(report.procedures_analyzed));
  h = sv::query::HashCombine(h, static_cast<uint64_t>(report.driver_records));
  h = sv::query::HashCombine(h, static_cast<uint64_t>(report.case_statements_analyzed));
  h = sv::query::HashCombine(h, static_cast<uint64_t>(report.assertions_analyzed));
  h = sv::query::HashCombine(h, static_cast<uint64_t>(report.findings.size()));
  for (const auto& finding : report.findings) {
    h = HashStr(h, finding.code);
    h = sv::query::HashCombine(h, static_cast<uint64_t>(finding.severity));
    h = HashStr(h, finding.instance_path);
    h = HashStr(h, finding.symbol_name);
  }
  return h;
}

void CollectInstancePaths(const sv::sema::ElaboratedInstance& inst, std::vector<std::string>& out) {
  out.push_back(inst.full_path);
  for (const auto& child : inst.children) {
    CollectInstancePaths(child, out);
  }
}

// =============================================================================
// 3. Differential Oracle Mutation Harness
// =============================================================================

struct StepOutcome {
  uint64_t incremental_fp = 0ULL;
  uint64_t clean_fp = 0ULL;
  uint64_t recomp_delta = 0ULL;
  uint64_t cache_hit_delta = 0ULL;
  uint64_t early_cutoff_delta = 0ULL;
  size_t total_instances = 0u;
  size_t total_signals = 0u;
  std::vector<std::string> instance_paths;
  std::unordered_map<std::string, uint64_t> unit_interface_hashes;
  sv::analysis::AnalysisReport report;
  // Snapshot of selected port/signal widths for quick targeted assertions.
  std::unordered_map<std::string, uint32_t> port_widths;
  std::unordered_map<std::string, bool> port_signed;
  std::unordered_map<std::string, uint32_t> signal_widths;
};

void PopulateSignalLookup(const sv::sema::ElaboratedInstance& inst, StepOutcome& out) {
  for (const auto& p : inst.Ports()) {
    const std::string key = inst.full_path + "." + p.name;
    out.port_widths[key] = p.type.width;
    out.port_signed[key] = p.type.is_signed;
  }
  for (const auto& s : inst.Signals()) {
    const std::string key = inst.full_path + "." + s.name;
    out.signal_widths[key] = s.type.width;
  }
  for (const auto& c : inst.children) {
    PopulateSignalLookup(c, out);
  }
}

class DifferentialWorkspaceHarness {
 public:
  DifferentialWorkspaceHarness(sv::query::FilelistResult filelist,
                               std::optional<std::string> top_module)
      : filelist_(std::move(filelist)),
        top_module_(std::move(top_module)),
        inc_driver_(inc_host_) {}

  void SeedFile(std::string path, std::string content,
                sv::Durability durability = sv::Durability::kLow) {
    inc_host_.SetFile(path, content, durability);
    vfs_files_[std::move(path)] = std::make_pair(std::move(content), durability);
  }

  void Initialize() {
    auto st = inc_driver_.LoadFromFilelist(filelist_);
    EXPECT_TRUE(st.has_value());
  }

  std::vector<std::string> ApplyEdit(const std::string& path, std::string content,
                                     sv::Durability durability = sv::Durability::kLow) {
    vfs_files_[path] = std::make_pair(content, durability);
    return inc_driver_.ApplyFileEdit(path, std::move(content), durability);
  }

  [[nodiscard]] StepOutcome VerifyStep(std::string_view step_label, bool count_as_mutation = true) {
    StepOutcome out;

    // -------------------------------------------------------------------------
    // Model A (Incremental): persistent AnalysisHost + WorkspaceDriver (4 threads)
    // -------------------------------------------------------------------------
    const auto stats_before = inc_host_.Stats();
    auto inc_arts = inc_driver_.ParseAll(sv::syntax::WorkspaceParseOptions{.worker_count = 4u});
    const auto stats_after = inc_host_.Stats();
    out.recomp_delta = stats_after.recomputations - stats_before.recomputations;
    out.cache_hit_delta = stats_after.cache_hits - stats_before.cache_hits;
    out.early_cutoff_delta = stats_after.early_cutoffs - stats_before.early_cutoffs;

    EXPECT_TRUE(inc_arts.has_value());
    if (!inc_arts.has_value()) {
      std::fprintf(stderr, "Step '%.*s': incremental ParseAll failed: %s\n",
                   static_cast<int>(step_label.size()), step_label.data(),
                   inc_arts.error().Format().c_str());
      return out;
    }
    for (const auto& art : *inc_arts) {
      if (art->had_errors) {
        std::fprintf(stderr, "Step '%.*s': incremental parse errors in %s\n",
                     static_cast<int>(step_label.size()), step_label.data(), art->path.c_str());
        for (const auto& d : art->diagnostics) {
          std::fprintf(stderr, "  diag [%u]: %s\n", static_cast<unsigned>(d.code),
                       d.message.c_str());
        }
      }
      EXPECT_TRUE(!art->had_errors);
      out.unit_interface_hashes[art->path] = art->interface_hash;
    }

    const sv::syntax::CompilationUnit inc_cu = ast_clone::MergeArtifactsIntoUnit(*inc_arts);
    sv::sema::ElaborateOptions elab_opts;
    elab_opts.top_module = top_module_;
    auto inc_elab = sv::sema::Elaborate(inc_cu, elab_opts);
    EXPECT_TRUE(inc_elab.has_value());
    if (!inc_elab.has_value()) {
      std::fprintf(stderr, "Step '%.*s': incremental Elaborate failed: %s\n",
                   static_cast<int>(step_label.size()), step_label.data(),
                   inc_elab.error().Format().c_str());
      return out;
    }

    sv::analysis::AnalysisManager inc_mgr(sv::analysis::AnalysisOptions{
        .flags = sv::analysis::kAnalysisAll,
        .worker_count = 4u,
    });
    auto inc_rep = inc_mgr.Analyze(*inc_elab);
    EXPECT_TRUE(inc_rep.has_value());
    if (!inc_rep.has_value()) {
      return out;
    }
    out.incremental_fp = ComputeDesignFingerprint(*inc_elab, *inc_rep);
    out.total_instances = inc_elab->TotalInstances();
    out.total_signals = inc_elab->TotalSignals();
    for (const auto& root : inc_elab->roots) {
      CollectInstancePaths(root, out.instance_paths);
      PopulateSignalLookup(root, out);
    }
    out.report = *inc_rep;

    // -------------------------------------------------------------------------
    // Model B (Clean Oracle): fresh AnalysisHost + WorkspaceDriver (1 thread)
    // -------------------------------------------------------------------------
    sv::query::AnalysisHost clean_host;
    for (const auto& [path, content_dur] : vfs_files_) {
      clean_host.SetFile(path, content_dur.first, content_dur.second);
    }
    sv::syntax::WorkspaceDriver clean_driver(clean_host);
    EXPECT_TRUE(clean_driver.LoadFromFilelist(filelist_).has_value());

    auto clean_arts = clean_driver.ParseAll(sv::syntax::WorkspaceParseOptions{.worker_count = 1u});
    EXPECT_TRUE(clean_arts.has_value());
    if (!clean_arts.has_value()) {
      std::fprintf(stderr, "Step '%.*s': clean oracle ParseAll failed: %s\n",
                   static_cast<int>(step_label.size()), step_label.data(),
                   clean_arts.error().Format().c_str());
      return out;
    }

    // Verify exact unit ordering & interface_hash parity between Model A and Model B.
    EXPECT_EQ(inc_arts->size(), clean_arts->size());
    if (inc_arts->size() == clean_arts->size()) {
      for (size_t i = 0u; i < inc_arts->size(); ++i) {
        EXPECT_EQ((*inc_arts)[i]->path, (*clean_arts)[i]->path);
        EXPECT_EQ((*inc_arts)[i]->interface_hash, (*clean_arts)[i]->interface_hash);
        EXPECT_EQ((*inc_arts)[i]->had_errors, (*clean_arts)[i]->had_errors);
      }
    }

    const sv::syntax::CompilationUnit clean_cu = ast_clone::MergeArtifactsIntoUnit(*clean_arts);
    auto clean_elab = sv::sema::Elaborate(clean_cu, elab_opts);
    EXPECT_TRUE(clean_elab.has_value());
    if (!clean_elab.has_value()) {
      std::fprintf(stderr, "Step '%.*s': clean oracle Elaborate failed: %s\n",
                   static_cast<int>(step_label.size()), step_label.data(),
                   clean_elab.error().Format().c_str());
      return out;
    }

    sv::analysis::AnalysisManager clean_mgr(sv::analysis::AnalysisOptions{
        .flags = sv::analysis::kAnalysisAll,
        .worker_count = 1u,
    });
    auto clean_rep = clean_mgr.Analyze(*clean_elab);
    EXPECT_TRUE(clean_rep.has_value());
    if (!clean_rep.has_value()) {
      return out;
    }
    out.clean_fp = ComputeDesignFingerprint(*clean_elab, *clean_rep);

    // Core differential soundness invariant: zero semantic divergence!
    if (out.incremental_fp != out.clean_fp) {
      std::fprintf(stderr,
                   "DIVERGENCE at step '%.*s': inc_fp=0x%016llx clean_fp=0x%016llx "
                   "(inc_insts=%zu clean_insts=%zu inc_findings=%zu clean_findings=%zu)\n",
                   static_cast<int>(step_label.size()), step_label.data(),
                   static_cast<unsigned long long>(out.incremental_fp),
                   static_cast<unsigned long long>(out.clean_fp), inc_elab->TotalInstances(),
                   clean_elab->TotalInstances(), inc_rep->findings.size(),
                   clean_rep->findings.size());
    }
    EXPECT_EQ(out.incremental_fp, out.clean_fp);
    EXPECT_EQ(inc_elab->TotalInstances(), clean_elab->TotalInstances());
    EXPECT_EQ(inc_elab->TotalSignals(), clean_elab->TotalSignals());
    EXPECT_EQ(inc_rep->findings.size(), clean_rep->findings.size());

    if (count_as_mutation) {
      ++g_total_mutations_verified;
    }
    return out;
  }

  [[nodiscard]] const sv::query::AnalysisHost& IncHost() const noexcept { return inc_host_; }
  [[nodiscard]] const sv::syntax::WorkspaceDriver& IncDriver() const noexcept {
    return inc_driver_;
  }

 private:
  sv::query::FilelistResult filelist_;
  std::optional<std::string> top_module_;
  sv::query::AnalysisHost inc_host_;
  sv::syntax::WorkspaceDriver inc_driver_;
  std::map<std::string, std::pair<std::string, sv::Durability>> vfs_files_;
};

// =============================================================================
// 4. Suite 1: 28-Mutation Exhaustive Synthetic SoC Differential Test
//    (All 6 Hardware-Specific Mutation Classes, Zero clocking/modport)
// =============================================================================

void TestSyntheticSoc28Mutations() {
  const std::string kHdrPath = "sim/inc/soc_cfg.svh";
  const std::string kPkgPath = "sim/rtl/soc_pkg.sv";
  const std::string kAluPath = "sim/rtl/leaf_alu.sv";
  const std::string kLanePath = "sim/rtl/leaf_lane.sv";
  const std::string kMidPath = "sim/rtl/mid_cluster.sv";
  const std::string kTopPath = "sim/rtl/soc_top.sv";
  const std::string kIsoPath = "sim/rtl/isolated_mod.sv";

  sv::query::FilelistResult fl;
  fl.include_dirs = {"sim/inc"};
  // Deliberately list files out of dependency order to stress topological strata.
  fl.files = {kTopPath, kMidPath, kLanePath, kAluPath, kPkgPath, kIsoPath};

  DifferentialWorkspaceHarness harness(fl, std::string("soc_top"));

  // Initial clean multi-file RTL workspace.
  const std::string hdr_v0 =
      "`define BUS_W 8\n"
      "`define AUX_EN 1\n"
      "`define LANE_N 2\n";

  const std::string pkg_v0 =
      "`include \"soc_cfg.svh\"\n"
      "package soc_pkg;\n"
      "  localparam int SCALE = 2;\n"
      "  typedef logic [`BUS_W-1:0] bus_t;\n"
      "  typedef struct packed {\n"
      "    logic [3:0] opcode;\n"
      "    bus_t       payload;\n"
      "  } pkt_t;\n"
      "  typedef enum logic [1:0] {\n"
      "    ST_IDLE = 2'd0,\n"
      "    ST_ACT  = 2'd1,\n"
      "    ST_ERR  = 2'd2\n"
      "  } st_e;\n"
      "  function automatic bus_t scale_val(input bus_t v);\n"
      "    return v + bus_t'(1);\n"
      "  endfunction\n"
      "endpackage\n";

  const std::string alu_v0 =
      "`include \"soc_cfg.svh\"\n"
      "module leaf_alu(\n"
      "  input  logic             clk,\n"
      "  input  logic             rst_n,\n"
      "  input  logic [1:0]       op_i,\n"
      "  input  soc_pkg::bus_t    a_i,\n"
      "  input  soc_pkg::bus_t    b_i,\n"
      "  output soc_pkg::bus_t    y_o,\n"
      "  output logic             zero_o\n"
      ");\n"
      "  import soc_pkg::*;\n"
      "  bus_t comb_y;\n"
      "  logic [7:0] scratch_bus;\n"
      "  always_comb begin\n"
      "    comb_y = '0;\n"
      "    unique case (op_i)\n"
      "      2'b00: comb_y = a_i + b_i;\n"
      "      2'b01: comb_y = a_i - b_i;\n"
      "      2'b10: comb_y = a_i ^ b_i;\n"
      "      2'b11: comb_y = a_i & b_i;\n"
      "    endcase\n"
      "  end\n"
      "  always_comb begin\n"
      "    scratch_bus = {4'h0, op_i, 2'b01};\n"
      "  end\n"
      "  always_ff @(posedge clk or negedge rst_n) begin\n"
      "    if (!rst_n) begin\n"
      "      y_o <= '0;\n"
      "    end else begin\n"
      "      y_o <= comb_y;\n"
      "    end\n"
      "  end\n"
      "  assign zero_o = (comb_y == '0) & scratch_bus[0];\n"
      "endmodule\n";

  const std::string lane_v0 =
      "module leaf_lane #(\n"
      "  parameter int W = 8\n"
      ") (\n"
      "  input  logic         clk,\n"
      "  input  logic         rst_n,\n"
      "  input  logic [W-1:0] d_i,\n"
      "  output logic [W-1:0] y_o\n"
      ");\n"
      "  import soc_pkg::*;\n"
      "  localparam int LANE_SCALE = SCALE;\n"
      "  logic [W-1:0] pipe_q;\n"
      "  always_ff @(posedge clk or negedge rst_n) begin\n"
      "    if (!rst_n) pipe_q <= '0;\n"
      "    else        pipe_q <= d_i;\n"
      "  end\n"
      "  assign y_o = pipe_q;\n"
      "endmodule\n";

  const std::string mid_v0 =
      "`include \"soc_cfg.svh\"\n"
      "module mid_cluster #(\n"
      "  parameter int EN_AUX    = `AUX_EN,\n"
      "  parameter int NUM_LANES = `LANE_N\n"
      ") (\n"
      "  input  logic          clk,\n"
      "  input  logic          rst_n,\n"
      "  input  logic [1:0]    op_i,\n"
      "  input  soc_pkg::bus_t a_i,\n"
      "  input  soc_pkg::bus_t b_i,\n"
      "  output soc_pkg::bus_t y_o,\n"
      "  output logic          zero_o\n"
      ");\n"
      "  import soc_pkg::*;\n"
      "  pkt_t cur_pkt;\n"
      "  st_e  cur_st;\n"
      "  bus_t alu_y;\n"
      "  leaf_alu u_alu (\n"
      "    .clk(clk),\n"
      "    .rst_n(rst_n),\n"
      "    .op_i(op_i),\n"
      "    .a_i(a_i),\n"
      "    .b_i(b_i),\n"
      "    .y_o(alu_y),\n"
      "    .zero_o(zero_o)\n"
      "  );\n"
      "  generate\n"
      "    if (EN_AUX != 0) begin : gen_aux\n"
      "      bus_t aux_y;\n"
      "      leaf_lane #(.W(`BUS_W)) u_aux (\n"
      "        .clk(clk),\n"
      "        .rst_n(rst_n),\n"
      "        .d_i(alu_y),\n"
      "        .y_o(aux_y)\n"
      "      );\n"
      "    end\n"
      "  endgenerate\n"
      "  generate\n"
      "    for (genvar i = 0; i < NUM_LANES; i = i + 1) begin : gen_lane\n"
      "      bus_t lane_y;\n"
      "      leaf_lane #(.W(`BUS_W)) u_lane (\n"
      "        .clk(clk),\n"
      "        .rst_n(rst_n),\n"
      "        .d_i(a_i),\n"
      "        .y_o(lane_y)\n"
      "      );\n"
      "    end\n"
      "  endgenerate\n"
      "  always_comb begin\n"
      "    cur_pkt.opcode  = {2'b00, op_i};\n"
      "    cur_pkt.payload = alu_y;\n"
      "    cur_st          = zero_o ? ST_IDLE : ST_ACT;\n"
      "    y_o             = cur_pkt.payload;\n"
      "  end\n"
      "endmodule\n";

  const std::string top_v0 =
      "`include \"soc_cfg.svh\"\n"
      "module soc_top(\n"
      "  input  logic          clk,\n"
      "  input  logic          rst_n,\n"
      "  input  logic [1:0]    op_i,\n"
      "  input  soc_pkg::bus_t a_i,\n"
      "  input  soc_pkg::bus_t b_i,\n"
      "  output soc_pkg::bus_t y_o,\n"
      "  output logic          zero_o\n"
      ");\n"
      "  import soc_pkg::*;\n"
      "  bus_t top_lane_y;\n"
      "  mid_cluster u_cluster (\n"
      "    .clk(clk),\n"
      "    .rst_n(rst_n),\n"
      "    .op_i(op_i),\n"
      "    .a_i(a_i),\n"
      "    .b_i(b_i),\n"
      "    .y_o(y_o),\n"
      "    .zero_o(zero_o)\n"
      "  );\n"
      "  leaf_lane #(.W(`BUS_W)) u_top_lane (\n"
      "    .clk(clk),\n"
      "    .rst_n(rst_n),\n"
      "    .d_i(b_i),\n"
      "    .y_o(top_lane_y)\n"
      "  );\n"
      "endmodule\n";

  const std::string iso_v0 =
      "module isolated_mod(input logic [3:0] x_i, output logic [3:0] z_o);\n"
      "  assign z_o = ~x_i;\n"
      "endmodule\n";

  harness.SeedFile(kHdrPath, hdr_v0, sv::Durability::kMedium);
  harness.SeedFile(kPkgPath, pkg_v0, sv::Durability::kMedium);
  harness.SeedFile(kAluPath, alu_v0, sv::Durability::kLow);
  harness.SeedFile(kLanePath, lane_v0, sv::Durability::kLow);
  harness.SeedFile(kMidPath, mid_v0, sv::Durability::kLow);
  harness.SeedFile(kTopPath, top_v0, sv::Durability::kLow);
  harness.SeedFile(kIsoPath, iso_v0, sv::Durability::kLow);
  harness.Initialize();

  // Baseline verification (not counted as a mutation).
  const StepOutcome base = harness.VerifyStep("baseline", /*count_as_mutation=*/false);
  // Hierarchy: soc_top + u_cluster + u_alu + gen_aux.u_aux + gen_lane[0..1].u_lane + u_top_lane = 7
  EXPECT_EQ(base.total_instances, size_t{7u});
  EXPECT_EQ(base.port_widths.at("soc_top.a_i"), 8u);
  EXPECT_EQ(CountFindingCode(base.report, "ANL-LAT-001"), size_t{0u});
  EXPECT_EQ(CountFindingCode(base.report, "ANL-DRV-001"), size_t{0u});

  // ===========================================================================
  // Class 1: Comment-only & whitespace edits (5 mutations: M01-M05)
  // ===========================================================================
  {
    const uint64_t alu_hash_0 = base.unit_interface_hashes.at(kAluPath);
    const std::string alu_m01 = "// M01 single-line comment header\n" + alu_v0;
    (void)harness.ApplyEdit(kAluPath, alu_m01);
    const StepOutcome s1 = harness.VerifyStep("M01_comment_leaf_alu");
    EXPECT_EQ(s1.recomp_delta, 1ULL);
    EXPECT_EQ(s1.unit_interface_hashes.at(kAluPath), alu_hash_0);
    EXPECT_EQ(s1.incremental_fp, base.incremental_fp);

    const std::string alu_m02 =
        "/* M02 multi-line\n   comment block */\n\n\n" + alu_m01 + "\n   // trailing trivia\n";
    (void)harness.ApplyEdit(kAluPath, alu_m02);
    const StepOutcome s2 = harness.VerifyStep("M02_block_comment_whitespace_alu");
    EXPECT_EQ(s2.recomp_delta, 1ULL);
    EXPECT_EQ(s2.unit_interface_hashes.at(kAluPath), alu_hash_0);
    EXPECT_EQ(s2.incremental_fp, base.incremental_fp);

    const uint64_t pkg_hash_0 = base.unit_interface_hashes.at(kPkgPath);
    const std::string pkg_m03 = "// M03 package comment-only edit\n\n" + pkg_v0 + "\n";
    (void)harness.ApplyEdit(kPkgPath, pkg_m03, sv::Durability::kMedium);
    const StepOutcome s3 = harness.VerifyStep("M03_comment_soc_pkg_cutoff");
    // Early cutoff: pkg re-parses with identical interface_hash -> 0 importers recompute!
    EXPECT_EQ(s3.recomp_delta, 1ULL);
    EXPECT_EQ(s3.unit_interface_hashes.at(kPkgPath), pkg_hash_0);
    EXPECT_EQ(s3.incremental_fp, base.incremental_fp);

    const uint64_t mid_hash_0 = base.unit_interface_hashes.at(kMidPath);
    (void)harness.ApplyEdit(kMidPath, "// M04 mid_cluster whitespace\n\n" + mid_v0);
    const StepOutcome s4 = harness.VerifyStep("M04_comment_mid_cluster");
    EXPECT_EQ(s4.recomp_delta, 1ULL);
    EXPECT_EQ(s4.unit_interface_hashes.at(kMidPath), mid_hash_0);
    EXPECT_EQ(s4.incremental_fp, base.incremental_fp);

    const uint64_t iso_hash_0 = base.unit_interface_hashes.at(kIsoPath);
    (void)harness.ApplyEdit(kIsoPath, "// M05 isolated comment\n" + iso_v0);
    const StepOutcome s5 = harness.VerifyStep("M05_comment_isolated_mod");
    EXPECT_EQ(s5.recomp_delta, 1ULL);
    EXPECT_EQ(s5.unit_interface_hashes.at(kIsoPath), iso_hash_0);
    EXPECT_EQ(s5.incremental_fp, base.incremental_fp);
  }

  // ===========================================================================
  // Class 2: Internal combinational/sequential body logic edits preserving
  //          port signature (6 mutations: M06-M11)
  // ===========================================================================
  {
    const uint64_t alu_hash_ref = base.unit_interface_hashes.at(kAluPath);

    // M06: Introduce combinational latch (ANL-LAT-001) in leaf_alu.
    const std::string alu_m06 =
        "`include \"soc_cfg.svh\"\n"
        "module leaf_alu(\n"
        "  input  logic             clk,\n"
        "  input  logic             rst_n,\n"
        "  input  logic [1:0]       op_i,\n"
        "  input  soc_pkg::bus_t    a_i,\n"
        "  input  soc_pkg::bus_t    b_i,\n"
        "  output soc_pkg::bus_t    y_o,\n"
        "  output logic             zero_o\n"
        ");\n"
        "  import soc_pkg::*;\n"
        "  bus_t comb_y;\n"
        "  logic [7:0] scratch_bus;\n"
        "  always_comb begin\n"
        "    if (op_i == 2'b00) comb_y = a_i + b_i;\n"
        "  end\n"
        "  always_comb begin\n"
        "    scratch_bus = {4'h0, op_i, 2'b01};\n"
        "  end\n"
        "  always_ff @(posedge clk or negedge rst_n) begin\n"
        "    if (!rst_n) y_o <= '0;\n"
        "    else        y_o <= comb_y;\n"
        "  end\n"
        "  assign zero_o = (comb_y == '0) & scratch_bus[0];\n"
        "endmodule\n";
    (void)harness.ApplyEdit(kAluPath, alu_m06);
    const StepOutcome s6 = harness.VerifyStep("M06_body_inject_latch");
    EXPECT_EQ(s6.recomp_delta, 1ULL);
    EXPECT_EQ(s6.unit_interface_hashes.at(kAluPath), alu_hash_ref);
    EXPECT_TRUE(CountFindingCode(s6.report, "ANL-LAT-001") >= 1u);

    // M07: Fix latch by adding default assignment.
    (void)harness.ApplyEdit(kAluPath, alu_v0);
    const StepOutcome s7 = harness.VerifyStep("M07_body_fix_latch");
    EXPECT_EQ(s7.recomp_delta, 1ULL);
    EXPECT_EQ(s7.unit_interface_hashes.at(kAluPath), alu_hash_ref);
    EXPECT_EQ(CountFindingCode(s7.report, "ANL-LAT-001"), size_t{0u});

    // M08: Introduce overlapping bit-slice multi-driver conflict (ANL-DRV-001).
    const std::string alu_m08 =
        "`include \"soc_cfg.svh\"\n"
        "module leaf_alu(\n"
        "  input  logic             clk,\n"
        "  input  logic             rst_n,\n"
        "  input  logic [1:0]       op_i,\n"
        "  input  soc_pkg::bus_t    a_i,\n"
        "  input  soc_pkg::bus_t    b_i,\n"
        "  output soc_pkg::bus_t    y_o,\n"
        "  output logic             zero_o\n"
        ");\n"
        "  import soc_pkg::*;\n"
        "  bus_t comb_y;\n"
        "  logic [7:0] scratch_bus;\n"
        "  always_comb comb_y = a_i ^ b_i;\n"
        "  always_comb scratch_bus[5:0] = {4'h0, op_i};\n"
        "  always_comb scratch_bus[7:2] = {4'hA, op_i};\n"
        "  always_ff @(posedge clk or negedge rst_n) begin\n"
        "    if (!rst_n) y_o <= '0;\n"
        "    else        y_o <= comb_y;\n"
        "  end\n"
        "  assign zero_o = (comb_y == '0) & scratch_bus[0];\n"
        "endmodule\n";
    (void)harness.ApplyEdit(kAluPath, alu_m08);
    const StepOutcome s8 = harness.VerifyStep("M08_body_inject_multidriver");
    EXPECT_EQ(s8.recomp_delta, 1ULL);
    EXPECT_EQ(s8.unit_interface_hashes.at(kAluPath), alu_hash_ref);
    EXPECT_EQ(CountFindingCode(s8.report, "ANL-DRV-001"), size_t{1u});

    // M09: Resolve multi-driver conflict by using disjoint bit ranges `[3:0]` and `[7:4]`.
    const std::string alu_m09 =
        "`include \"soc_cfg.svh\"\n"
        "module leaf_alu(\n"
        "  input  logic             clk,\n"
        "  input  logic             rst_n,\n"
        "  input  logic [1:0]       op_i,\n"
        "  input  soc_pkg::bus_t    a_i,\n"
        "  input  soc_pkg::bus_t    b_i,\n"
        "  output soc_pkg::bus_t    y_o,\n"
        "  output logic             zero_o\n"
        ");\n"
        "  import soc_pkg::*;\n"
        "  bus_t comb_y;\n"
        "  logic [7:0] scratch_bus;\n"
        "  always_comb comb_y = a_i ^ b_i;\n"
        "  always_comb scratch_bus[3:0] = {2'b00, op_i};\n"
        "  always_comb scratch_bus[7:4] = {2'b11, op_i};\n"
        "  always_ff @(posedge clk or negedge rst_n) begin\n"
        "    if (!rst_n) y_o <= '0;\n"
        "    else        y_o <= comb_y;\n"
        "  end\n"
        "  assign zero_o = (comb_y == '0) & scratch_bus[0];\n"
        "endmodule\n";
    (void)harness.ApplyEdit(kAluPath, alu_m09);
    const StepOutcome s9 = harness.VerifyStep("M09_body_fix_multidriver_disjoint");
    EXPECT_EQ(s9.recomp_delta, 1ULL);
    EXPECT_EQ(s9.unit_interface_hashes.at(kAluPath), alu_hash_ref);
    EXPECT_EQ(CountFindingCode(s9.report, "ANL-DRV-001"), size_t{0u});

    // M10: Introduce `unique casez` overlap (ANL-CAS-001) & incompleteness (ANL-CAS-002).
    const std::string alu_m10 =
        "`include \"soc_cfg.svh\"\n"
        "module leaf_alu(\n"
        "  input  logic             clk,\n"
        "  input  logic             rst_n,\n"
        "  input  logic [1:0]       op_i,\n"
        "  input  soc_pkg::bus_t    a_i,\n"
        "  input  soc_pkg::bus_t    b_i,\n"
        "  output soc_pkg::bus_t    y_o,\n"
        "  output logic             zero_o\n"
        ");\n"
        "  import soc_pkg::*;\n"
        "  bus_t comb_y;\n"
        "  always_comb begin\n"
        "    comb_y = '0;\n"
        "    unique casez (op_i)\n"
        "      2'b1?: comb_y = a_i + b_i;\n"
        "      2'b10: comb_y = a_i - b_i;\n"
        "    endcase\n"
        "  end\n"
        "  always_ff @(posedge clk or negedge rst_n) begin\n"
        "    if (!rst_n) y_o <= '0;\n"
        "    else        y_o <= comb_y;\n"
        "  end\n"
        "  assign zero_o = (comb_y == '0);\n"
        "endmodule\n";
    (void)harness.ApplyEdit(kAluPath, alu_m10);
    const StepOutcome s10 = harness.VerifyStep("M10_body_inject_unique_casez_issues");
    EXPECT_EQ(s10.recomp_delta, 1ULL);
    EXPECT_EQ(s10.unit_interface_hashes.at(kAluPath), alu_hash_ref);
    EXPECT_EQ(CountFindingCode(s10.report, "ANL-CAS-001"), size_t{1u});
    EXPECT_EQ(CountFindingCode(s10.report, "ANL-CAS-002"), size_t{1u});

    // M11: Fix unique casez in leaf_alu AND edit soc_pkg function body (same signature).
    (void)harness.ApplyEdit(kAluPath, alu_v0);
    const uint64_t pkg_hash_before_fn = base.unit_interface_hashes.at(kPkgPath);
    const std::string pkg_m11 =
        "`include \"soc_cfg.svh\"\n"
        "package soc_pkg;\n"
        "  localparam int SCALE = 2;\n"
        "  typedef logic [`BUS_W-1:0] bus_t;\n"
        "  typedef struct packed {\n"
        "    logic [3:0] opcode;\n"
        "    bus_t       payload;\n"
        "  } pkt_t;\n"
        "  typedef enum logic [1:0] {\n"
        "    ST_IDLE = 2'd0,\n"
        "    ST_ACT  = 2'd1,\n"
        "    ST_ERR  = 2'd2\n"
        "  } st_e;\n"
        "  function automatic bus_t scale_val(input bus_t v);\n"
        "    return v + bus_t'(3);\n"
        "  endfunction\n"
        "endpackage\n";
    (void)harness.ApplyEdit(kPkgPath, pkg_m11, sv::Durability::kMedium);
    const StepOutcome s11 = harness.VerifyStep("M11_fix_casez_and_pkg_fn_body_cutoff");
    // Only leaf_alu + soc_pkg re-parse; soc_pkg interface_hash unchanged so importers skip!
    EXPECT_EQ(s11.recomp_delta, 2ULL);
    EXPECT_EQ(s11.unit_interface_hashes.at(kPkgPath), pkg_hash_before_fn);
    EXPECT_EQ(CountFindingCode(s11.report, "ANL-CAS-001"), size_t{0u});
    EXPECT_EQ(CountFindingCode(s11.report, "ANL-CAS-002"), size_t{0u});
  }

  // ===========================================================================
  // Class 3: Port signature edits (5 mutations: M12-M16)
  // ===========================================================================
  {
    const uint64_t lane_hash_0 = base.unit_interface_hashes.at(kLanePath);
    const uint64_t alu_hash_0 = base.unit_interface_hashes.at(kAluPath);

    // M12: Widen leaf_lane output port y_o from [W-1:0] to [W:0].
    const std::string lane_m12 =
        "module leaf_lane #(\n"
        "  parameter int W = 8\n"
        ") (\n"
        "  input  logic         clk,\n"
        "  input  logic         rst_n,\n"
        "  input  logic [W-1:0] d_i,\n"
        "  output logic [W:0]   y_o\n"
        ");\n"
        "  import soc_pkg::*;\n"
        "  localparam int LANE_SCALE = SCALE;\n"
        "  logic [W-1:0] pipe_q;\n"
        "  always_ff @(posedge clk or negedge rst_n) begin\n"
        "    if (!rst_n) pipe_q <= '0;\n"
        "    else        pipe_q <= d_i;\n"
        "  end\n"
        "  assign y_o = {1'b0, pipe_q};\n"
        "endmodule\n";
    (void)harness.ApplyEdit(kLanePath, lane_m12);
    const StepOutcome s12 = harness.VerifyStep("M12_port_widen_leaf_lane");
    EXPECT_TRUE(s12.unit_interface_hashes.at(kLanePath) != lane_hash_0);
    EXPECT_EQ(s12.port_widths.at("soc_top.u_top_lane.y_o"), 9u);

    // M13: Add new output port `parity_o` to leaf_alu and connect in mid_cluster.
    const std::string alu_m13 =
        "`include \"soc_cfg.svh\"\n"
        "module leaf_alu(\n"
        "  input  logic             clk,\n"
        "  input  logic             rst_n,\n"
        "  input  logic [1:0]       op_i,\n"
        "  input  soc_pkg::bus_t    a_i,\n"
        "  input  soc_pkg::bus_t    b_i,\n"
        "  output soc_pkg::bus_t    y_o,\n"
        "  output logic             zero_o,\n"
        "  output logic             parity_o\n"
        ");\n"
        "  import soc_pkg::*;\n"
        "  bus_t comb_y;\n"
        "  always_comb comb_y = a_i + b_i;\n"
        "  always_ff @(posedge clk or negedge rst_n) begin\n"
        "    if (!rst_n) y_o <= '0;\n"
        "    else        y_o <= comb_y;\n"
        "  end\n"
        "  assign zero_o   = (comb_y == '0);\n"
        "  assign parity_o = ^comb_y;\n"
        "endmodule\n";
    const std::string mid_m13 =
        "`include \"soc_cfg.svh\"\n"
        "module mid_cluster #(\n"
        "  parameter int EN_AUX    = `AUX_EN,\n"
        "  parameter int NUM_LANES = `LANE_N\n"
        ") (\n"
        "  input  logic          clk,\n"
        "  input  logic          rst_n,\n"
        "  input  logic [1:0]    op_i,\n"
        "  input  soc_pkg::bus_t a_i,\n"
        "  input  soc_pkg::bus_t b_i,\n"
        "  output soc_pkg::bus_t y_o,\n"
        "  output logic          zero_o\n"
        ");\n"
        "  import soc_pkg::*;\n"
        "  pkt_t cur_pkt;\n"
        "  st_e  cur_st;\n"
        "  bus_t alu_y;\n"
        "  logic alu_parity;\n"
        "  leaf_alu u_alu (\n"
        "    .clk(clk),\n"
        "    .rst_n(rst_n),\n"
        "    .op_i(op_i),\n"
        "    .a_i(a_i),\n"
        "    .b_i(b_i),\n"
        "    .y_o(alu_y),\n"
        "    .zero_o(zero_o),\n"
        "    .parity_o(alu_parity)\n"
        "  );\n"
        "  generate\n"
        "    if (EN_AUX != 0) begin : gen_aux\n"
        "      bus_t aux_y;\n"
        "      leaf_lane #(.W(`BUS_W)) u_aux (\n"
        "        .clk(clk), .rst_n(rst_n), .d_i(alu_y), .y_o(aux_y)\n"
        "      );\n"
        "    end\n"
        "  endgenerate\n"
        "  generate\n"
        "    for (genvar i = 0; i < NUM_LANES; i = i + 1) begin : gen_lane\n"
        "      bus_t lane_y;\n"
        "      leaf_lane #(.W(`BUS_W)) u_lane (\n"
        "        .clk(clk), .rst_n(rst_n), .d_i(a_i), .y_o(lane_y)\n"
        "      );\n"
        "    end\n"
        "  endgenerate\n"
        "  always_comb begin\n"
        "    cur_pkt.opcode  = {1'b0, alu_parity, op_i};\n"
        "    cur_pkt.payload = alu_y;\n"
        "    cur_st          = zero_o ? ST_IDLE : ST_ACT;\n"
        "    y_o             = cur_pkt.payload;\n"
        "  end\n"
        "endmodule\n";
    (void)harness.ApplyEdit(kAluPath, alu_m13);
    (void)harness.ApplyEdit(kMidPath, mid_m13);
    const StepOutcome s13 = harness.VerifyStep("M13_port_add_parity_alu_and_parent");
    EXPECT_TRUE(s13.unit_interface_hashes.at(kAluPath) != alu_hash_0);
    EXPECT_EQ(s13.recomp_delta, 2ULL);
    EXPECT_TRUE(s13.port_widths.contains("soc_top.u_cluster.u_alu.parity_o"));

    // M14: Change port signedness on leaf_alu `a_i` to `input logic signed [`BUS_W-1:0] a_i`.
    const std::string alu_m14 =
        "`include \"soc_cfg.svh\"\n"
        "module leaf_alu(\n"
        "  input  logic                      clk,\n"
        "  input  logic                      rst_n,\n"
        "  input  logic [1:0]                op_i,\n"
        "  input  logic signed [`BUS_W-1:0]  a_i,\n"
        "  input  soc_pkg::bus_t             b_i,\n"
        "  output soc_pkg::bus_t             y_o,\n"
        "  output logic                      zero_o,\n"
        "  output logic                      parity_o\n"
        ");\n"
        "  import soc_pkg::*;\n"
        "  bus_t comb_y;\n"
        "  always_comb comb_y = a_i + b_i;\n"
        "  always_ff @(posedge clk or negedge rst_n) begin\n"
        "    if (!rst_n) y_o <= '0;\n"
        "    else        y_o <= comb_y;\n"
        "  end\n"
        "  assign zero_o   = (comb_y == '0);\n"
        "  assign parity_o = ^comb_y;\n"
        "endmodule\n";
    (void)harness.ApplyEdit(kAluPath, alu_m14);
    const StepOutcome s14 = harness.VerifyStep("M14_port_signedness_change");
    EXPECT_TRUE(s14.unit_interface_hashes.at(kAluPath) != s13.unit_interface_hashes.at(kAluPath));
    EXPECT_TRUE(s14.port_signed.at("soc_top.u_cluster.u_alu.a_i"));

    // M15: Add `input logic en_i` to leaf_lane and wire through mid_cluster and soc_top.
    const std::string lane_m15 =
        "module leaf_lane #(\n"
        "  parameter int W = 8\n"
        ") (\n"
        "  input  logic         clk,\n"
        "  input  logic         rst_n,\n"
        "  input  logic         en_i,\n"
        "  input  logic [W-1:0] d_i,\n"
        "  output logic [W:0]   y_o\n"
        ");\n"
        "  import soc_pkg::*;\n"
        "  localparam int LANE_SCALE = SCALE;\n"
        "  logic [W-1:0] pipe_q;\n"
        "  always_ff @(posedge clk or negedge rst_n) begin\n"
        "    if (!rst_n) pipe_q <= '0;\n"
        "    else if (en_i) pipe_q <= d_i;\n"
        "  end\n"
        "  assign y_o = {1'b0, pipe_q};\n"
        "endmodule\n";
    const std::string mid_m15 =
        "`include \"soc_cfg.svh\"\n"
        "module mid_cluster #(\n"
        "  parameter int EN_AUX    = `AUX_EN,\n"
        "  parameter int NUM_LANES = `LANE_N\n"
        ") (\n"
        "  input  logic          clk,\n"
        "  input  logic          rst_n,\n"
        "  input  logic [1:0]    op_i,\n"
        "  input  soc_pkg::bus_t a_i,\n"
        "  input  soc_pkg::bus_t b_i,\n"
        "  output soc_pkg::bus_t y_o,\n"
        "  output logic          zero_o\n"
        ");\n"
        "  import soc_pkg::*;\n"
        "  pkt_t cur_pkt;\n"
        "  st_e  cur_st;\n"
        "  bus_t alu_y;\n"
        "  logic alu_parity;\n"
        "  leaf_alu u_alu (\n"
        "    .clk(clk), .rst_n(rst_n), .op_i(op_i),\n"
        "    .a_i(a_i), .b_i(b_i), .y_o(alu_y),\n"
        "    .zero_o(zero_o), .parity_o(alu_parity)\n"
        "  );\n"
        "  generate\n"
        "    if (EN_AUX != 0) begin : gen_aux\n"
        "      logic [`BUS_W:0] aux_y;\n"
        "      leaf_lane #(.W(`BUS_W)) u_aux (\n"
        "        .clk(clk), .rst_n(rst_n), .en_i(1'b1), .d_i(alu_y), .y_o(aux_y)\n"
        "      );\n"
        "    end\n"
        "  endgenerate\n"
        "  generate\n"
        "    for (genvar i = 0; i < NUM_LANES; i = i + 1) begin : gen_lane\n"
        "      logic [`BUS_W:0] lane_y;\n"
        "      leaf_lane #(.W(`BUS_W)) u_lane (\n"
        "        .clk(clk), .rst_n(rst_n), .en_i(1'b1), .d_i(a_i), .y_o(lane_y)\n"
        "      );\n"
        "    end\n"
        "  endgenerate\n"
        "  always_comb begin\n"
        "    cur_pkt.opcode  = {1'b0, alu_parity, op_i};\n"
        "    cur_pkt.payload = alu_y;\n"
        "    cur_st          = zero_o ? ST_IDLE : ST_ACT;\n"
        "    y_o             = cur_pkt.payload;\n"
        "  end\n"
        "endmodule\n";
    const std::string top_m15 =
        "`include \"soc_cfg.svh\"\n"
        "module soc_top(\n"
        "  input  logic          clk,\n"
        "  input  logic          rst_n,\n"
        "  input  logic [1:0]    op_i,\n"
        "  input  soc_pkg::bus_t a_i,\n"
        "  input  soc_pkg::bus_t b_i,\n"
        "  output soc_pkg::bus_t y_o,\n"
        "  output logic          zero_o\n"
        ");\n"
        "  import soc_pkg::*;\n"
        "  logic [`BUS_W:0] top_lane_y;\n"
        "  mid_cluster u_cluster (\n"
        "    .clk(clk), .rst_n(rst_n), .op_i(op_i),\n"
        "    .a_i(a_i), .b_i(b_i), .y_o(y_o), .zero_o(zero_o)\n"
        "  );\n"
        "  leaf_lane #(.W(`BUS_W)) u_top_lane (\n"
        "    .clk(clk), .rst_n(rst_n), .en_i(1'b1), .d_i(b_i), .y_o(top_lane_y)\n"
        "  );\n"
        "endmodule\n";
    (void)harness.ApplyEdit(kLanePath, lane_m15);
    (void)harness.ApplyEdit(kMidPath, mid_m15);
    (void)harness.ApplyEdit(kTopPath, top_m15);
    const StepOutcome s15 = harness.VerifyStep("M15_port_add_en_lane_cascade");
    EXPECT_TRUE(s15.port_widths.contains("soc_top.u_top_lane.en_i"));
    EXPECT_EQ(s15.recomp_delta, 3ULL);

    // M16: Revert port signatures back to clean baseline across alu, lane, mid, top.
    (void)harness.ApplyEdit(kAluPath, alu_v0);
    (void)harness.ApplyEdit(kLanePath, lane_v0);
    (void)harness.ApplyEdit(kMidPath, mid_v0);
    (void)harness.ApplyEdit(kTopPath, top_v0);
    const StepOutcome s16 = harness.VerifyStep("M16_port_revert_to_baseline");
    EXPECT_EQ(s16.unit_interface_hashes.at(kAluPath), alu_hash_0);
    EXPECT_EQ(s16.unit_interface_hashes.at(kLanePath), lane_hash_0);
    EXPECT_EQ(s16.incremental_fp, base.incremental_fp);
  }

  // ===========================================================================
  // Class 4: Preprocessor `define macro edits in shared `.svh` header
  //          (4 mutations: M17-M20)
  // ===========================================================================
  {
    // M17: Widen `BUS_W` from 8 -> 16 in shared header `soc_cfg.svh`.
    const std::string hdr_m17 =
        "`define BUS_W 16\n"
        "`define AUX_EN 1\n"
        "`define LANE_N 2\n";
    const auto affected_m17 = harness.ApplyEdit(kHdrPath, hdr_m17, sv::Durability::kMedium);
    EXPECT_TRUE(ContainsStr(affected_m17, kPkgPath));
    EXPECT_TRUE(ContainsStr(affected_m17, kAluPath));
    EXPECT_TRUE(ContainsStr(affected_m17, kMidPath));
    EXPECT_TRUE(ContainsStr(affected_m17, kTopPath));
    EXPECT_TRUE(ContainsStr(affected_m17, kLanePath));  // Transitive via soc_pkg import!
    EXPECT_TRUE(!ContainsStr(affected_m17, kIsoPath));  // Isolated unit unaffected!

    const StepOutcome s17 = harness.VerifyStep("M17_macro_bus_w_16");
    // All 5 dependent units re-parse; isolated_mod stays cached (recomp_delta == 5).
    EXPECT_EQ(s17.recomp_delta, 5ULL);
    EXPECT_EQ(s17.port_widths.at("soc_top.a_i"), 16u);
    EXPECT_EQ(s17.port_widths.at("soc_top.u_cluster.u_alu.y_o"), 16u);
    EXPECT_EQ(s17.port_widths.at("soc_top.u_top_lane.y_o"), 16u);
    EXPECT_EQ(s17.signal_widths.at("soc_top.u_cluster.cur_pkt"), 20u);  // 4-bit opcode + 16-bit bus

    // M18: Comment-only edit inside shared header `soc_cfg.svh`.
    const std::string hdr_m18 = "// M18 header comment\n" + hdr_m17;
    (void)harness.ApplyEdit(kHdrPath, hdr_m18, sv::Durability::kMedium);
    const StepOutcome s18 = harness.VerifyStep("M18_macro_header_comment_only");
    // Direct includers (pkg, alu, mid, top) re-parse; pkg interface_hash unchanged so
    // non-including importer (leaf_lane) and isolated_mod stay cached (recomp_delta == 4)!
    EXPECT_EQ(s18.recomp_delta, 4ULL);
    EXPECT_EQ(s18.incremental_fp, s17.incremental_fp);

    // M19: Toggle `AUX_EN` 1 -> 0 and expand `LANE_N` 2 -> 4 via shared header.
    const std::string hdr_m19 =
        "`define BUS_W 16\n"
        "`define AUX_EN 0\n"
        "`define LANE_N 4\n";
    (void)harness.ApplyEdit(kHdrPath, hdr_m19, sv::Durability::kMedium);
    const StepOutcome s19 = harness.VerifyStep("M19_macro_aux_off_lanes_4");
    // soc_top + u_cluster + u_alu + gen_lane[0..3].u_lane + u_top_lane = 8 instances
    EXPECT_EQ(s19.total_instances, size_t{8u});
    EXPECT_TRUE(!ContainsStr(s19.instance_paths, "soc_top.u_cluster.gen_aux.u_aux"));
    EXPECT_TRUE(ContainsStr(s19.instance_paths, "soc_top.u_cluster.gen_lane[3].u_lane"));

    // M20: Widen `BUS_W` -> 32 and re-enable `AUX_EN` = 1.
    const std::string hdr_m20 =
        "`define BUS_W 32\n"
        "`define AUX_EN 1\n"
        "`define LANE_N 4\n";
    (void)harness.ApplyEdit(kHdrPath, hdr_m20, sv::Durability::kMedium);
    const StepOutcome s20 = harness.VerifyStep("M20_macro_bus_w_32_aux_on");
    EXPECT_EQ(s20.total_instances, size_t{9u});
    EXPECT_EQ(s20.port_widths.at("soc_top.a_i"), 32u);
    EXPECT_EQ(s20.signal_widths.at("soc_top.u_cluster.cur_pkt"), 36u);
  }

  // ===========================================================================
  // Class 5: Package `typedef` / `localparam` / `struct` / `enum` edits
  //          in imported `soc_pkg` (4 mutations: M21-M24)
  // ===========================================================================
  {
    const uint64_t pkg_hash_before = harness.IncDriver().Graph().GetUnit(kPkgPath)->interface_hash;

    // M21: Change `localparam int SCALE = 2` -> `SCALE = 4` in soc_pkg.
    const std::string pkg_m21 =
        "`include \"soc_cfg.svh\"\n"
        "package soc_pkg;\n"
        "  localparam int SCALE = 4;\n"
        "  typedef logic [`BUS_W-1:0] bus_t;\n"
        "  typedef struct packed {\n"
        "    logic [3:0] opcode;\n"
        "    bus_t       payload;\n"
        "  } pkt_t;\n"
        "  typedef enum logic [1:0] {\n"
        "    ST_IDLE = 2'd0,\n"
        "    ST_ACT  = 2'd1,\n"
        "    ST_ERR  = 2'd2\n"
        "  } st_e;\n"
        "  function automatic bus_t scale_val(input bus_t v);\n"
        "    return v + bus_t'(1);\n"
        "  endfunction\n"
        "endpackage\n";
    (void)harness.ApplyEdit(kPkgPath, pkg_m21, sv::Durability::kMedium);
    const StepOutcome s21 = harness.VerifyStep("M21_pkg_localparam_scale_4");
    EXPECT_TRUE(s21.unit_interface_hashes.at(kPkgPath) != pkg_hash_before);
    // pkg + 4 importers (alu, lane, mid, top) recompute; isolated_mod stays cached!
    EXPECT_EQ(s21.recomp_delta, 5ULL);

    // M22: Add a 4-bit `tag` field to `typedef struct packed pkt_t` (+4 bits).
    const std::string pkg_m22 =
        "`include \"soc_cfg.svh\"\n"
        "package soc_pkg;\n"
        "  localparam int SCALE = 4;\n"
        "  typedef logic [`BUS_W-1:0] bus_t;\n"
        "  typedef struct packed {\n"
        "    logic [3:0] tag;\n"
        "    logic [3:0] opcode;\n"
        "    bus_t       payload;\n"
        "  } pkt_t;\n"
        "  typedef enum logic [1:0] {\n"
        "    ST_IDLE = 2'd0,\n"
        "    ST_ACT  = 2'd1,\n"
        "    ST_ERR  = 2'd2\n"
        "  } st_e;\n"
        "  function automatic bus_t scale_val(input bus_t v);\n"
        "    return v + bus_t'(1);\n"
        "  endfunction\n"
        "endpackage\n";
    (void)harness.ApplyEdit(kPkgPath, pkg_m22, sv::Durability::kMedium);
    const StepOutcome s22 = harness.VerifyStep("M22_pkg_struct_add_field");
    EXPECT_TRUE(s22.unit_interface_hashes.at(kPkgPath) != s21.unit_interface_hashes.at(kPkgPath));
    EXPECT_EQ(s22.recomp_delta, 5ULL);
    EXPECT_EQ(s22.signal_widths.at("soc_top.u_cluster.cur_pkt"), 40u);  // 4 + 4 + 32

    // M23: Widen `typedef enum logic [2:0] st_e` and add `ST_WARN = 3'd3`.
    const std::string pkg_m23 =
        "`include \"soc_cfg.svh\"\n"
        "package soc_pkg;\n"
        "  localparam int SCALE = 4;\n"
        "  typedef logic [`BUS_W-1:0] bus_t;\n"
        "  typedef struct packed {\n"
        "    logic [3:0] tag;\n"
        "    logic [3:0] opcode;\n"
        "    bus_t       payload;\n"
        "  } pkt_t;\n"
        "  typedef enum logic [2:0] {\n"
        "    ST_IDLE = 3'd0,\n"
        "    ST_ACT  = 3'd1,\n"
        "    ST_ERR  = 3'd2,\n"
        "    ST_WARN = 3'd3\n"
        "  } st_e;\n"
        "  function automatic bus_t scale_val(input bus_t v);\n"
        "    return v + bus_t'(1);\n"
        "  endfunction\n"
        "endpackage\n";
    (void)harness.ApplyEdit(kPkgPath, pkg_m23, sv::Durability::kMedium);
    const StepOutcome s23 = harness.VerifyStep("M23_pkg_enum_widen_3b");
    EXPECT_EQ(s23.recomp_delta, 5ULL);
    EXPECT_EQ(s23.signal_widths.at("soc_top.u_cluster.cur_st"), 3u);

    // M24: Halve `bus_t` typedef to `logic [(`BUS_W/2)-1:0]` (16-bit).
    const std::string pkg_m24 =
        "`include \"soc_cfg.svh\"\n"
        "package soc_pkg;\n"
        "  localparam int SCALE = 4;\n"
        "  typedef logic [(`BUS_W/2)-1:0] bus_t;\n"
        "  typedef struct packed {\n"
        "    logic [3:0] tag;\n"
        "    logic [3:0] opcode;\n"
        "    bus_t       payload;\n"
        "  } pkt_t;\n"
        "  typedef enum logic [2:0] {\n"
        "    ST_IDLE = 3'd0,\n"
        "    ST_ACT  = 3'd1,\n"
        "    ST_ERR  = 3'd2,\n"
        "    ST_WARN = 3'd3\n"
        "  } st_e;\n"
        "  function automatic bus_t scale_val(input bus_t v);\n"
        "    return v + bus_t'(1);\n"
        "  endfunction\n"
        "endpackage\n";
    (void)harness.ApplyEdit(kPkgPath, pkg_m24, sv::Durability::kMedium);
    const StepOutcome s24 = harness.VerifyStep("M24_pkg_typedef_bus_half");
    EXPECT_EQ(s24.recomp_delta, 5ULL);
    EXPECT_EQ(s24.port_widths.at("soc_top.a_i"), 16u);
    EXPECT_EQ(s24.signal_widths.at("soc_top.u_cluster.cur_pkt"), 24u);  // 4 + 4 + 16
  }

  // ===========================================================================
  // Class 6: Parameterized `generate if` / `generate for` structure edits
  //          toggling child hierarchy (4 mutations: M25-M28)
  // ===========================================================================
  {
    // M25: Toggle default `EN_AUX = 0` inside mid_cluster (disables gen_aux).
    const std::string mid_m25 =
        "`include \"soc_cfg.svh\"\n"
        "module mid_cluster #(\n"
        "  parameter int EN_AUX    = 0,\n"
        "  parameter int NUM_LANES = `LANE_N\n"
        ") (\n"
        "  input  logic          clk,\n"
        "  input  logic          rst_n,\n"
        "  input  logic [1:0]    op_i,\n"
        "  input  soc_pkg::bus_t a_i,\n"
        "  input  soc_pkg::bus_t b_i,\n"
        "  output soc_pkg::bus_t y_o,\n"
        "  output logic          zero_o\n"
        ");\n"
        "  import soc_pkg::*;\n"
        "  pkt_t cur_pkt;\n"
        "  st_e  cur_st;\n"
        "  bus_t alu_y;\n"
        "  leaf_alu u_alu (\n"
        "    .clk(clk), .rst_n(rst_n), .op_i(op_i),\n"
        "    .a_i(a_i), .b_i(b_i), .y_o(alu_y), .zero_o(zero_o)\n"
        "  );\n"
        "  generate\n"
        "    if (EN_AUX != 0) begin : gen_aux\n"
        "      bus_t aux_y;\n"
        "      leaf_lane #(.W(16)) u_aux (\n"
        "        .clk(clk), .rst_n(rst_n), .d_i(alu_y), .y_o(aux_y)\n"
        "      );\n"
        "    end\n"
        "  endgenerate\n"
        "  generate\n"
        "    for (genvar i = 0; i < NUM_LANES; i = i + 1) begin : gen_lane\n"
        "      bus_t lane_y;\n"
        "      leaf_lane #(.W(16)) u_lane (\n"
        "        .clk(clk), .rst_n(rst_n), .d_i(a_i), .y_o(lane_y)\n"
        "      );\n"
        "    end\n"
        "  endgenerate\n"
        "  always_comb begin\n"
        "    cur_pkt.tag     = 4'h5;\n"
        "    cur_pkt.opcode  = {2'b00, op_i};\n"
        "    cur_pkt.payload = alu_y;\n"
        "    cur_st          = zero_o ? ST_IDLE : ST_ACT;\n"
        "    y_o             = cur_pkt.payload;\n"
        "  end\n"
        "endmodule\n";
    (void)harness.ApplyEdit(kMidPath, mid_m25);
    const StepOutcome s25 = harness.VerifyStep("M25_gen_if_disable_aux");
    EXPECT_EQ(s25.total_instances, size_t{8u});
    EXPECT_TRUE(!ContainsStr(s25.instance_paths, "soc_top.u_cluster.gen_aux.u_aux"));

    // M26: Nested `generate if` inside `generate for` (even lanes instantiate extra shadow lane)
    //      with `NUM_LANES + 2` (6 lanes -> 3 even shadow lanes) and `EN_AUX = 1`.
    const std::string mid_m26 =
        "`include \"soc_cfg.svh\"\n"
        "module mid_cluster #(\n"
        "  parameter int EN_AUX    = 1,\n"
        "  parameter int NUM_LANES = `LANE_N\n"
        ") (\n"
        "  input  logic          clk,\n"
        "  input  logic          rst_n,\n"
        "  input  logic [1:0]    op_i,\n"
        "  input  soc_pkg::bus_t a_i,\n"
        "  input  soc_pkg::bus_t b_i,\n"
        "  output soc_pkg::bus_t y_o,\n"
        "  output logic          zero_o\n"
        ");\n"
        "  import soc_pkg::*;\n"
        "  pkt_t cur_pkt;\n"
        "  st_e  cur_st;\n"
        "  bus_t alu_y;\n"
        "  leaf_alu u_alu (\n"
        "    .clk(clk), .rst_n(rst_n), .op_i(op_i),\n"
        "    .a_i(a_i), .b_i(b_i), .y_o(alu_y), .zero_o(zero_o)\n"
        "  );\n"
        "  generate\n"
        "    if (EN_AUX != 0) begin : gen_aux\n"
        "      bus_t aux_y;\n"
        "      leaf_lane #(.W(16)) u_aux (\n"
        "        .clk(clk), .rst_n(rst_n), .d_i(alu_y), .y_o(aux_y)\n"
        "      );\n"
        "    end\n"
        "  endgenerate\n"
        "  generate\n"
        "    for (genvar i = 0; i < NUM_LANES + 2; i = i + 1) begin : gen_lane\n"
        "      bus_t lane_y;\n"
        "      leaf_lane #(.W(16)) u_lane (\n"
        "        .clk(clk), .rst_n(rst_n), .d_i(a_i), .y_o(lane_y)\n"
        "      );\n"
        "      if ((i % 2) == 0) begin : gen_even\n"
        "        bus_t shadow_y;\n"
        "        leaf_lane #(.W(16)) u_shadow (\n"
        "          .clk(clk), .rst_n(rst_n), .d_i(b_i), .y_o(shadow_y)\n"
        "        );\n"
        "      end\n"
        "    end\n"
        "  endgenerate\n"
        "  always_comb begin\n"
        "    cur_pkt.tag     = 4'h5;\n"
        "    cur_pkt.opcode  = {2'b00, op_i};\n"
        "    cur_pkt.payload = alu_y;\n"
        "    cur_st          = zero_o ? ST_IDLE : ST_ACT;\n"
        "    y_o             = cur_pkt.payload;\n"
        "  end\n"
        "endmodule\n";
    (void)harness.ApplyEdit(kMidPath, mid_m26);
    const StepOutcome s26 = harness.VerifyStep("M26_gen_for_nested_gen_if_expand");
    // soc_top(1) + u_cluster(1) + u_alu(1) + gen_aux.u_aux(1) + 6 u_lane + 3 u_shadow +
    // u_top_lane(1) = 14
    EXPECT_EQ(s26.total_instances, size_t{14u});
    EXPECT_TRUE(ContainsStr(s26.instance_paths, "soc_top.u_cluster.gen_aux.u_aux"));
    EXPECT_TRUE(ContainsStr(s26.instance_paths, "soc_top.u_cluster.gen_lane[4].gen_even.u_shadow"));

    // M27: Override `#(.EN_AUX(0), .NUM_LANES(1))` from `soc_top` -> 3 lanes (0..2) + 2 even
    //      shadows (0, 2) + no aux.
    const std::string top_m27 =
        "`include \"soc_cfg.svh\"\n"
        "module soc_top(\n"
        "  input  logic          clk,\n"
        "  input  logic          rst_n,\n"
        "  input  logic [1:0]    op_i,\n"
        "  input  soc_pkg::bus_t a_i,\n"
        "  input  soc_pkg::bus_t b_i,\n"
        "  output soc_pkg::bus_t y_o,\n"
        "  output logic          zero_o\n"
        ");\n"
        "  import soc_pkg::*;\n"
        "  bus_t top_lane_y;\n"
        "  mid_cluster #(.EN_AUX(0), .NUM_LANES(1)) u_cluster (\n"
        "    .clk(clk), .rst_n(rst_n), .op_i(op_i),\n"
        "    .a_i(a_i), .b_i(b_i), .y_o(y_o), .zero_o(zero_o)\n"
        "  );\n"
        "  leaf_lane #(.W(16)) u_top_lane (\n"
        "    .clk(clk), .rst_n(rst_n), .d_i(b_i), .y_o(top_lane_y)\n"
        "  );\n"
        "endmodule\n";
    (void)harness.ApplyEdit(kTopPath, top_m27);
    const StepOutcome s27 = harness.VerifyStep("M27_gen_param_override_from_top");
    // soc_top(1) + u_cluster(1) + u_alu(1) + 3 u_lane + 2 u_shadow + u_top_lane(1) = 9
    EXPECT_EQ(s27.total_instances, size_t{9u});
    EXPECT_TRUE(!ContainsStr(s27.instance_paths, "soc_top.u_cluster.gen_aux.u_aux"));

    // M28: Add an `else` branch to `generate if (EN_AUX)` instantiating a `leaf_alu` fallback.
    const std::string mid_m28 =
        "`include \"soc_cfg.svh\"\n"
        "module mid_cluster #(\n"
        "  parameter int EN_AUX    = 1,\n"
        "  parameter int NUM_LANES = `LANE_N\n"
        ") (\n"
        "  input  logic          clk,\n"
        "  input  logic          rst_n,\n"
        "  input  logic [1:0]    op_i,\n"
        "  input  soc_pkg::bus_t a_i,\n"
        "  input  soc_pkg::bus_t b_i,\n"
        "  output soc_pkg::bus_t y_o,\n"
        "  output logic          zero_o\n"
        ");\n"
        "  import soc_pkg::*;\n"
        "  pkt_t cur_pkt;\n"
        "  st_e  cur_st;\n"
        "  bus_t alu_y;\n"
        "  leaf_alu u_alu (\n"
        "    .clk(clk), .rst_n(rst_n), .op_i(op_i),\n"
        "    .a_i(a_i), .b_i(b_i), .y_o(alu_y), .zero_o(zero_o)\n"
        "  );\n"
        "  generate\n"
        "    if (EN_AUX != 0) begin : gen_aux\n"
        "      bus_t aux_y;\n"
        "      leaf_lane #(.W(16)) u_aux (\n"
        "        .clk(clk), .rst_n(rst_n), .d_i(alu_y), .y_o(aux_y)\n"
        "      );\n"
        "    end else begin : gen_no_aux\n"
        "      bus_t fb_y;\n"
        "      logic fb_z;\n"
        "      leaf_alu u_aux_fallback (\n"
        "        .clk(clk), .rst_n(rst_n), .op_i(op_i),\n"
        "        .a_i(b_i), .b_i(a_i), .y_o(fb_y), .zero_o(fb_z)\n"
        "      );\n"
        "    end\n"
        "  endgenerate\n"
        "  generate\n"
        "    for (genvar i = 0; i < NUM_LANES + 2; i = i + 1) begin : gen_lane\n"
        "      bus_t lane_y;\n"
        "      leaf_lane #(.W(16)) u_lane (\n"
        "        .clk(clk), .rst_n(rst_n), .d_i(a_i), .y_o(lane_y)\n"
        "      );\n"
        "      if ((i % 2) == 0) begin : gen_even\n"
        "        bus_t shadow_y;\n"
        "        leaf_lane #(.W(16)) u_shadow (\n"
        "          .clk(clk), .rst_n(rst_n), .d_i(b_i), .y_o(shadow_y)\n"
        "        );\n"
        "      end\n"
        "    end\n"
        "  endgenerate\n"
        "  always_comb begin\n"
        "    cur_pkt.tag     = 4'h5;\n"
        "    cur_pkt.opcode  = {2'b00, op_i};\n"
        "    cur_pkt.payload = alu_y;\n"
        "    cur_st          = zero_o ? ST_IDLE : ST_ACT;\n"
        "    y_o             = cur_pkt.payload;\n"
        "  end\n"
        "endmodule\n";
    (void)harness.ApplyEdit(kMidPath, mid_m28);
    const StepOutcome s28 = harness.VerifyStep("M28_gen_if_else_fallback_branch");
    // Now EN_AUX==0 materializes gen_no_aux.u_aux_fallback (+1 instance -> 10 total).
    EXPECT_EQ(s28.total_instances, size_t{10u});
    EXPECT_TRUE(ContainsStr(s28.instance_paths, "soc_top.u_cluster.gen_no_aux.u_aux_fallback"));
  }
}

// =============================================================================
// 5. Suite 2: Real-RTL Differential Test (`ibex_pkg.sv` + `ibex_alu.sv`)
// =============================================================================

[[nodiscard]] std::optional<std::filesystem::path> LocateRealRtlDir() {
  const std::vector<std::filesystem::path> candidates = {
      std::filesystem::path("/Users/mkubavat/Silicon/git/svlang/references/corpus/ibex/rtl"),
      std::filesystem::path("references/corpus/ibex/rtl"),
      std::filesystem::path("../references/corpus/ibex/rtl"),
      std::filesystem::path("../../references/corpus/ibex/rtl"),
      std::filesystem::path("../../../references/corpus/ibex/rtl"),
  };
  for (const auto& dir : candidates) {
    if (std::filesystem::exists(dir / "ibex_pkg.sv") &&
        std::filesystem::exists(dir / "ibex_alu.sv")) {
      return dir;
    }
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<std::string> ReadFileToString(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    return std::nullopt;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

[[nodiscard]] bool ReplaceOnce(std::string& text, std::string_view needle,
                               std::string_view replacement) {
  const size_t pos = text.find(needle);
  if (pos == std::string::npos) {
    return false;
  }
  text.replace(pos, needle.size(), replacement);
  return true;
}

void TestRealRtlDifferentialMutations() {
  const auto rtl_dir = LocateRealRtlDir();
  if (!rtl_dir.has_value()) {
    std::fprintf(stdout,
                 "[SKIP] Real-RTL differential test: reference RTL directory not present.\n");
    return;
  }

  const auto pkg_src_opt = ReadFileToString(*rtl_dir / "ibex_pkg.sv");
  const auto alu_src_opt = ReadFileToString(*rtl_dir / "ibex_alu.sv");
  EXPECT_TRUE(pkg_src_opt.has_value());
  EXPECT_TRUE(alu_src_opt.has_value());
  if (!pkg_src_opt.has_value() || !alu_src_opt.has_value()) {
    return;
  }

  const std::string kHdrPath = "corpus/inc/alu_cfg_override.svh";
  const std::string kPkgPath = "corpus/rtl/ibex_pkg.sv";
  const std::string kAluPath = "corpus/rtl/ibex_alu.sv";

  sv::query::FilelistResult fl;
  fl.include_dirs = {"corpus/inc"};
  fl.files = {kAluPath, kPkgPath};  // Out-of-order to verify package stratum ordering.

  DifferentialWorkspaceHarness harness(fl, std::string("ibex_alu"));

  const std::string hdr_v0 = "`define IBEX_EXTRA_W 8\n";
  const std::string& pkg_v0 = *pkg_src_opt;
  const std::string alu_v0 = "`include \"alu_cfg_override.svh\"\n" + *alu_src_opt;

  harness.SeedFile(kHdrPath, hdr_v0, sv::Durability::kMedium);
  harness.SeedFile(kPkgPath, pkg_v0, sv::Durability::kMedium);
  harness.SeedFile(kAluPath, alu_v0, sv::Durability::kLow);
  harness.Initialize();

  // Baseline real-RTL elaboration + static analysis parity.
  const StepOutcome base = harness.VerifyStep("real_rtl_baseline", /*count_as_mutation=*/false);
  EXPECT_EQ(base.total_instances, size_t{1u});
  EXPECT_EQ(base.port_widths.at("ibex_alu.result_o"), 32u);
  const uint64_t alu_hash_0 = base.unit_interface_hashes.at(kAluPath);
  const uint64_t pkg_hash_0 = base.unit_interface_hashes.at(kPkgPath);

  // R01: Comment & whitespace mutation in ibex_alu.sv -> early cutoff preserves ibex_pkg.sv!
  const std::string alu_r01 = "// R01 real-RTL comment mutation\n\n" + alu_v0 + "\n// eof\n";
  (void)harness.ApplyEdit(kAluPath, alu_r01);
  const StepOutcome r1 = harness.VerifyStep("R01_real_rtl_comment_alu");
  EXPECT_EQ(r1.recomp_delta, 1ULL);
  EXPECT_EQ(r1.unit_interface_hashes.at(kAluPath), alu_hash_0);
  EXPECT_EQ(r1.incremental_fp, base.incremental_fp);

  // R02: Internal body logic mutation injecting a latch (`ANL-LAT-001`) + macro-sized signal
  //      inside ibex_alu.sv while preserving the module port signature.
  std::string alu_r02 = alu_v0;
  const bool injected_body =
      ReplaceOnce(alu_r02, "endmodule",
                  "  logic [`IBEX_EXTRA_W-1:0] extra_dbg_vec;\n"
                  "  logic extra_latch_q;\n"
                  "  always_comb begin\n"
                  "    extra_dbg_vec = operand_a_i[`IBEX_EXTRA_W-1:0];\n"
                  "    if (multdiv_sel_i) extra_latch_q = extra_dbg_vec[0];\n"
                  "  end\n"
                  "endmodule");
  EXPECT_TRUE(injected_body);
  const size_t base_latches = CountFindingCode(base.report, "ANL-LAT-001");
  (void)harness.ApplyEdit(kAluPath, alu_r02);
  const StepOutcome r2 = harness.VerifyStep("R02_real_rtl_body_latch_and_macro_sig");
  EXPECT_EQ(r2.recomp_delta, 1ULL);
  EXPECT_EQ(r2.unit_interface_hashes.at(kAluPath), alu_hash_0);
  EXPECT_EQ(r2.signal_widths.at("ibex_alu.extra_dbg_vec"), 8u);
  EXPECT_EQ(CountFindingCode(r2.report, "ANL-LAT-001"), base_latches + 1u);

  // R03: Shared header macro mutation (`IBEX_EXTRA_W`: 8 -> 16) -> only ibex_alu.sv re-parses,
  //      ibex_pkg.sv stays cached!
  const auto affected_r03 =
      harness.ApplyEdit(kHdrPath, "`define IBEX_EXTRA_W 16\n", sv::Durability::kMedium);
  EXPECT_TRUE(ContainsStr(affected_r03, kAluPath));
  EXPECT_TRUE(!ContainsStr(affected_r03, kPkgPath));
  const StepOutcome r3 = harness.VerifyStep("R03_real_rtl_macro_widen_16");
  EXPECT_EQ(r3.recomp_delta, 1ULL);
  EXPECT_EQ(r3.signal_widths.at("ibex_alu.extra_dbg_vec"), 16u);

  // R04: Package `ibex_pkg.sv` mutation adding a new localparam -> pkg interface_hash changes
  //      and invalidates importer `ibex_alu.sv`!
  std::string pkg_r04 = pkg_v0;
  const bool mutated_pkg = ReplaceOnce(
      pkg_r04, "endpackage", "  localparam int IBEX_DIFF_TAG = 32'hCAFE_0001;\nendpackage");
  EXPECT_TRUE(mutated_pkg);
  (void)harness.ApplyEdit(kPkgPath, pkg_r04, sv::Durability::kMedium);
  const StepOutcome r4 = harness.VerifyStep("R04_real_rtl_pkg_localparam_mutation");
  EXPECT_TRUE(r4.unit_interface_hashes.at(kPkgPath) != pkg_hash_0);
  EXPECT_EQ(r4.recomp_delta, 2ULL);  // Both ibex_pkg.sv and importing ibex_alu.sv re-parse!

  // R05: Port signature mutation on `ibex_alu.sv` adding `output logic [31:0] debug_sum_o`
  //      and resolving the injected latch cleanly.
  std::string alu_r05 = alu_v0;
  const bool added_port = ReplaceOnce(alu_r05, "  output logic              is_equal_result_o\n);",
                                      "  output logic              is_equal_result_o,\n"
                                      "  output logic [31:0]       debug_sum_o\n);");
  const bool drove_port =
      ReplaceOnce(alu_r05, "endmodule",
                  "  logic [`IBEX_EXTRA_W-1:0] extra_dbg_vec;\n"
                  "  assign extra_dbg_vec = operand_b_i[`IBEX_EXTRA_W-1:0];\n"
                  "  assign debug_sum_o   = adder_result ^ {16'h0, extra_dbg_vec};\n"
                  "endmodule");
  EXPECT_TRUE(added_port && drove_port);
  (void)harness.ApplyEdit(kAluPath, alu_r05);
  const StepOutcome r5 = harness.VerifyStep("R05_real_rtl_port_addition");
  EXPECT_TRUE(r5.unit_interface_hashes.at(kAluPath) != alu_hash_0);
  EXPECT_EQ(r5.recomp_delta, 1ULL);
  EXPECT_EQ(r5.port_widths.at("ibex_alu.debug_sum_o"), 32u);
  EXPECT_EQ(CountFindingCode(r5.report, "ANL-LAT-001"), base_latches);
}

void TestCloneDataTypePreservesScopeSegments() {
  sv::syntax::DataType dt;
  dt.kind = sv::syntax::BaseTypeKind::kNamed;
  dt.type_name = "vec_t";
  sv::syntax::ScopeSegment seg;
  seg.name = "C";
  sv::syntax::ClassParamArg arg;
  arg.expr_val = std::make_unique<sv::syntax::Expr>();
  arg.expr_val->node = sv::syntax::IntLiteralExpr{.raw = "16"};
  seg.param_args.push_back(std::move(arg));
  dt.scope_segments.push_back(std::move(seg));

  const sv::syntax::DataType cloned = ast_clone::CloneDataType(dt);
  EXPECT_EQ(cloned.scope_segments.size(), 1u);
  if (cloned.scope_segments.size() == 1u) {
    EXPECT_EQ(cloned.scope_segments[0].name, "C");
    EXPECT_EQ(cloned.scope_segments[0].param_args.size(), 1u);
    if (cloned.scope_segments[0].param_args.size() == 1u &&
        cloned.scope_segments[0].param_args[0].expr_val != nullptr) {
      const auto* lit = std::get_if<sv::syntax::IntLiteralExpr>(
          &cloned.scope_segments[0].param_args[0].expr_val->node);
      EXPECT_TRUE(lit != nullptr && lit->raw == "16");
    }
  }
}

}  // namespace

int main() {
  TestCloneDataTypePreservesScopeSegments();
  TestSyntheticSoc28Mutations();
  TestRealRtlDifferentialMutations();

  if (g_failures == 0) {
    std::fprintf(stdout,
                 "incremental_soundness_test: ALL PASS (%zu differential mutations verified, "
                 "0 semantic divergences)\n",
                 g_total_mutations_verified);
  } else {
    std::fprintf(stderr, "incremental_soundness_test: %d FAILURES (%zu mutations run)\n",
                 g_failures, g_total_mutations_verified);
  }
  return g_failures == 0 ? 0 : 1;
}
