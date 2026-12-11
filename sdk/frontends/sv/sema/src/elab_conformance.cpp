// =============================================================================
// elab_conformance.cpp — IEEE 1800-2023 Semantic Conformance Checks
// =============================================================================

#include "elab_conformance.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "sv/base/format.hpp"

namespace sv::sema::detail {

using namespace sv::syntax;
using sv::syntax::NetKind;

namespace {

// =============================================================================
// 1. IEEE 1800-2023 §8.7 `new` Expression Context Validation
// =============================================================================

Status ValidateNewExpr(const Expr* e, bool allow_top_level_new,
                       const EmitConformanceErrorFn& emit_error) {
  if (e == nullptr) {
    return OkStatus();
  }
  return std::visit(
      [&](const auto& node) -> Status {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, NewExpr>) {
          if (!allow_top_level_new) {
            SV_RETURN_IF_ERROR(emit_error(
                "'new' is only legal on the right-hand side of a variable declaration or blocking "
                "assignment (IEEE 1800-2023 §8.7)",
                e->loc));
          }
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.array_size.get(), false, emit_error));
          for (const ExprPtr& arg : node.args) {
            SV_RETURN_IF_ERROR(ValidateNewExpr(arg.get(), false, emit_error));
          }
        } else if constexpr (std::is_same_v<T, AssignExpr>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.lhs.get(), false, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateNewExpr(node.rhs.get(), !node.compound_op.has_value(), emit_error));
        } else if constexpr (std::is_same_v<T, MemberExpr>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.base.get(), false, emit_error));
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.base.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.index.get(), false, emit_error));
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.base.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.lhs.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.rhs.get(), false, emit_error));
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          for (const ExprPtr& el : node.elements) {
            SV_RETURN_IF_ERROR(ValidateNewExpr(el.get(), false, emit_error));
          }
        } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.count.get(), false, emit_error));
          for (const ExprPtr& el : node.elements) {
            SV_RETURN_IF_ERROR(ValidateNewExpr(el.get(), false, emit_error));
          }
        } else if constexpr (std::is_same_v<T, AssignPatternExpr>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.size_expr.get(), false, emit_error));
          for (const PatternItem& it : node.items) {
            SV_RETURN_IF_ERROR(ValidateNewExpr(it.value.get(), false, emit_error));
          }
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.operand.get(), false, emit_error));
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.lhs.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.rhs.get(), false, emit_error));
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.cond.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.then_expr.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.else_expr.get(), false, emit_error));
        } else if constexpr (std::is_same_v<T, InsideExpr>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.value.get(), false, emit_error));
          for (const InsideRange& r : node.ranges) {
            SV_RETURN_IF_ERROR(ValidateNewExpr(r.low.get(), false, emit_error));
            SV_RETURN_IF_ERROR(ValidateNewExpr(r.high.get(), false, emit_error));
          }
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.callee.get(), false, emit_error));
          for (const ExprPtr& arg : node.args) {
            SV_RETURN_IF_ERROR(ValidateNewExpr(arg.get(), false, emit_error));
          }
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.array_with_expr.get(), false, emit_error));
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.width_expr.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.operand.get(), false, emit_error));
        } else if constexpr (std::is_same_v<T, TaggedExpr>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.value.get(), false, emit_error));
        } else if constexpr (std::is_same_v<T, MatchesExpr>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.expr.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.literal_pat.get(), false, emit_error));
        } else if constexpr (std::is_same_v<T, StreamExpr>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.slice_expr.get(), false, emit_error));
          for (const ExprPtr& el : node.elements) {
            SV_RETURN_IF_ERROR(ValidateNewExpr(el.get(), false, emit_error));
          }
        }
        return OkStatus();
      },
      e->node);
}

Status ValidateNewStmt(const Stmt* s, const EmitConformanceErrorFn& emit_error) {
  if (s == nullptr) {
    return OkStatus();
  }
  return std::visit(
      [&](const auto& node) -> Status {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockStmt>) {
          for (const VarDecl& lv : node.local_vars) {
            SV_RETURN_IF_ERROR(ValidateNewExpr(lv.init.get(), true, emit_error));
          }
          for (const StmtPtr& sub : node.stmts) {
            SV_RETURN_IF_ERROR(ValidateNewStmt(sub.get(), emit_error));
          }
        } else if constexpr (std::is_same_v<T, ForkStmt>) {
          for (const VarDecl& lv : node.locals) {
            SV_RETURN_IF_ERROR(ValidateNewExpr(lv.init.get(), true, emit_error));
          }
          for (const StmtPtr& br : node.branches) {
            SV_RETURN_IF_ERROR(ValidateNewStmt(br.get(), emit_error));
          }
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.lhs.get(), false, emit_error));
          const bool legal_rhs =
              node.kind == AssignKind::kBlocking && !node.compound_op.has_value();
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.rhs.get(), legal_rhs, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.intra_delay.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.intra_cycle_delay.get(), false, emit_error));
        } else if constexpr (std::is_same_v<T, ForceReleaseStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.lhs.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.rhs.get(), false, emit_error));
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.expr.get(), false, emit_error));
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.cond.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewStmt(node.then_branch.get(), emit_error));
          SV_RETURN_IF_ERROR(ValidateNewStmt(node.else_branch.get(), emit_error));
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.selector.get(), false, emit_error));
          for (const CaseItem& ci : node.items) {
            for (const ExprPtr& pat : ci.patterns) {
              SV_RETURN_IF_ERROR(ValidateNewExpr(pat.get(), false, emit_error));
            }
            SV_RETURN_IF_ERROR(ValidateNewStmt(ci.body.get(), emit_error));
          }
        } else if constexpr (std::is_same_v<T, ForStmt>) {
          for (const VarDecl& iv : node.init_vars) {
            SV_RETURN_IF_ERROR(ValidateNewExpr(iv.init.get(), true, emit_error));
          }
          for (const StmtPtr& st : node.init_stmts) {
            SV_RETURN_IF_ERROR(ValidateNewStmt(st.get(), emit_error));
          }
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.cond.get(), false, emit_error));
          for (const StmtPtr& st : node.step_stmts) {
            SV_RETURN_IF_ERROR(ValidateNewStmt(st.get(), emit_error));
          }
          SV_RETURN_IF_ERROR(ValidateNewStmt(node.body.get(), emit_error));
        } else if constexpr (std::is_same_v<T, ForeachStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.array_expr.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewStmt(node.body.get(), emit_error));
        } else if constexpr (std::is_same_v<T, WhileStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.cond.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewStmt(node.body.get(), emit_error));
        } else if constexpr (std::is_same_v<T, RepeatStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.count.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewStmt(node.body.get(), emit_error));
        } else if constexpr (std::is_same_v<T, ForeverStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewStmt(node.body.get(), emit_error));
        } else if constexpr (std::is_same_v<T, DelayStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.delay.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewStmt(node.body.get(), emit_error));
        } else if constexpr (std::is_same_v<T, EventCtrlStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewStmt(node.body.get(), emit_error));
        } else if constexpr (std::is_same_v<T, WaitStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.cond.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewStmt(node.body.get(), emit_error));
        } else if constexpr (std::is_same_v<T, TriggerStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.event_expr.get(), false, emit_error));
        } else if constexpr (std::is_same_v<T, CycleDelayStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.cycles.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewStmt(node.body.get(), emit_error));
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.value.get(), false, emit_error));
        } else if constexpr (std::is_same_v<T, ImmediateAssertStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.cond.get(), false, emit_error));
          SV_RETURN_IF_ERROR(ValidateNewStmt(node.pass_stmt.get(), emit_error));
          SV_RETURN_IF_ERROR(ValidateNewStmt(node.fail_stmt.get(), emit_error));
        }
        return OkStatus();
      },
      s->node);
}

