/// @file
/// @brief IEEE 1800-2023 `nettype`, `tagged union`/streaming-operator conformance
///        validators and the top-level compilation-unit conformance dispatcher.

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
// 6b. IEEE 1800-2023 §6.6.7 User-Defined `nettype ... with <res_func>` Validation
// =============================================================================

bool NettypeTypesMatch(const ResolvedType& a, const ResolvedType& b) noexcept {
  if (a.kind == BaseTypeKind::kVoid || b.kind == BaseTypeKind::kVoid) {
    return a.kind == b.kind;
  }
  if (a.kind != b.kind) {
    return false;
  }
  if (a.kind == BaseTypeKind::kNamed && !a.type_name.empty() && !b.type_name.empty() &&
      a.type_name != b.type_name) {
    return false;
  }
  if ((a.kind == BaseTypeKind::kStructPacked || a.kind == BaseTypeKind::kUnionPacked ||
       a.kind == BaseTypeKind::kUnionTagged) &&
      !a.struct_fields.empty() && !b.struct_fields.empty()) {
    if (a.struct_fields.size() != b.struct_fields.size()) {
      return false;
    }
    for (size_t i = 0; i < a.struct_fields.size(); ++i) {
      if (a.struct_fields[i].name != b.struct_fields[i].name) {
        return false;
      }
    }
    return true;
  }
  if (a.width != 0u && b.width != 0u && a.width != b.width) {
    return false;
  }
  return true;
}

// =============================================================================
// 6d. IEEE 1800-2023 §7.3.2 / §11.9 / §12.6 `tagged union` / `matches` and
//     §11.4.14 Streaming Slice Validation
// =============================================================================

// A subscript on an unpacked array may select an entire vectored net.
// Reject the first packed select, respecting lexical shadowing.
bool IsVectoredNet(const Expr* base, const ScopeContext& ctx, const DesignIndex& index) {
  size_t unpacked = 0;
  while (base != nullptr) {
    const auto* ix = std::get_if<IndexExpr>(&base->node);
    if (ix == nullptr) {
      break;
    }
    ++unpacked;
    base = ix->base.get();
  }
  const auto* id = base != nullptr ? std::get_if<IdentExpr>(&base->node) : nullptr;
  if (id == nullptr || !id->package_scope.empty() || !id->scope_chain.empty()) {
    return false;
  }
  const auto matches = [unpacked](const auto* decl) {
    return decl != nullptr && decl->type.is_vectored && decl->unpacked_dims.size() == unpacked;
  };
  if (const auto it = ctx.local_vars.find(id->name); it != ctx.local_vars.end()) {
    return matches(it->second);
  }
  if (ctx.subprogram_decl != nullptr) {
    for (const auto& arg : ctx.subprogram_decl->args) {
      if (arg.name == id->name) {
        return false;
      }
    }
  }
  const auto sym = index.LookupVisibleSymbol(id->name, ctx);
  return sym.kind == ScopedSymbolResult::Kind::kVar && sym.var_sym != nullptr &&
         (matches(sym.var_sym->decl) || matches(sym.var_sym->port_decl));
}

}  // namespace

Status ValidateNettypeDecls(const CompilationUnit& unit, const DesignIndex& index,
                            const TypeResolver& resolver,
                            const EmitConformanceErrorFn& emit_error) {
  auto check_items = [&](const std::vector<ModuleItem>& items, const ScopeContext& ctx,
                         auto& self) -> Status {
    for (const ModuleItem& item : items) {
      if (const auto* td = std::get_if<TypedefDecl>(&item.node);
          td != nullptr && td->is_nettype && !td->nettype_resolve_fn.empty()) {
        const std::string fn_name = td->nettype_resolve_fn.Str();
        const std::string pkg_name = td->nettype_resolve_pkg.Str();
        const ScopedSymbolResult sym = !pkg_name.empty()
                                           ? index.LookupScopedSymbol(pkg_name, fn_name)
                                           : index.LookupVisibleSymbol(fn_name, ctx);
        if (!sym || sym.kind != ScopedSymbolResult::Kind::kSubprogram ||
            sym.subprogram_sym == nullptr || sym.subprogram_sym->decl == nullptr) {
          SV_RETURN_IF_ERROR(emit_error(
              sv::Format("undeclared resolution function '{}' in nettype '{}'", fn_name, td->name),
              td->loc));
          continue;
        }
        const SubprogramDecl& fn = *sym.subprogram_sym->decl;
        if (fn.is_task) {
          SV_RETURN_IF_ERROR(emit_error(
              sv::Format("resolution function '{}' of nettype '{}' must be a function, not a task",
                         fn_name, td->name),
              td->loc));
          continue;
        }
        ScopeContext fn_ctx;
        if (sym.subprogram_sym->owner_kind == ScopeKind::kPackage) {
          fn_ctx = resolver.MakePackageScope(sym.subprogram_sym->owner_id);
        } else if (sym.subprogram_sym->owner_kind == ScopeKind::kModule) {
          fn_ctx = resolver.MakeModuleScope(sym.subprogram_sym->owner_id);
        } else if (sym.subprogram_sym->owner_kind == ScopeKind::kClass) {
          fn_ctx = resolver.MakeClassScope(sym.subprogram_sym->owner_id);
        }
        const ResolvedType nt_rt = resolver.ResolveDataType(td->type, ctx);
        const ResolvedType ret_rt = resolver.ResolveDataType(fn.return_type, fn_ctx);
        if (ret_rt.kind == BaseTypeKind::kVoid) {
          SV_RETURN_IF_ERROR(
              emit_error(sv::Format("resolution function '{}' of nettype '{}' cannot be void",
                                    fn_name, td->name),
                         td->loc));
        } else if (!NettypeTypesMatch(ret_rt, nt_rt)) {
          SV_RETURN_IF_ERROR(emit_error(
              sv::Format("resolution function '{}' return type does not match nettype '{}' type",
                         fn_name, td->name),
              td->loc));
        }
        if (fn.args.size() != 1u) {
          SV_RETURN_IF_ERROR(
              emit_error(sv::Format("resolution function '{}' of nettype '{}' must take exactly 1 "
                                    "dynamic-array input argument",
                                    fn_name, td->name),
                         td->loc));
          continue;
        }
        const SubprogramArg& arg = fn.args[0];
        if (arg.dir != PortDir::kInput && arg.dir != PortDir::kNone) {
          SV_RETURN_IF_ERROR(emit_error(
              sv::Format("argument '{}' of resolution function '{}' for nettype '{}' must be an "
                         "'input'",
                         arg.name, fn_name, td->name),
              td->loc));
        }
        const bool is_1d_dyn =
            arg.unpacked_dims.size() == 1u && arg.unpacked_dims[0].kind == RangeDim::Kind::kDynamic;
        if (!is_1d_dyn) {
          SV_RETURN_IF_ERROR(emit_error(
              sv::Format("argument '{}' of resolution function '{}' for nettype '{}' must be a "
                         "1-D dynamic array 'T []'",
                         arg.name, fn_name, td->name),
              td->loc));
        }
        const ResolvedType arg_rt = resolver.ResolveDataType(arg.type, fn_ctx);
        if (!NettypeTypesMatch(arg_rt, nt_rt)) {
          SV_RETURN_IF_ERROR(emit_error(
              sv::Format("argument type of resolution function '{}' does not match nettype '{}' "
                         "data type",
                         fn_name, td->name),
              td->loc));
        }
      } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
        SV_RETURN_IF_ERROR(self(gif->then_items, ctx, self));
        SV_RETURN_IF_ERROR(self(gif->else_items, ctx, self));
      } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
        SV_RETURN_IF_ERROR(self(gfor->body_items, ctx, self));
      }
    }
    return OkStatus();
  };

  SV_RETURN_IF_ERROR(check_items(unit.unit_items, ScopeContext{}, check_items));
  for (const auto& iso : unit.isolated_unit_items) {
    SV_RETURN_IF_ERROR(check_items(iso, ScopeContext{}, check_items));
  }
  for (const PackageDecl& pkg : unit.packages) {
    ScopeContext pctx;
    if (const PackageSymbol* ps = index.FindPackage(pkg.name); ps != nullptr) {
      pctx = resolver.MakePackageScope(ps->id);
    }
    SV_RETURN_IF_ERROR(check_items(pkg.items, pctx, check_items));
  }
  for (const ModuleDecl& mod : unit.modules) {
    ScopeContext mctx;
    if (const ModuleSymbol* ms = index.FindModule(mod.name); ms != nullptr) {
      mctx = resolver.MakeModuleScope(ms->id);
    }
    SV_RETURN_IF_ERROR(check_items(mod.items, mctx, check_items));
  }
  return OkStatus();
}