Status ValidateNewSubprogram(const SubprogramDecl& sub, const EmitConformanceErrorFn& emit_error) {
  for (const SubprogramArg& arg : sub.args) {
    SV_RETURN_IF_ERROR(ValidateNewExpr(arg.default_value.get(), false, emit_error));
  }
  for (const VarDecl& lv : sub.local_vars) {
    SV_RETURN_IF_ERROR(ValidateNewExpr(lv.init.get(), true, emit_error));
  }
  for (const StmtPtr& st : sub.body) {
    SV_RETURN_IF_ERROR(ValidateNewStmt(st.get(), emit_error));
  }
  return OkStatus();
}

Status ValidateNewClass(const ClassDecl& cls, const EmitConformanceErrorFn& emit_error) {
  for (const VarDecl& f : cls.fields) {
    SV_RETURN_IF_ERROR(ValidateNewExpr(f.init.get(), true, emit_error));
  }
  for (const SubprogramDecl& m : cls.methods) {
    SV_RETURN_IF_ERROR(ValidateNewSubprogram(m, emit_error));
  }
  for (const ClassDecl& nested : cls.nested_classes) {
    SV_RETURN_IF_ERROR(ValidateNewClass(nested, emit_error));
  }
  return OkStatus();
}

Status ValidateNewItems(const std::vector<ModuleItem>& items,
                        const EmitConformanceErrorFn& emit_error) {
  for (const ModuleItem& item : items) {
    Status st = std::visit(
        [&](const auto& node) -> Status {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, VarDecl>) {
            return ValidateNewExpr(node.init.get(), true, emit_error);
          } else if constexpr (std::is_same_v<T, ContinuousAssignDecl>) {
            SV_RETURN_IF_ERROR(ValidateNewExpr(node.lhs.get(), false, emit_error));
            return ValidateNewExpr(node.rhs.get(), false, emit_error);
          } else if constexpr (std::is_same_v<T, ProcessDecl>) {
            return ValidateNewStmt(node.body.get(), emit_error);
          } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
            return ValidateNewSubprogram(node, emit_error);
          } else if constexpr (std::is_same_v<T, ClassDecl>) {
            return ValidateNewClass(node, emit_error);
          } else if constexpr (std::is_same_v<T, GenerateIfDecl>) {
            SV_RETURN_IF_ERROR(ValidateNewItems(node.then_items, emit_error));
            return ValidateNewItems(node.else_items, emit_error);
          } else if constexpr (std::is_same_v<T, GenerateForDecl>) {
            return ValidateNewItems(node.body_items, emit_error);
          }
          return OkStatus();
        },
        item.node);
    SV_RETURN_IF_ERROR(st);
  }
  return OkStatus();
}

// =============================================================================
// 2. IEEE 1800-2023 OOP Override, Inheritance Cycle, Ctor & Covergroup Checks
// =============================================================================

void IndexClassesRecursive(
    const ClassDecl& cls, std::vector<const ClassDecl*>& order,
    std::unordered_map<std::string, std::vector<const ClassDecl*>>& by_name) {
  order.push_back(&cls);
  by_name[cls.name].push_back(&cls);
  for (const ClassDecl& nested : cls.nested_classes) {
    IndexClassesRecursive(nested, order, by_name);
  }
}

void CollectClassesAndOobConstraints(
    const std::vector<ModuleItem>& items, std::vector<const ClassDecl*>& order,
    std::unordered_map<std::string, std::vector<const ClassDecl*>>& by_name,
    std::vector<const ConstraintDecl*>& oob_constraints) {
  for (const ModuleItem& item : items) {
    if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
      IndexClassesRecursive(*cls, order, by_name);
    } else if (const auto* constr = std::get_if<ConstraintDecl>(&item.node);
               constr != nullptr && !constr->class_scope.empty()) {
      oob_constraints.push_back(constr);
    } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
      CollectClassesAndOobConstraints(gif->then_items, order, by_name, oob_constraints);
      CollectClassesAndOobConstraints(gif->else_items, order, by_name, oob_constraints);
    } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
      CollectClassesAndOobConstraints(gfor->body_items, order, by_name, oob_constraints);
    }
  }
}

Status ValidateOopAndOverrides(const CompilationUnit& unit,
                               const EmitConformanceErrorFn& emit_error) {
  std::vector<const ClassDecl*> class_order;
  std::unordered_map<std::string, std::vector<const ClassDecl*>> classes_by_name;
  std::vector<const ConstraintDecl*> oob_constraints;

  CollectClassesAndOobConstraints(unit.unit_items, class_order, classes_by_name, oob_constraints);
  for (const PackageDecl& pkg : unit.packages) {
    CollectClassesAndOobConstraints(pkg.items, class_order, classes_by_name, oob_constraints);
  }
  for (const ModuleDecl& mod : unit.modules) {
    CollectClassesAndOobConstraints(mod.items, class_order, classes_by_name, oob_constraints);
  }

  auto unique_class = [&](const std::string& name) -> const ClassDecl* {
    const auto it = classes_by_name.find(name);
    if (it == classes_by_name.end() || it->second.size() != 1u) {
      return nullptr;
    }
    return it->second.front();
  };

  // Out-of-block constraint override specifier parity (§18.5.1).
  for (const ConstraintDecl* oob : oob_constraints) {
    const ClassDecl* cls = unique_class(oob->class_scope);
    if (cls == nullptr) {
      continue;
    }
    for (const ConstraintDecl& proto : cls->constraints) {
      if (proto.name == oob->name && proto.override_specs != oob->override_specs) {
        SV_RETURN_IF_ERROR(emit_error(
            sv::Format("override specifiers of out-of-block constraint '{}::{}' do not match "
                       "prototype",
                       oob->class_scope, oob->name),
            oob->loc));
        break;
      }
    }
  }

  std::unordered_set<std::string> reported_cycle_nodes;
  for (const ClassDecl* cls : class_order) {
    // 1. `:final` base class check & circular inheritance check (§8.13, §8.20).
    if (!cls->base_name.empty()) {
      if (const ClassDecl* bc = unique_class(cls->base_name);
          bc != nullptr && bc->override_specs.is_final) {
        SV_RETURN_IF_ERROR(
            emit_error(sv::Format("cannot extend ':final' class '{}'", cls->base_name), cls->loc));
      }
      if (!reported_cycle_nodes.contains(cls->name)) {
        std::vector<std::string> seen;
        std::string cur = cls->base_name;
        while (!cur.empty()) {
          if (cur == cls->name) {
            SV_RETURN_IF_ERROR(emit_error(
                sv::Format("circular class inheritance involving '{}'", cls->name), cls->loc));
            reported_cycle_nodes.insert(cls->name);
            for (const std::string& s : seen) {
              reported_cycle_nodes.insert(s);
            }
            break;
          }
          if (std::ranges::find(seen, cur) != seen.end()) {
            break;
          }
          seen.push_back(cur);
          const ClassDecl* bc = unique_class(cur);
          cur = (bc != nullptr) ? bc->base_name : std::string{};
        }
      }
    }

    // 2. Constructor `new(default)` requires a superclass (§8.17).
    for (const SubprogramDecl& m : cls->methods) {
      if (m.name == "new" && m.has_default_ctor_arg && cls->base_name.empty()) {
        SV_RETURN_IF_ERROR(emit_error(
            sv::Format("class '{}' does not have a super class for 'new(default)'", cls->name),
            m.loc));
      }
    }

    // 3. Method `:initial` / `:extends` / `:final` override checks (§8.20).
    for (const SubprogramDecl& m : cls->methods) {
      if (m.name.empty() || m.name == "new" || m.name.find("::") != std::string::npos ||
          m.name.find('.') != std::string::npos) {
        continue;
      }
      std::unordered_set<std::string> seen;
      std::string base = cls->base_name;
      bool any_base_virt = false;
      bool base_final = false;
      bool known = true;
      while (!base.empty()) {
        if (!seen.insert(base).second) {
          break;
        }
        const ClassDecl* bc = unique_class(base);
        if (bc == nullptr) {
          known = false;
          break;
        }
        for (const SubprogramDecl& bm : bc->methods) {
          if (bm.name == m.name) {
            any_base_virt = any_base_virt || bm.is_virtual || bm.is_pure || bc->is_interface_class;
            base_final = base_final || bm.override_specs.is_final;
          }
        }
        base = bc->base_name;
      }
      if (base_final) {
        SV_RETURN_IF_ERROR(
            emit_error(sv::Format("cannot override ':final' method '{}'", m.name), m.loc));
        continue;
      }
      if (m.override_specs.is_initial && any_base_virt) {
        SV_RETURN_IF_ERROR(emit_error(
            sv::Format("':initial' method '{}' cannot override a virtual superclass method",
                       m.name),
            m.loc));
      }
      if (m.override_specs.is_extends && known && !any_base_virt) {
        SV_RETURN_IF_ERROR(emit_error(
            sv::Format("':extends' method '{}' does not override a virtual superclass method",
                       m.name),
            m.loc));
      }
    }

    // 4. Constraint `:initial` / `:extends` / `:final` override checks (§18.5.1).
    for (const ConstraintDecl& c : cls->constraints) {
      if (c.name.empty() || c.name == "new" || !c.class_scope.empty()) {
        continue;
      }
      std::unordered_set<std::string> seen;
      std::string base = cls->base_name;
      bool any_base = false;
      bool base_final = false;
      bool known = true;
      while (!base.empty()) {
        if (!seen.insert(base).second) {
          break;
        }
        const ClassDecl* bc = unique_class(base);
        if (bc == nullptr) {
          known = false;
          break;
        }
        for (const ConstraintDecl& bc_c : bc->constraints) {
          if (bc_c.name == c.name) {
            any_base = true;
            base_final = base_final || bc_c.override_specs.is_final;
          }
        }
        base = bc->base_name;
      }
      if (base_final) {
        SV_RETURN_IF_ERROR(
            emit_error(sv::Format("cannot override ':final' constraint '{}'", c.name), c.loc));
      } else if (c.override_specs.is_initial && any_base) {
        SV_RETURN_IF_ERROR(emit_error(
            sv::Format("':initial' constraint '{}' overrides a superclass constraint", c.name),
            c.loc));
      } else if (c.override_specs.is_extends && known && !any_base) {
        SV_RETURN_IF_ERROR(emit_error(
            sv::Format("':extends' constraint '{}' does not override a superclass constraint",
                       c.name),
            c.loc));
      }
    }

    // 5. `covergroup extends <name>` check (§19.3).
    for (const CovergroupDecl& cg : cls->covergroups) {
      if (!cg.is_extends || cg.name.empty()) {
        continue;
      }
      std::unordered_set<std::string> seen;
      std::string base = cls->base_name;
      bool found_cg = false;
      bool known = cls->base_param_args.empty();
      while (!base.empty()) {
        if (!seen.insert(base).second) {
          break;
        }
        const ClassDecl* bc = unique_class(base);
        if (bc == nullptr) {
          known = false;
          break;
        }
        if (!bc->params.empty() || !bc->base_param_args.empty()) {
          known = false;
          break;
        }
        for (const CovergroupDecl& bc_cg : bc->covergroups) {
          if (bc_cg.name == cg.name) {
            found_cg = true;
            break;
          }
        }
        if (found_cg) {
          break;
        }
        base = bc->base_name;
      }
      if (known && !found_cg) {
        SV_RETURN_IF_ERROR(emit_error(sv::Format("unknown base covergroup '{}'", cg.name), cg.loc));
      }
    }
  }
  return OkStatus();
}

// =============================================================================
// 3. IEEE 1800-2023 Clause 35 DPI-C Validation
// =============================================================================

Status ValidateDpiSubTypes(const DataType& ret_type, const std::vector<SubprogramArg>& args,
                           bool is_task, bool is_pure, SourceLoc loc,
                           const EmitConformanceErrorFn& emit_error) {
  if (!is_task) {
    if (is_pure && ret_type.kind == BaseTypeKind::kVoid) {
      SV_RETURN_IF_ERROR(emit_error("'pure' DPI function cannot have 'void' return type", loc));
    }
    if (ret_type.kind == BaseTypeKind::kInteger) {
      SV_RETURN_IF_ERROR(emit_error("invalid DPI function return type 'integer'", loc));
    } else if (ret_type.kind == BaseTypeKind::kTime) {
      SV_RETURN_IF_ERROR(emit_error("invalid DPI function return type 'time'", loc));
    } else if (ret_type.kind == BaseTypeKind::kReal && ret_type.is_realtime) {
      SV_RETURN_IF_ERROR(emit_error("invalid DPI function return type 'realtime'", loc));
    } else if (ret_type.kind == BaseTypeKind::kEvent) {
      SV_RETURN_IF_ERROR(emit_error("invalid DPI function return type 'event'", loc));
    } else if (is_pure && ret_type.kind == BaseTypeKind::kChandle) {
      SV_RETURN_IF_ERROR(emit_error("invalid DPI function return type 'chandle'", loc));
    }
  }
  for (const SubprogramArg& arg : args) {
    if (arg.dir == PortDir::kRef) {
      SV_RETURN_IF_ERROR(emit_error("'ref' argument is not allowed on a DPI subroutine", loc));
    } else if (is_pure && (arg.dir == PortDir::kOutput || arg.dir == PortDir::kInout)) {
      SV_RETURN_IF_ERROR(emit_error(sv::Format("'pure' DPI function cannot have '{}' argument",
                                               arg.dir == PortDir::kOutput ? "output" : "inout"),
                                    loc));
    }
    if (arg.type.kind == BaseTypeKind::kEvent) {
      SV_RETURN_IF_ERROR(emit_error("invalid DPI argument type 'event'", loc));
    } else if (is_pure && arg.type.kind == BaseTypeKind::kChandle) {
      SV_RETURN_IF_ERROR(emit_error("invalid DPI argument type 'chandle'", loc));
    }
  }
  return OkStatus();
}