Status ValidateTaggedAndStream(const CompilationUnit& unit, const DesignIndex& index,
                               const TypeResolver& resolver,
                               const EmitConformanceErrorFn& emit_error) {
  auto validate_tagged_rhs = [&](const ResolvedType& target_rt, const TaggedExpr& te,
                                 SourceLoc loc) -> Status {
    if (target_rt.kind != BaseTypeKind::kUnionTagged) {
      if (target_rt.kind != BaseTypeKind::kNamed) {
        return emit_error("tagged union expression requires a tagged union target type", loc);
      }
      return OkStatus();
    }
    for (const ResolvedStructField& sf : target_rt.struct_fields) {
      if (sf.name == te.member) {
        const bool is_void_member = sf.is_void;
        if (is_void_member && te.value != nullptr) {
          return emit_error(
              sv::Format("void tagged union member '{}' cannot take a value", te.member), loc);
        }
        if (!is_void_member && te.value == nullptr) {
          return emit_error(
              sv::Format("tagged union member '{}' requires a value expression", te.member), loc);
        }
        return OkStatus();
      }
    }
    return emit_error(sv::Format("tagged union has no member '{}'", te.member), loc);
  };

  auto walk_expr = [&](const Expr* e, const ScopeContext& ctx, auto& self) -> Status {
    if (e == nullptr) {
      return OkStatus();
    }
    return std::visit(
        [&](const auto& node) -> Status {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, MatchesExpr>) {
            SV_RETURN_IF_ERROR(self(node.expr.get(), ctx, self));
            SV_RETURN_IF_ERROR(self(node.literal_pat.get(), ctx, self));
            if (!node.member.empty() && node.expr != nullptr) {
              const ExprTypeResult sr = resolver.TypeOf(*node.expr, ctx);
              if (sr.is_valid) {
                if (sr.type.kind != BaseTypeKind::kUnionTagged) {
                  return emit_error("'tagged' pattern requires a tagged union expression", e->loc);
                }
                const ResolvedStructField* found = nullptr;
                for (const ResolvedStructField& sf : sr.type.struct_fields) {
                  if (sf.name == node.member) {
                    found = &sf;
                    break;
                  }
                }
                if (found == nullptr) {
                  return emit_error(sv::Format("tagged union has no member '{}'", node.member),
                                    e->loc);
                }
                if (found->is_void && (!node.bind_var.empty() || node.literal_pat != nullptr)) {
                  return emit_error(
                      sv::Format("void tagged union member '{}' cannot have a subpattern",
                                 node.member),
                      e->loc);
                }
              }
            }
          } else if constexpr (std::is_same_v<T, StreamExpr>) {
            if (node.slice_expr != nullptr) {
              if (const auto* il = std::get_if<IntLiteralExpr>(&node.slice_expr->node);
                  il != nullptr) {
                int64_t val = 0;
                const auto [ptr, ec] =
                    std::from_chars(il->raw.data(), il->raw.data() + il->raw.size(), val);
                if (ec == std::errc{} && ptr == il->raw.data() + il->raw.size() && val <= 0) {
                  return emit_error("streaming operator slice size must be a positive integer",
                                    e->loc);
                }
              }
              SV_RETURN_IF_ERROR(self(node.slice_expr.get(), ctx, self));
            }
            for (const ExprPtr& el : node.elements) {
              SV_RETURN_IF_ERROR(self(el.get(), ctx, self));
            }
          } else if constexpr (std::is_same_v<T, IndexExpr> || std::is_same_v<T, SliceExpr>) {
            if (IsVectoredNet(node.base.get(), ctx, index)) {
              return emit_error(
                  "bit-selects and part-selects of vectored nets are disallowed "
                  "(IEEE 1800-2023 §6.9.2)",
                  e->loc);
            }
            SV_RETURN_IF_ERROR(self(node.base.get(), ctx, self));
            if constexpr (std::is_same_v<T, IndexExpr>) {
              return self(node.index.get(), ctx, self);
            } else {
              SV_RETURN_IF_ERROR(self(node.lhs.get(), ctx, self));
              return self(node.rhs.get(), ctx, self);
            }
          } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            SV_RETURN_IF_ERROR(self(node.lhs.get(), ctx, self));
            return self(node.rhs.get(), ctx, self);
          } else if constexpr (std::is_same_v<T, UnaryExpr>) {
            return self(node.operand.get(), ctx, self);
          } else if constexpr (std::is_same_v<T, TernaryExpr>) {
            SV_RETURN_IF_ERROR(self(node.cond.get(), ctx, self));
            SV_RETURN_IF_ERROR(self(node.then_expr.get(), ctx, self));
            return self(node.else_expr.get(), ctx, self);
          } else if constexpr (std::is_same_v<T, TaggedExpr>) {
            return self(node.value.get(), ctx, self);
          } else if constexpr (std::is_same_v<T, CallExpr>) {
            for (const ExprPtr& arg : node.args) {
              SV_RETURN_IF_ERROR(self(arg.get(), ctx, self));
            }
          } else if constexpr (std::is_same_v<T, ConcatExpr>) {
            for (const ExprPtr& el : node.elements) {
              SV_RETURN_IF_ERROR(self(el.get(), ctx, self));
            }
          }
          return OkStatus();
        },
        e->node);
  };

  auto walk_stmt = [&](const Stmt* s, const ScopeContext& ctx, auto& self) -> Status {
    if (s == nullptr) {
      return OkStatus();
    }
    return std::visit(
        [&](const auto& node) -> Status {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, BlockStmt>) {
            ScopeContext inner = ctx;
            for (const VarDecl& lv : node.local_vars) {
              inner.local_vars.insert_or_assign(lv.name, &lv);
              if (lv.init != nullptr) {
                if (const auto* te = std::get_if<TaggedExpr>(&lv.init->node); te != nullptr) {
                  const ResolvedType rt = resolver.ResolveDataType(lv.type, inner);
                  SV_RETURN_IF_ERROR(validate_tagged_rhs(rt, *te, lv.init->loc));
                }
                SV_RETURN_IF_ERROR(walk_expr(lv.init.get(), inner, walk_expr));
              }
            }
            for (const StmtPtr& st : node.stmts) {
              SV_RETURN_IF_ERROR(self(st.get(), inner, self));
            }
          } else if constexpr (std::is_same_v<T, AssignStmt>) {
            if (node.lhs != nullptr && node.rhs != nullptr) {
              if (const auto* te = std::get_if<TaggedExpr>(&node.rhs->node); te != nullptr) {
                const ExprTypeResult lt = resolver.TypeOf(*node.lhs, ctx);
                if (lt.is_valid) {
                  SV_RETURN_IF_ERROR(validate_tagged_rhs(lt.type, *te, node.rhs->loc));
                }
              }
            }
            SV_RETURN_IF_ERROR(walk_expr(node.lhs.get(), ctx, walk_expr));
            SV_RETURN_IF_ERROR(walk_expr(node.rhs.get(), ctx, walk_expr));
          } else if constexpr (std::is_same_v<T, ExprStmt>) {
            return walk_expr(node.expr.get(), ctx, walk_expr);
          } else if constexpr (std::is_same_v<T, IfStmt>) {
            SV_RETURN_IF_ERROR(walk_expr(node.cond.get(), ctx, walk_expr));
            SV_RETURN_IF_ERROR(self(node.then_branch.get(), ctx, self));
            return self(node.else_branch.get(), ctx, self);
          } else if constexpr (std::is_same_v<T, CaseStmt>) {
            SV_RETURN_IF_ERROR(walk_expr(node.selector.get(), ctx, walk_expr));
            const ExprTypeResult scrut =
                node.selector != nullptr ? resolver.TypeOf(*node.selector, ctx) : ExprTypeResult{};
            for (const CaseItem& ci : node.items) {
              for (const ExprPtr& pat : ci.patterns) {
                if (pat != nullptr && scrut.is_valid &&
                    scrut.type.kind == BaseTypeKind::kUnionTagged) {
                  if (const auto* te = std::get_if<TaggedExpr>(&pat->node); te != nullptr) {
                    bool found = false;
                    for (const ResolvedStructField& sf : scrut.type.struct_fields) {
                      if (sf.name == te->member) {
                        found = true;
                        break;
                      }
                    }
                    if (!found) {
                      return emit_error(sv::Format("tagged union has no member '{}'", te->member),
                                        pat->loc);
                    }
                  }
                }
                SV_RETURN_IF_ERROR(walk_expr(pat.get(), ctx, walk_expr));
              }
              SV_RETURN_IF_ERROR(self(ci.body.get(), ctx, self));
            }
          } else if constexpr (std::is_same_v<T, ForStmt>) {
            ScopeContext inner = ctx;
            for (const VarDecl& iv : node.init_vars) {
              inner.local_vars.insert_or_assign(iv.name, &iv);
            }
            SV_RETURN_IF_ERROR(walk_expr(node.cond.get(), inner, walk_expr));
            return self(node.body.get(), inner, self);
          } else if constexpr (std::is_same_v<T, ForeachStmt> || std::is_same_v<T, WhileStmt> ||
                               std::is_same_v<T, RepeatStmt> || std::is_same_v<T, ForeverStmt> ||
                               std::is_same_v<T, DelayStmt> || std::is_same_v<T, EventCtrlStmt> ||
                               std::is_same_v<T, WaitStmt> || std::is_same_v<T, CycleDelayStmt>) {
            return self(node.body.get(), ctx, self);
          } else if constexpr (std::is_same_v<T, ReturnStmt>) {
            return walk_expr(node.value.get(), ctx, walk_expr);
          } else if constexpr (std::is_same_v<T, ImmediateAssertStmt> ||
                               std::is_same_v<T, WaitOrderStmt> || std::is_same_v<T, ExpectStmt>) {
            SV_RETURN_IF_ERROR(self(node.pass_stmt.get(), ctx, self));
            return self(node.fail_stmt.get(), ctx, self);
          }
          return OkStatus();
        },
        s->node);
  };

  auto walk_items = [&](const std::vector<ModuleItem>& items, const ScopeContext& ctx,
                        auto& self) -> Status {
    for (const ModuleItem& item : items) {
      Status st = std::visit(
          [&](const auto& node) -> Status {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, ContinuousAssignDecl>) {
              if (node.lhs != nullptr && node.rhs != nullptr) {
                if (const auto* te = std::get_if<TaggedExpr>(&node.rhs->node); te != nullptr) {
                  const ExprTypeResult lt = resolver.TypeOf(*node.lhs, ctx);
                  if (lt.is_valid) {
                    SV_RETURN_IF_ERROR(validate_tagged_rhs(lt.type, *te, node.rhs->loc));
                  }
                }
              }
              SV_RETURN_IF_ERROR(walk_expr(node.lhs.get(), ctx, walk_expr));
              return walk_expr(node.rhs.get(), ctx, walk_expr);
            } else if constexpr (std::is_same_v<T, VarDecl>) {
              if (node.init != nullptr) {
                if (const auto* te = std::get_if<TaggedExpr>(&node.init->node); te != nullptr) {
                  const ResolvedType rt = resolver.ResolveDataType(node.type, ctx);
                  SV_RETURN_IF_ERROR(validate_tagged_rhs(rt, *te, node.init->loc));
                }
                return walk_expr(node.init.get(), ctx, walk_expr);
              }
            } else if constexpr (std::is_same_v<T, ProcessDecl>) {
              return walk_stmt(node.body.get(), ctx, walk_stmt);
            } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
              ScopeContext sctx = ctx;
              sctx.subprogram_decl = &node;
              for (const VarDecl& lv : node.local_vars) {
                sctx.local_vars.insert_or_assign(lv.name, &lv);
              }
              for (const StmtPtr& body_stmt : node.body) {
                SV_RETURN_IF_ERROR(walk_stmt(body_stmt.get(), sctx, walk_stmt));
              }
            } else if constexpr (std::is_same_v<T, GenerateIfDecl>) {
              SV_RETURN_IF_ERROR(self(node.then_items, ctx, self));
              return self(node.else_items, ctx, self);
            } else if constexpr (std::is_same_v<T, GenerateForDecl>) {
              return self(node.body_items, ctx, self);
            }
            return OkStatus();
          },
          item.node);
      SV_RETURN_IF_ERROR(st);
    }
    return OkStatus();
  };

  SV_RETURN_IF_ERROR(walk_items(unit.unit_items, ScopeContext{}, walk_items));
  for (const auto& iso : unit.isolated_unit_items) {
    SV_RETURN_IF_ERROR(walk_items(iso, ScopeContext{}, walk_items));
  }
  for (const PackageDecl& pkg : unit.packages) {
    ScopeContext pctx;
    if (const PackageSymbol* ps = index.FindPackage(pkg.name); ps != nullptr) {
      pctx = resolver.MakePackageScope(ps->id);
    }
    SV_RETURN_IF_ERROR(walk_items(pkg.items, pctx, walk_items));
  }
  for (const ModuleDecl& mod : unit.modules) {
    ScopeContext mctx;
    if (const ModuleSymbol* ms = index.FindModule(mod.name); ms != nullptr) {
      mctx = resolver.MakeModuleScope(ms->id);
    }
    SV_RETURN_IF_ERROR(walk_items(mod.items, mctx, walk_items));
  }
  return OkStatus();
}