Status ValidateDpiScope(const std::vector<ModuleItem>& items,
                        const EmitConformanceErrorFn& emit_error) {
  std::unordered_map<std::string, const SubprogramDecl*> local_subs;
  std::unordered_set<std::string> local_imports;
  std::unordered_set<std::string> local_non_subs;

  for (const ModuleItem& item : items) {
    if (const auto* sub = std::get_if<SubprogramDecl>(&item.node); sub != nullptr) {
      local_subs.emplace(sub->name, sub);
    } else if (const auto* dpi = std::get_if<DpiImportDecl>(&item.node);
               dpi != nullptr && !dpi->is_export) {
      local_imports.insert(dpi->sv_name);
    } else if (const auto* vd = std::get_if<VarDecl>(&item.node); vd != nullptr) {
      local_non_subs.insert(vd->name);
    } else if (const auto* pd = std::get_if<ParamDecl>(&item.node); pd != nullptr) {
      local_non_subs.insert(pd->name);
    } else if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr) {
      local_non_subs.insert(td->name);
    }
  }

  std::unordered_set<std::string> exported_names;
  for (const ModuleItem& item : items) {
    if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
      SV_RETURN_IF_ERROR(ValidateDpiScope(gif->then_items, emit_error));
      SV_RETURN_IF_ERROR(ValidateDpiScope(gif->else_items, emit_error));
      continue;
    }
    if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
      SV_RETURN_IF_ERROR(ValidateDpiScope(gfor->body_items, emit_error));
      continue;
    }
    const auto* dpi = std::get_if<DpiImportDecl>(&item.node);
    if (dpi == nullptr) {
      continue;
    }
    if (dpi->spec_string == "DPI") {
      SV_RETURN_IF_ERROR(
          emit_error("deprecated '\"DPI\"' spec string is not allowed; use '\"DPI-C\"'", dpi->loc));
    } else if (!dpi->spec_string.empty() && dpi->spec_string != "DPI-C") {
      SV_RETURN_IF_ERROR(emit_error(
          sv::Format("invalid DPI spec string \"{}\"; expected '\"DPI-C\"'", dpi->spec_string),
          dpi->loc));
    }

    if (!dpi->is_export) {
      if (dpi->is_pure && dpi->is_task) {
        SV_RETURN_IF_ERROR(emit_error("DPI task cannot be declared 'pure'", dpi->loc));
      }
      SV_RETURN_IF_ERROR(ValidateDpiSubTypes(dpi->return_type, dpi->args, dpi->is_task,
                                             dpi->is_pure, dpi->loc, emit_error));
      continue;
    }

    if (const auto sit = local_subs.find(dpi->sv_name); sit != local_subs.end()) {
      const SubprogramDecl& target = *sit->second;
      if (target.is_task != dpi->is_task) {
        SV_RETURN_IF_ERROR(
            emit_error(sv::Format("DPI export kind mismatch for '{}'", dpi->sv_name), dpi->loc));
        continue;
      }
      if (!exported_names.insert(dpi->sv_name).second) {
        SV_RETURN_IF_ERROR(
            emit_error(sv::Format("duplicate DPI export of '{}'", dpi->sv_name), dpi->loc));
        continue;
      }
      SV_RETURN_IF_ERROR(ValidateDpiSubTypes(target.return_type, target.args, target.is_task, false,
                                             dpi->loc, emit_error));
    } else if (local_imports.contains(dpi->sv_name)) {
      SV_RETURN_IF_ERROR(emit_error(
          sv::Format("cannot DPI-export imported subroutine '{}'", dpi->sv_name), dpi->loc));
    } else if (local_non_subs.contains(dpi->sv_name)) {
      SV_RETURN_IF_ERROR(
          emit_error(sv::Format("'{}' is not a subroutine", dpi->sv_name), dpi->loc));
    } else {
      SV_RETURN_IF_ERROR(
          emit_error(sv::Format("DPI export '{}' must be declared in the same scope", dpi->sv_name),
                     dpi->loc));
    }
  }
  return OkStatus();
}

// =============================================================================
// 4. Clauses 14, 17 & 24: Clocking, Checker & Program Restrictions
// =============================================================================

std::string_view ProcessKindKeyword(ProcessKind k) noexcept {
  switch (k) {
    case ProcessKind::kAlways:
      return "always";
    case ProcessKind::kAlwaysComb:
      return "always_comb";
    case ProcessKind::kAlwaysFf:
      return "always_ff";
    case ProcessKind::kAlwaysLatch:
      return "always_latch";
    case ProcessKind::kInitial:
      return "initial";
    case ProcessKind::kFinal:
      return "final";
  }
  return "always";
}

const Expr* StripSelectBase(const Expr* e) noexcept {
  while (e != nullptr) {
    if (const auto* ix = std::get_if<IndexExpr>(&e->node); ix != nullptr) {
      e = ix->base.get();
      continue;
    }
    if (const auto* sl = std::get_if<SliceExpr>(&e->node); sl != nullptr) {
      e = sl->base.get();
      continue;
    }
    break;
  }
  return e;
}

struct ScopeCheckCtx {
  bool in_design_elem = false;
  bool in_checker = false;
  std::string_view own_checker_name;
  const std::unordered_set<std::string>& checker_decls;
  const std::unordered_set<std::string>& program_decls;
  std::unordered_set<std::string> checker_insts;
  std::unordered_set<std::string> program_insts;
  std::unordered_set<std::string> local_decls;
  std::unordered_map<std::string, std::unordered_set<std::string>> clocking_inputs;
};

Status CheckClockingInputDrive(const Expr* lhs, SourceLoc loc, const ScopeCheckCtx& ctx,
                               const std::unordered_set<std::string>& shadowed,
                               const EmitConformanceErrorFn& emit_error) {
  if (ctx.clocking_inputs.empty() || lhs == nullptr) {
    return OkStatus();
  }
  const Expr* target = StripSelectBase(lhs);
  if (target == nullptr) {
    return OkStatus();
  }
  const auto* mem = std::get_if<MemberExpr>(&target->node);
  if (mem == nullptr || mem->base == nullptr) {
    return OkStatus();
  }
  const auto* base_id = std::get_if<IdentExpr>(&mem->base->node);
  if (base_id == nullptr || !base_id->package_scope.empty() || !base_id->scope_chain.empty()) {
    return OkStatus();
  }
  if (shadowed.contains(base_id->name)) {
    return OkStatus();
  }
  const auto cit = ctx.clocking_inputs.find(base_id->name);
  if (cit != ctx.clocking_inputs.end() && cit->second.contains(mem->member)) {
    return emit_error(
        sv::Format("cannot drive clocking input signal '{}.{}'", base_id->name, mem->member), loc);
  }
  return OkStatus();
}

Status ValidateScopeExpr(const Expr* e, bool in_procedural, const ScopeCheckCtx& ctx,
                         const std::unordered_set<std::string>& shadowed,
                         const EmitConformanceErrorFn& emit_error) {
  if (e == nullptr) {
    return OkStatus();
  }
  return std::visit(
      [&](const auto& node) -> Status {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, MemberExpr>) {
          if (node.base != nullptr) {
            if (const auto* base_id = std::get_if<IdentExpr>(&node.base->node);
                base_id != nullptr && base_id->package_scope.empty() &&
                base_id->scope_chain.empty()) {
              const std::string& bname = base_id->name;
              if (!shadowed.contains(bname) && !ctx.local_decls.contains(bname)) {
                const bool same_checker = ctx.in_checker && bname == ctx.own_checker_name;
                if (!same_checker &&
                    (ctx.checker_decls.contains(bname) || ctx.checker_insts.contains(bname))) {
                  SV_RETURN_IF_ERROR(emit_error(
                      sv::Format("hierarchical lookup into checker '{}' is not allowed", bname),
                      e->loc));
                  return OkStatus();
                }
                if (ctx.in_design_elem && !ctx.in_checker &&
                    (ctx.program_decls.contains(bname) || ctx.program_insts.contains(bname))) {
                  SV_RETURN_IF_ERROR(emit_error(
                      sv::Format("design element cannot reference program '{}'", bname), e->loc));
                  return OkStatus();
                }
              }
            }
          }
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.base.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, AssignExpr>) {
          if (in_procedural) {
            SV_RETURN_IF_ERROR(
                CheckClockingInputDrive(node.lhs.get(), e->loc, ctx, shadowed, emit_error));
          }
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.lhs.get(), in_procedural, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.rhs.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          if (in_procedural && (node.op == UnaryOp::kPreInc || node.op == UnaryOp::kPreDec ||
                                node.op == UnaryOp::kPostInc || node.op == UnaryOp::kPostDec)) {
            SV_RETURN_IF_ERROR(
                CheckClockingInputDrive(node.operand.get(), e->loc, ctx, shadowed, emit_error));
          }
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.operand.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.base.get(), in_procedural, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.index.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.base.get(), in_procedural, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.lhs.get(), in_procedural, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.rhs.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.lhs.get(), in_procedural, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.rhs.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.cond.get(), in_procedural, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.then_expr.get(), in_procedural, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.else_expr.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.callee.get(), in_procedural, ctx, shadowed, emit_error));
          for (const ExprPtr& arg : node.args) {
            SV_RETURN_IF_ERROR(
                ValidateScopeExpr(arg.get(), in_procedural, ctx, shadowed, emit_error));
          }
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          for (const ExprPtr& el : node.elements) {
            SV_RETURN_IF_ERROR(
                ValidateScopeExpr(el.get(), in_procedural, ctx, shadowed, emit_error));
          }
        } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.count.get(), in_procedural, ctx, shadowed, emit_error));
          for (const ExprPtr& el : node.elements) {
            SV_RETURN_IF_ERROR(
                ValidateScopeExpr(el.get(), in_procedural, ctx, shadowed, emit_error));
          }
        } else if constexpr (std::is_same_v<T, AssignPatternExpr>) {
          for (const PatternItem& it : node.items) {
            SV_RETURN_IF_ERROR(
                ValidateScopeExpr(it.value.get(), in_procedural, ctx, shadowed, emit_error));
          }
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.operand.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, NewExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.array_size.get(), in_procedural, ctx, shadowed, emit_error));
          for (const ExprPtr& arg : node.args) {
            SV_RETURN_IF_ERROR(
                ValidateScopeExpr(arg.get(), in_procedural, ctx, shadowed, emit_error));
          }
        } else if constexpr (std::is_same_v<T, InsideExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.value.get(), in_procedural, ctx, shadowed, emit_error));
          for (const InsideRange& r : node.ranges) {
            SV_RETURN_IF_ERROR(
                ValidateScopeExpr(r.low.get(), in_procedural, ctx, shadowed, emit_error));
            SV_RETURN_IF_ERROR(
                ValidateScopeExpr(r.high.get(), in_procedural, ctx, shadowed, emit_error));
          }
        } else if constexpr (std::is_same_v<T, TaggedExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.value.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, MatchesExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.expr.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, StreamExpr>) {
          for (const ExprPtr& el : node.elements) {
            SV_RETURN_IF_ERROR(
                ValidateScopeExpr(el.get(), in_procedural, ctx, shadowed, emit_error));
          }
        }
        return OkStatus();
      },
      e->node);
}

Status ValidateScopeStmt(const Stmt* s, const ScopeCheckCtx& ctx,
                         const std::unordered_set<std::string>& shadowed,
                         const EmitConformanceErrorFn& emit_error) {
  if (s == nullptr) {
    return OkStatus();
  }
  return std::visit(
      [&](const auto& node) -> Status {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockStmt>) {
          auto inner = shadowed;
          for (const VarDecl& lv : node.local_vars) {
            SV_RETURN_IF_ERROR(ValidateScopeExpr(lv.init.get(), true, ctx, inner, emit_error));
            inner.insert(lv.name);
          }
          for (const StmtPtr& sub : node.stmts) {
            SV_RETURN_IF_ERROR(ValidateScopeStmt(sub.get(), ctx, inner, emit_error));
          }
        } else if constexpr (std::is_same_v<T, ForkStmt>) {
          auto inner = shadowed;
          for (const VarDecl& lv : node.locals) {
            SV_RETURN_IF_ERROR(ValidateScopeExpr(lv.init.get(), true, ctx, inner, emit_error));
            inner.insert(lv.name);
          }
          for (const StmtPtr& br : node.branches) {
            SV_RETURN_IF_ERROR(ValidateScopeStmt(br.get(), ctx, inner, emit_error));
          }
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
          SV_RETURN_IF_ERROR(CheckClockingInputDrive(node.lhs.get(),
                                                     node.lhs != nullptr ? node.lhs->loc : s->loc,
                                                     ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.lhs.get(), true, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.rhs.get(), true, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, ForceReleaseStmt>) {
          if (node.kind == ForceReleaseStmt::Kind::kForce ||
              node.kind == ForceReleaseStmt::Kind::kAssign) {
            SV_RETURN_IF_ERROR(CheckClockingInputDrive(node.lhs.get(),
                                                       node.lhs != nullptr ? node.lhs->loc : s->loc,
                                                       ctx, shadowed, emit_error));
          }
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.lhs.get(), true, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.rhs.get(), true, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.expr.get(), true, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.cond.get(), true, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.then_branch.get(), ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.else_branch.get(), ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.selector.get(), true, ctx, shadowed, emit_error));
          for (const CaseItem& ci : node.items) {
            SV_RETURN_IF_ERROR(ValidateScopeStmt(ci.body.get(), ctx, shadowed, emit_error));
          }
        } else if constexpr (std::is_same_v<T, ForStmt>) {
          auto inner = shadowed;
          for (const VarDecl& iv : node.init_vars) {
            SV_RETURN_IF_ERROR(ValidateScopeExpr(iv.init.get(), true, ctx, inner, emit_error));
            inner.insert(iv.name);
          }
          for (const StmtPtr& st : node.init_stmts) {
            SV_RETURN_IF_ERROR(ValidateScopeStmt(st.get(), ctx, inner, emit_error));
          }
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.cond.get(), true, ctx, inner, emit_error));
          for (const StmtPtr& st : node.step_stmts) {
            SV_RETURN_IF_ERROR(ValidateScopeStmt(st.get(), ctx, inner, emit_error));
          }
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.body.get(), ctx, inner, emit_error));
        } else if constexpr (std::is_same_v<T, ForeachStmt>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.array_expr.get(), true, ctx, shadowed, emit_error));
          auto inner = shadowed;
          for (const std::string& lv : node.loop_vars) {
            if (!lv.empty()) {
              inner.insert(lv);
            }
          }
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.body.get(), ctx, inner, emit_error));
        } else if constexpr (std::is_same_v<T, WhileStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.cond.get(), true, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.body.get(), ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, RepeatStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.count.get(), true, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.body.get(), ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, ForeverStmt> || std::is_same_v<T, DelayStmt> ||
                             std::is_same_v<T, EventCtrlStmt> ||
                             std::is_same_v<T, CycleDelayStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.body.get(), ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, WaitStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.cond.get(), true, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.body.get(), ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.value.get(), true, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, ImmediateAssertStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.cond.get(), true, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.pass_stmt.get(), ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.fail_stmt.get(), ctx, shadowed, emit_error));
        }
        return OkStatus();
      },
      s->node);
}

Status ValidateScopeSubprogram(const SubprogramDecl& sub, const ScopeCheckCtx& ctx,
                               const std::unordered_set<std::string>& shadowed,
                               const EmitConformanceErrorFn& emit_error) {
  auto inner = shadowed;
  for (const SubprogramArg& arg : sub.args) {
    inner.insert(arg.name);
  }
  for (const VarDecl& lv : sub.local_vars) {
    SV_RETURN_IF_ERROR(ValidateScopeExpr(lv.init.get(), true, ctx, inner, emit_error));
    inner.insert(lv.name);
  }
  for (const StmtPtr& st : sub.body) {
    SV_RETURN_IF_ERROR(ValidateScopeStmt(st.get(), ctx, inner, emit_error));
  }
  return OkStatus();
}

Status ValidateScopeClass(const ClassDecl& cls, const ScopeCheckCtx& ctx,
                          const std::unordered_set<std::string>& shadowed,
                          const EmitConformanceErrorFn& emit_error) {
  auto inner = shadowed;
  for (const VarDecl& f : cls.fields) {
    inner.insert(f.name);
  }
  for (const VarDecl& f : cls.fields) {
    SV_RETURN_IF_ERROR(ValidateScopeExpr(f.init.get(), false, ctx, inner, emit_error));
  }
  for (const SubprogramDecl& m : cls.methods) {
    SV_RETURN_IF_ERROR(ValidateScopeSubprogram(m, ctx, inner, emit_error));
  }
  for (const ClassDecl& nested : cls.nested_classes) {
    SV_RETURN_IF_ERROR(ValidateScopeClass(nested, ctx, inner, emit_error));
  }
  return OkStatus();
}