Status ValidateUnitConformanceSemantics(
    const CompilationUnit& unit, const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    const ElabScopeEnv& unit_scope, const EmitConformanceErrorFn& emit_error,
    const EmitConformanceCodedErrorFn& emit_coded, bool vcs_compat) {
  const EmitConformanceCodedErrorFn coded_fn =
      emit_coded ? emit_coded
                 : EmitConformanceCodedErrorFn(
                       [&](DiagnosticCode /*code*/, std::string msg, SourceLoc loc) -> Status {
                         return emit_error(std::move(msg), loc);
                       });

  // 1. IEEE 1800-2023 §8.7 `new` expression context across all scopes.
  SV_RETURN_IF_ERROR(ValidateNewItems(unit.unit_items, emit_error));
  for (const PackageDecl& pkg : unit.packages) {
    SV_RETURN_IF_ERROR(ValidateNewItems(pkg.items, emit_error));
  }
  for (const ModuleDecl& mod : unit.modules) {
    SV_RETURN_IF_ERROR(ValidateNewItems(mod.items, emit_error));
  }

  // 2. IEEE 1800-2023 OOP override specifiers, inheritance cycles, `new(default)`,
  //    `covergroup extends`, and out-of-block constraint specifier parity.
  SV_RETURN_IF_ERROR(ValidateOopAndOverrides(unit, emit_error));

  // 2b. IEEE 1800-2012 §8.26 interface class conformance (E3019) &
  //     IEEE 1800-2005 §8.18 local/protected member access control (E3020).
  {
    const DesignIndex index = DesignIndex::Build(unit);
    const TypeResolver resolver(index);
    SV_RETURN_IF_ERROR(ValidateInterfaceClassConformance(index, coded_fn));
    SV_RETURN_IF_ERROR(ValidateClassConstraints(index, emit_error));
    SV_RETURN_IF_ERROR(ValidateClassMemberAccess(unit, index, resolver, coded_fn));
    SV_RETURN_IF_ERROR(ValidateNettypeDecls(unit, index, resolver, emit_error));
    SV_RETURN_IF_ERROR(ValidateAbstractConstAndExternClasses(unit, index, resolver, emit_error));
    SV_RETURN_IF_ERROR(ValidateTaggedAndStream(unit, index, resolver, emit_error));
  }

  // 3. IEEE 1800-2023 Clause 35 DPI-C import/export validation.
  SV_RETURN_IF_ERROR(ValidateDpiScope(unit.unit_items, emit_error));
  for (const PackageDecl& pkg : unit.packages) {
    SV_RETURN_IF_ERROR(ValidateDpiScope(pkg.items, emit_error));
  }
  for (const ModuleDecl& mod : unit.modules) {
    SV_RETURN_IF_ERROR(ValidateDpiScope(mod.items, emit_error));
  }

  // 4. IEEE 1800-2023 Clauses 14, 17, 24 clocking, checker, and program restrictions.
  SV_RETURN_IF_ERROR(ValidateClauses14_17_24(unit, pkg_envs, unit_scope, emit_error));

  // 5. IEEE 1800-2023 §6.21 implicit-static procedural variable initializer restriction.
  if (!vcs_compat) {
    SV_RETURN_IF_ERROR(ValidateImplicitStaticUnit(unit, emit_error));
  }

  return OkStatus();
}

}  // namespace sv::sema::detail