void PreScanScopeItems(const std::vector<ModuleItem>& items, ScopeCheckCtx& ctx) {
  for (const ModuleItem& item : items) {
    if (const auto* vd = std::get_if<VarDecl>(&item.node); vd != nullptr) {
      ctx.local_decls.insert(vd->name);
    } else if (const auto* pd = std::get_if<ParamDecl>(&item.node); pd != nullptr) {
      ctx.local_decls.insert(pd->name);
    } else if (const auto* gv = std::get_if<GenvarDecl>(&item.node); gv != nullptr) {
      for (const std::string& nm : gv->names) {
        ctx.local_decls.insert(nm);
      }
    } else if (const auto* inst = std::get_if<ModuleInstDecl>(&item.node); inst != nullptr) {
      if (ctx.checker_decls.contains(inst->module_type)) {
        ctx.checker_insts.insert(inst->inst_name);
      } else if (ctx.program_decls.contains(inst->module_type)) {
        ctx.program_insts.insert(inst->inst_name);
      }
    } else if (const auto* cb = std::get_if<ClockingDecl>(&item.node); cb != nullptr) {
      if (!cb->is_default_ref && !cb->name.empty()) {
        for (const ClockingSignalDecl& sig : cb->signals) {
          if (sig.dir == PortDir::kInput) {
            ctx.clocking_inputs[cb->name].insert(sig.name);
          }
        }
      }
    } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
      PreScanScopeItems(gif->then_items, ctx);
      PreScanScopeItems(gif->else_items, ctx);
    } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
      PreScanScopeItems(gfor->body_items, ctx);
    }
  }
}

Status ValidateScopeItemsWalk(const std::vector<ModuleItem>& items, const ScopeCheckCtx& ctx,
                              const std::unordered_set<std::string>& shadowed,
                              const EmitConformanceErrorFn& emit_error) {
  for (const ModuleItem& item : items) {
    Status st = std::visit(
        [&](const auto& node) -> Status {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, VarDecl>) {
            return ValidateScopeExpr(node.init.get(), false, ctx, shadowed, emit_error);
          } else if constexpr (std::is_same_v<T, ContinuousAssignDecl>) {
            SV_RETURN_IF_ERROR(ValidateScopeExpr(node.lhs.get(), false, ctx, shadowed, emit_error));
            return ValidateScopeExpr(node.rhs.get(), false, ctx, shadowed, emit_error);
          } else if constexpr (std::is_same_v<T, ProcessDecl>) {
            return ValidateScopeStmt(node.body.get(), ctx, shadowed, emit_error);
          } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
            return ValidateScopeSubprogram(node, ctx, shadowed, emit_error);
          } else if constexpr (std::is_same_v<T, ClassDecl>) {
            return ValidateScopeClass(node, ctx, shadowed, emit_error);
          } else if constexpr (std::is_same_v<T, GenerateIfDecl>) {
            SV_RETURN_IF_ERROR(ValidateScopeItemsWalk(node.then_items, ctx, shadowed, emit_error));
            return ValidateScopeItemsWalk(node.else_items, ctx, shadowed, emit_error);
          } else if constexpr (std::is_same_v<T, GenerateForDecl>) {
            return ValidateScopeItemsWalk(node.body_items, ctx, shadowed, emit_error);
          }
          return OkStatus();
        },
        item.node);
    SV_RETURN_IF_ERROR(st);
  }
  return OkStatus();
}

void CollectNettypeNamesFromItems(const std::vector<ModuleItem>& items,
                                  std::unordered_set<std::string>& out) {
  for (const ModuleItem& item : items) {
    if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr && td->is_nettype) {
      out.insert(td->name);
    } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
      CollectNettypeNamesFromItems(gif->then_items, out);
      CollectNettypeNamesFromItems(gif->else_items, out);
    } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
      CollectNettypeNamesFromItems(gfor->body_items, out);
    }
  }
}

Status ValidateCheckerItems(const std::vector<ModuleItem>& items,
                            const std::unordered_set<std::string>& nettypes,
                            const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                            const EmitConformanceErrorFn& emit_error) {
  for (const ModuleItem& item : items) {
    if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr && td->is_nettype) {
      SV_RETURN_IF_ERROR(
          emit_error("user-defined nettype declaration is not allowed in a checker", td->loc));
    } else if (const auto* vd = std::get_if<VarDecl>(&item.node); vd != nullptr) {
      if (vd->type.kind == BaseTypeKind::kNamed) {
        bool is_udnt = false;
        if (!vd->type.package_name.empty()) {
          if (const auto pit = pkg_envs.find(vd->type.package_name); pit != pkg_envs.end()) {
            if (const auto tit = pit->second.typedefs.find(vd->type.type_name);
                tit != pit->second.typedefs.end() && tit->second.is_user_nettype) {
              is_udnt = true;
            }
          }
        } else if (nettypes.contains(vd->type.type_name)) {
          is_udnt = true;
        }
        if (is_udnt) {
          SV_RETURN_IF_ERROR(
              emit_error(sv::Format("user-defined nettype '{}' is not allowed in a checker",
                                    vd->type.type_name),
                         vd->loc));
        }
      }
    } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
      SV_RETURN_IF_ERROR(ValidateCheckerItems(gif->then_items, nettypes, pkg_envs, emit_error));
      SV_RETURN_IF_ERROR(ValidateCheckerItems(gif->else_items, nettypes, pkg_envs, emit_error));
    } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
      SV_RETURN_IF_ERROR(ValidateCheckerItems(gfor->body_items, nettypes, pkg_envs, emit_error));
    }
  }
  return OkStatus();
}

Status ValidateProgramItems(const std::vector<ModuleItem>& items,
                            const EmitConformanceErrorFn& emit_error) {
  for (const ModuleItem& item : items) {
    if (const auto* proc = std::get_if<ProcessDecl>(&item.node); proc != nullptr) {
      if (proc->kind == ProcessKind::kAlways || proc->kind == ProcessKind::kAlwaysComb ||
          proc->kind == ProcessKind::kAlwaysFf || proc->kind == ProcessKind::kAlwaysLatch) {
        SV_RETURN_IF_ERROR(emit_error(sv::Format("'{}' procedure is not allowed inside a program",
                                                 ProcessKindKeyword(proc->kind)),
                                      proc->loc));
      }
    } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
      SV_RETURN_IF_ERROR(ValidateProgramItems(gif->then_items, emit_error));
      SV_RETURN_IF_ERROR(ValidateProgramItems(gif->else_items, emit_error));
    } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
      SV_RETURN_IF_ERROR(ValidateProgramItems(gfor->body_items, emit_error));
    }
  }
  return OkStatus();
}

Status ValidateClauses14_17_24(const CompilationUnit& unit,
                               const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                               const ElabScopeEnv& unit_scope,
                               const EmitConformanceErrorFn& emit_error) {
  std::unordered_set<std::string> nettypes;
  for (const auto& [tname, rt] : unit_scope.typedefs) {
    if (rt.is_user_nettype) {
      nettypes.insert(tname);
    }
  }
  for (const auto& [pname, penv] : pkg_envs) {
    (void)pname;
    for (const auto& [tname, rt] : penv.typedefs) {
      if (rt.is_user_nettype) {
        nettypes.insert(tname);
      }
    }
  }
  CollectNettypeNamesFromItems(unit.unit_items, nettypes);
  for (const PackageDecl& pkg : unit.packages) {
    CollectNettypeNamesFromItems(pkg.items, nettypes);
  }

  std::unordered_set<std::string> checker_decls;
  std::unordered_set<std::string> program_decls;
  for (const ModuleDecl& mod : unit.modules) {
    if (mod.is_checker) {
      checker_decls.insert(mod.name);
    } else if (mod.is_program) {
      program_decls.insert(mod.name);
    }
  }

  const std::unordered_set<std::string> empty_shadowed;
  for (const ModuleDecl& mod : unit.modules) {
    // 1. Clause 17 checker UDNT restriction.
    if (mod.is_checker) {
      SV_RETURN_IF_ERROR(ValidateCheckerItems(mod.items, nettypes, pkg_envs, emit_error));
    }
    // 2. Clause 24 program `always*` restriction.
    if (mod.is_program) {
      SV_RETURN_IF_ERROR(ValidateProgramItems(mod.items, emit_error));
    }
    // 3. Clause 14.14 duplicate `global clocking` in the same scope.
    bool seen_global_clocking = false;
    for (const ModuleItem& item : mod.items) {
      if (const auto* cb = std::get_if<ClockingDecl>(&item.node); cb != nullptr && cb->is_global) {
        if (seen_global_clocking) {
          SV_RETURN_IF_ERROR(
              emit_error("duplicate 'global clocking' declaration in the same scope", cb->loc));
        }
        seen_global_clocking = true;
      }
    }
    // 4. Clause 14.16 clocking input drive + Clause 17/24 hierarchical ref checks.
    ScopeCheckCtx ctx{
        .in_design_elem = !mod.is_program && !mod.is_checker,
        .in_checker = mod.is_checker,
        .own_checker_name = mod.is_checker ? std::string_view(mod.name) : std::string_view{},
        .checker_decls = checker_decls,
        .program_decls = program_decls,
    };
    for (const PortDecl& p : mod.ports) {
      ctx.local_decls.insert(p.name);
    }
    for (const ParamDecl& p : mod.params) {
      ctx.local_decls.insert(p.name);
    }
    PreScanScopeItems(mod.items, ctx);
    SV_RETURN_IF_ERROR(ValidateScopeItemsWalk(mod.items, ctx, empty_shadowed, emit_error));
  }

  // Also check package bodies for illegal references into checkers/programs.
  for (const PackageDecl& pkg : unit.packages) {
    ScopeCheckCtx ctx{
        .in_design_elem = true,
        .in_checker = false,
        .own_checker_name = {},
        .checker_decls = checker_decls,
        .program_decls = program_decls,
    };
    PreScanScopeItems(pkg.items, ctx);
    SV_RETURN_IF_ERROR(ValidateScopeItemsWalk(pkg.items, ctx, empty_shadowed, emit_error));
  }
  return OkStatus();
}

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
// 6. IEEE 1800-2023 §6.21 Implicit Static Variable Initializer Validation
// =============================================================================

Status CheckImplicitStaticVarList(const std::vector<VarDecl>& vars, bool scope_is_automatic,
                                  const EmitConformanceErrorFn& emit_error) {
  if (scope_is_automatic) {
    return OkStatus();
  }
  for (const VarDecl& lv : vars) {
    if (lv.init != nullptr && !lv.is_static && !lv.is_automatic && !lv.is_const) {
      SV_RETURN_IF_ERROR(emit_error(
          sv::Format("variable '{}' with an initializer in a static procedural context must "
                     "explicitly specify 'static' or 'automatic' lifetime (IEEE 1800-2023 §6.21)",
                     lv.name),
          lv.loc));
    }
  }
  return OkStatus();
}

Status ValidateImplicitStaticStmt(const Stmt* s, bool scope_is_automatic,
                                  const EmitConformanceErrorFn& emit_error) {
  if (s == nullptr || scope_is_automatic) {
    return OkStatus();
  }
  return std::visit(
      [&](const auto& node) -> Status {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockStmt>) {
          SV_RETURN_IF_ERROR(
              CheckImplicitStaticVarList(node.local_vars, scope_is_automatic, emit_error));
          for (const StmtPtr& sub : node.stmts) {
            SV_RETURN_IF_ERROR(
                ValidateImplicitStaticStmt(sub.get(), scope_is_automatic, emit_error));
          }
        } else if constexpr (std::is_same_v<T, ForkStmt>) {
          SV_RETURN_IF_ERROR(
              CheckImplicitStaticVarList(node.locals, scope_is_automatic, emit_error));
          for (const StmtPtr& br : node.branches) {
            SV_RETURN_IF_ERROR(
                ValidateImplicitStaticStmt(br.get(), scope_is_automatic, emit_error));
          }
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          SV_RETURN_IF_ERROR(
              ValidateImplicitStaticStmt(node.then_branch.get(), scope_is_automatic, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateImplicitStaticStmt(node.else_branch.get(), scope_is_automatic, emit_error));
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          for (const CaseItem& ci : node.items) {
            SV_RETURN_IF_ERROR(
                ValidateImplicitStaticStmt(ci.body.get(), scope_is_automatic, emit_error));
          }
        } else if constexpr (std::is_same_v<T, ForStmt>) {
          // Per IEEE 1800-2023 §12.7.1, `for (int i = 0; ...)` init_vars are implicitly automatic.
          SV_RETURN_IF_ERROR(
              ValidateImplicitStaticStmt(node.body.get(), scope_is_automatic, emit_error));
        } else if constexpr (std::is_same_v<T, ForeachStmt> || std::is_same_v<T, WhileStmt> ||
                             std::is_same_v<T, RepeatStmt> || std::is_same_v<T, ForeverStmt> ||
                             std::is_same_v<T, DelayStmt> || std::is_same_v<T, EventCtrlStmt> ||
                             std::is_same_v<T, WaitStmt> || std::is_same_v<T, CycleDelayStmt>) {
          SV_RETURN_IF_ERROR(
              ValidateImplicitStaticStmt(node.body.get(), scope_is_automatic, emit_error));
        } else if constexpr (std::is_same_v<T, ImmediateAssertStmt>) {
          SV_RETURN_IF_ERROR(
              ValidateImplicitStaticStmt(node.pass_stmt.get(), scope_is_automatic, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateImplicitStaticStmt(node.fail_stmt.get(), scope_is_automatic, emit_error));
        }
        return OkStatus();
      },
      s->node);
}

Status ValidateImplicitStaticSubprogram(const SubprogramDecl& sub, bool default_automatic,
                                        const EmitConformanceErrorFn& emit_error) {
  // Out-of-block class methods (`ClassName::method`) have automatic lifetime (§8.24 / §6.21).
  if (sub.name.find("::") != std::string::npos) {
    return OkStatus();
  }
  bool sub_auto = default_automatic;
  if (sub.is_automatic) {
    sub_auto = true;
  } else if (sub.has_explicit_static_lifetime) {
    sub_auto = false;
  }
  if (sub_auto) {
    return OkStatus();
  }
  SV_RETURN_IF_ERROR(CheckImplicitStaticVarList(sub.local_vars, false, emit_error));
  for (const StmtPtr& st : sub.body) {
    SV_RETURN_IF_ERROR(ValidateImplicitStaticStmt(st.get(), false, emit_error));
  }
  return OkStatus();
}

Status ValidateImplicitStaticItems(const std::vector<ModuleItem>& items, bool default_automatic,
                                   const EmitConformanceErrorFn& emit_error) {
  for (const ModuleItem& item : items) {
    Status st = std::visit(
        [&](const auto& node) -> Status {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, ProcessDecl>) {
            return ValidateImplicitStaticStmt(node.body.get(), default_automatic, emit_error);
          } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
            return ValidateImplicitStaticSubprogram(node, default_automatic, emit_error);
          } else if constexpr (std::is_same_v<T, GenerateIfDecl>) {
            SV_RETURN_IF_ERROR(
                ValidateImplicitStaticItems(node.then_items, default_automatic, emit_error));
            return ValidateImplicitStaticItems(node.else_items, default_automatic, emit_error);
          } else if constexpr (std::is_same_v<T, GenerateForDecl>) {
            return ValidateImplicitStaticItems(node.body_items, default_automatic, emit_error);
          }
          // ClassDecl fields/methods and module/package-level VarDecl are exempt per §6.21.
          return OkStatus();
        },
        item.node);
    SV_RETURN_IF_ERROR(st);
  }
  return OkStatus();
}

Status ValidateImplicitStaticUnit(const CompilationUnit& unit,
                                  const EmitConformanceErrorFn& emit_error) {
  SV_RETURN_IF_ERROR(ValidateImplicitStaticItems(unit.unit_items, false, emit_error));
  for (const PackageDecl& pkg : unit.packages) {
    SV_RETURN_IF_ERROR(ValidateImplicitStaticItems(pkg.items, pkg.is_automatic, emit_error));
  }
  for (const ModuleDecl& mod : unit.modules) {
    SV_RETURN_IF_ERROR(ValidateImplicitStaticItems(mod.items, mod.is_automatic, emit_error));
  }
  return OkStatus();
}

}  // namespace

Status ValidateUnitConformanceSemantics(
    const CompilationUnit& unit, const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    const ElabScopeEnv& unit_scope, const EmitConformanceErrorFn& emit_error) {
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
  SV_RETURN_IF_ERROR(ValidateImplicitStaticUnit(unit, emit_error));

  return OkStatus();
}

Status ValidateInstanceConformanceSemantics(const ElaboratedInstance& inst,
                                            const EmitConformanceErrorFn& emit_error) {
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
  for (const ElaboratedSignal& p : inst.ports) {
    record_sig(p);
  }
  for (const ElaboratedSignal& s : inst.signals) {
    record_sig(s);
  }

  // Clause 28: Gate and bidirectional switch user-defined nettype checks.
  for (const GateInstDecl* g : inst.gates) {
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
            SV_RETURN_IF_ERROR(emit_error(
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
            SV_RETURN_IF_ERROR(emit_error(
                sv::Format("gate '{}' terminal cannot connect to user-defined nettype '{}'", gw,
                           *udnt),
                term->loc));
          }
        }
      }
    }
  }

  // Clause 29: User-Defined Primitive (UDP) terminal UDNT check.
  for (const ElaboratedInstance& child : inst.children) {
    if (child.decl != nullptr && child.decl->is_primitive && child.inst_ast != nullptr) {
      for (const NamedConn& nc : child.inst_ast->port_conns) {
        const IdentExpr* id = BareIdentOf(nc.expr.get());
        if (id == nullptr) {
          continue;
        }
        if (const auto it = sig_nettypes.find(id->name); it != sig_nettypes.end()) {
          if (const std::optional<std::string>& udnt = it->second; udnt.has_value()) {
            SV_RETURN_IF_ERROR(emit_error(
                sv::Format("UDP '{}' terminal cannot connect to user-defined nettype '{}'",
                           child.module_name, *udnt),
                nc.expr->loc));
          }
        }
      }
    }
    SV_RETURN_IF_ERROR(ValidateInstanceConformanceSemantics(child, emit_error));
  }

  // Sensitivity-list undeclared identifier check & IEEE 1800-2023 §6.5 variable driver checks.
  {
    std::unordered_set<std::string> known_names;
    std::unordered_set<std::string> var_names;
    for (const ElaboratedSignal& p : inst.ports) {
      known_names.insert(p.name);
      if (p.type.net_kind == NetKind::kNone && !p.type.is_user_nettype &&
          p.port_dir != PortDir::kInout) {
        var_names.insert(p.name);
      }
    }
    for (const ElaboratedSignal& s : inst.signals) {
      known_names.insert(s.name);
      if (s.type.net_kind == NetKind::kNone && !s.type.is_user_nettype) {
        var_names.insert(s.name);
      }
    }
    for (const auto& [pname, _] : inst.params) {
      known_names.insert(pname);
    }
    for (const auto& [pname, _] : inst.array_params) {
      known_names.insert(pname);
    }
    for (const auto& [ename, _] : inst.enum_constants) {
      known_names.insert(ename);
    }
    for (const ClockingDecl* cb : inst.clockings) {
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
      for (size_t pi = 0; pi < inst.processes.size(); ++pi) {
        const ProcessDecl* proc = inst.processes[pi];
        if (proc == nullptr || proc->body == nullptr) {
          continue;
        }
        const auto* ec = std::get_if<EventCtrlStmt>(&proc->body->node);
        if (ec == nullptr || ec->control.is_star) {
          continue;
        }
        const GenerateContext* gctx =
            (pi < inst.process_gen_ctxs.size()) ? inst.process_gen_ctxs[pi].get() : nullptr;
        for (const EventTerm& term : ec->control.terms) {
          const Expr* base = StripSelectBase(term.expr.get());
          const IdentExpr* id = BareIdentOf(base);
          if (id == nullptr || id->name.empty() || id->name[0] == '$') {
            continue;
          }
          if (known_names.contains(id->name)) {
            continue;
          }
          if (gctx != nullptr &&
              (gctx->params.contains(id->name) ||
               (!gctx->prefix.empty() && known_names.contains(gctx->prefix + "." + id->name)))) {
            continue;
          }
          SV_RETURN_IF_ERROR(
              emit_error(sv::Format("undeclared identifier '{}' in sensitivity list", id->name),
                         base != nullptr ? base->loc : proc->loc));
        }
      }
    }

    // 2. IEEE 1800-2023 §6.5: a variable cannot have multiple whole continuous assignments
    //    nor mix continuous and procedural assignments on overlapping bits.
    std::unordered_map<std::string, uint32_t> whole_cont_drivers;
    std::unordered_set<std::string> whole_cont_driven;
    std::unordered_set<std::string> any_cont_driven;
    for (const ContinuousAssignDecl* ca : inst.assigns) {
      if (ca == nullptr || ca->lhs == nullptr) {
        continue;
      }
      if (const IdentExpr* bare = BareIdentOf(ca->lhs.get());
          bare != nullptr && var_names.contains(bare->name)) {
        const uint32_t cnt = ++whole_cont_drivers[bare->name];
        if (cnt == 2u) {
          SV_RETURN_IF_ERROR(
              emit_error(sv::Format("cannot have multiple continuous assignments to variable '{}' "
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
                  SV_RETURN_IF_ERROR(emit_error(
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
              }
              return OkStatus();
            },
            s->node);
      };
      const std::unordered_set<std::string> empty_shadow;
      for (const ProcessDecl* proc : inst.processes) {
        if (proc != nullptr) {
          SV_RETURN_IF_ERROR(check_proc_writes(proc->body.get(), empty_shadow, check_proc_writes));
        }
      }
    }
  }
  return OkStatus();
}

}  // namespace sv::sema::detail

namespace sv::sema {

void CheckImplicitStaticInit(const syntax::CompilationUnit& unit, DiagnosticBag& diags,
                             uint32_t filter_file_id) {
  const detail::EmitConformanceErrorFn emit_fn = [&](std::string msg, SourceLoc loc) -> Status {
    if (filter_file_id == 0u || loc.file == 0u || loc.file == filter_file_id) {
      diags.EmitError(DiagnosticCode::kElabGeneral, std::move(msg),
                      DiagnosticSpan{.line = loc.line, .column = loc.column, .length = 1u});
    }
    return OkStatus();
  };
  const Status st = detail::ValidateImplicitStaticUnit(unit, emit_fn);
  (void)st;
}

}  // namespace sv::sema
