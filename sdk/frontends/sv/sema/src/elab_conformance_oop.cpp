/// @file
/// @brief IEEE 1800-2023 OOP, `new`, override, `interface class`, member access,
///        and abstract/`const`/`extern` class semantic conformance validators.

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
        } else if constexpr (std::is_same_v<T, WaitOrderStmt>) {
          for (const ExprPtr& ev : node.events) {
            SV_RETURN_IF_ERROR(ValidateNewExpr(ev.get(), false, emit_error));
          }
          SV_RETURN_IF_ERROR(ValidateNewStmt(node.pass_stmt.get(), emit_error));
          SV_RETURN_IF_ERROR(ValidateNewStmt(node.fail_stmt.get(), emit_error));
        } else if constexpr (std::is_same_v<T, TriggerStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewExpr(node.delay.get(), false, emit_error));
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
        } else if constexpr (std::is_same_v<T, ExpectStmt>) {
          SV_RETURN_IF_ERROR(ValidateNewStmt(node.pass_stmt.get(), emit_error));
          SV_RETURN_IF_ERROR(ValidateNewStmt(node.fail_stmt.get(), emit_error));
        } else if constexpr (std::is_same_v<T, CheckerInstStmt>) {
          for (const auto& [_, pe] : node.port_conns) {
            SV_RETURN_IF_ERROR(ValidateNewExpr(pe.get(), false, emit_error));
          }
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

}  // namespace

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
          } else if constexpr (std::is_same_v<T, AliasDecl>) {
            for (const ExprPtr& net : node.nets) {
              SV_RETURN_IF_ERROR(ValidateNewExpr(net.get(), false, emit_error));
            }
            return OkStatus();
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
      // IEEE 1800-2023 §§18.6.3, 18.8, 18.9. These methods are implicit in
      // every class, even without a declared base class or any rand fields.
      if (m.name == "randomize" || m.name == "rand_mode" || m.name == "constraint_mode") {
        SV_RETURN_IF_ERROR(emit_error(
            sv::Format("'{}' is a built-in method and cannot be overridden", m.name), m.loc));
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
// 6. IEEE 1800-2012 §8.26 Interface Class Conformance (E3019) &
//    IEEE 1800-2005 §8.18 Local/Protected Member Access Control (E3020)
// =============================================================================

Status ValidateInterfaceClassConformance(const DesignIndex& index,
                                         const EmitConformanceCodedErrorFn& emit_coded) {
  for (const ClassSymbol& cls : index.Classes()) {
    if (cls.decl == nullptr) {
      continue;
    }
    if (cls.enclosing_kind == ScopeKind::kPackage) {
      if (const PackageSymbol* pkg = index.GetPackage(cls.enclosing_id);
          pkg != nullptr && pkg->name == "std") {
        continue;
      }
    }

    if (cls.is_interface_class) {
      // (a) IEEE 1800-2012 §8.26.1: interface class may contain only pure virtual methods,
      // typedefs, and parameters/localparams.
      for (const VarDecl& f : cls.decl->fields) {
        SV_RETURN_IF_ERROR(emit_coded(
            DiagnosticCode::kElabInterfaceClassConformance,
            sv::Format("interface class '{}' cannot declare data property '{}' (IEEE 1800-2023 "
                       "§8.26.1)",
                       cls.name, f.name),
            f.loc));
      }
      for (const SubprogramDecl& m : cls.decl->methods) {
        if (!m.is_pure || !m.is_virtual) {
          SV_RETURN_IF_ERROR(emit_coded(
              DiagnosticCode::kElabInterfaceClassConformance,
              sv::Format("method '{}' in interface class '{}' must be declared 'pure virtual' "
                         "(IEEE 1800-2023 §8.26.1)",
                         m.name, cls.name),
              m.loc));
        }
      }
      for (const ConstraintDecl& c : cls.decl->constraints) {
        SV_RETURN_IF_ERROR(emit_coded(
            DiagnosticCode::kElabInterfaceClassConformance,
            sv::Format("interface class '{}' cannot declare constraint '{}' (IEEE 1800-2023 "
                       "§8.26.1)",
                       cls.name, c.name),
            c.loc));
      }
      for (const CovergroupDecl& cg : cls.decl->covergroups) {
        SV_RETURN_IF_ERROR(emit_coded(
            DiagnosticCode::kElabInterfaceClassConformance,
            sv::Format("interface class '{}' cannot declare covergroup '{}' (IEEE 1800-2023 "
                       "§8.26.1)",
                       cls.name, cg.name),
            cg.loc));
      }
      // (c) IEEE 1800-2012 §8.26.3: interface class cannot use `implements` and can only
      // `extends` other interface classes.
      if (!cls.decl->implements_list.empty()) {
        SV_RETURN_IF_ERROR(emit_coded(
            DiagnosticCode::kElabInterfaceClassConformance,
            sv::Format("interface class '{}' cannot use 'implements'; use 'extends' (IEEE "
                       "1800-2023 §8.26.3)",
                       cls.name),
            cls.loc));
      }
      for (const uint32_t bid : index.DirectBaseClasses(cls.id)) {
        if (const ClassSymbol* base = index.GetClass(bid);
            base != nullptr && !base->is_interface_class) {
          SV_RETURN_IF_ERROR(emit_coded(
              DiagnosticCode::kElabInterfaceClassConformance,
              sv::Format("interface class '{}' cannot extend non-interface class '{}' (IEEE "
                         "1800-2023 §8.26.3)",
                         cls.name, base->name),
              cls.loc));
        }
      }
      continue;
    }

    // (c) Non-interface class cannot `extends` an interface class and cannot `implements` a
    // non-interface class.
    for (const uint32_t bid : index.DirectBaseClasses(cls.id)) {
      if (const ClassSymbol* base = index.GetClass(bid);
          base != nullptr && base->is_interface_class) {
        SV_RETURN_IF_ERROR(emit_coded(
            DiagnosticCode::kElabInterfaceClassConformance,
            sv::Format("class '{}' cannot 'extends' interface class '{}'; use 'implements' (IEEE "
                       "1800-2023 §8.26.2)",
                       cls.name, base->name),
            cls.loc));
      }
    }
    for (const uint32_t iid : index.DirectImplementedInterfaces(cls.id)) {
      if (const ClassSymbol* iface = index.GetClass(iid);
          iface != nullptr && !iface->is_interface_class) {
        SV_RETURN_IF_ERROR(emit_coded(
            DiagnosticCode::kElabInterfaceClassConformance,
            sv::Format("class '{}' cannot 'implements' non-interface class '{}' (IEEE 1800-2023 "
                       "§8.26.2)",
                       cls.name, iface->name),
            cls.loc));
      }
    }

    // (b) IEEE 1800-2012 §8.26.2: non-abstract class implementing interface classes must implement
    // every transitive pure virtual method.
    if (!cls.is_virtual) {
      const std::vector<uint32_t> ifaces = index.ImplementedInterfaces(cls.id);
      if (!ifaces.empty()) {
        std::unordered_set<std::string_view> implemented_methods;
        auto collect_impls = [&](uint32_t cid) {
          const ClassSymbol* c = index.GetClass(cid);
          if (c == nullptr || c->is_interface_class) {
            return;
          }
          for (const uint32_t mid : c->method_ids) {
            if (const SubprogramSymbol* ms = index.GetSubprogram(mid);
                ms != nullptr && !ms->is_pure) {
              implemented_methods.insert(ms->name);
            }
          }
        };
        collect_impls(cls.id);
        for (const uint32_t bid : index.BaseClasses(cls.id)) {
          collect_impls(bid);
        }
        for (const uint32_t iid : ifaces) {
          const ClassSymbol* ic = index.GetClass(iid);
          if (ic == nullptr || !ic->is_interface_class) {
            continue;
          }
          for (const uint32_t mid : ic->method_ids) {
            if (const SubprogramSymbol* req = index.GetSubprogram(mid);
                req != nullptr && req->is_pure && !implemented_methods.contains(req->name)) {
              SV_RETURN_IF_ERROR(emit_coded(
                  DiagnosticCode::kElabInterfaceClassConformance,
                  sv::Format("non-abstract class '{}' must implement pure virtual method '{}' from "
                             "interface class '{}' (IEEE 1800-2023 §8.26.2)",
                             cls.name, req->name, ic->name),
                  cls.loc));
            }
          }
        }
      }
    }
  }
  return OkStatus();
}

Status ValidateClassMemberAccess(const CompilationUnit& unit, const DesignIndex& index,
                                 const TypeResolver& resolver,
                                 const EmitConformanceCodedErrorFn& emit_coded) {
  std::unordered_map<const ClassDecl*, uint32_t> class_by_decl;
  class_by_decl.reserve(index.Classes().size());
  for (const ClassSymbol& c : index.Classes()) {
    if (c.decl != nullptr) {
      class_by_decl.emplace(c.decl, c.id);
    }
  }
  std::unordered_map<const SubprogramDecl*, uint32_t> sub_by_decl;
  sub_by_decl.reserve(index.Subprograms().size());
  for (const SubprogramSymbol& s : index.Subprograms()) {
    if (s.decl != nullptr) {
      sub_by_decl.emplace(s.decl, s.id);
    }
    if (s.impl_decl != nullptr) {
      sub_by_decl.emplace(s.impl_decl, s.id);
    }
  }

  auto check_member_vis = [&](const ClassMemberResult& mr, std::string_view member_name,
                              uint32_t caller_cid, SourceLoc loc) -> Status {
    bool is_local = false;
    bool is_protected = false;
    if (mr.kind == ClassMemberResult::Kind::kField && mr.field != nullptr) {
      is_local = mr.field->is_local;
      is_protected = mr.field->is_protected;
    } else if (mr.kind == ClassMemberResult::Kind::kMethod && mr.method != nullptr) {
      is_local = mr.method->is_local;
      is_protected = mr.method->is_protected;
    } else {
      return OkStatus();
    }
    if (!is_local && !is_protected) {
      return OkStatus();
    }
    const uint32_t owner_cid = mr.owner_class_id;
    const ClassSymbol* owner_cls = index.GetClass(owner_cid);
    const std::string_view owner_name =
        owner_cls != nullptr ? std::string_view(owner_cls->name) : std::string_view("<class>");
    if (is_local) {
      if (caller_cid != owner_cid) {
        return emit_coded(
            DiagnosticCode::kElabAccessViolation,
            sv::Format("cannot access 'local' member '{}' of class '{}' from outside its "
                       "declaring class (IEEE 1800-2023 §8.18)",
                       member_name, owner_name),
            loc);
      }
      return OkStatus();
    }
    if (caller_cid == kInvalidSymbolId ||
        (caller_cid != owner_cid && !index.InheritsFrom(caller_cid, owner_cid))) {
      return emit_coded(
          DiagnosticCode::kElabAccessViolation,
          sv::Format("cannot access 'protected' member '{}' of class '{}' from unrelated scope "
                     "(IEEE 1800-2023 §8.18)",
                     member_name, owner_name),
          loc);
    }
    return OkStatus();
  };

  auto is_local_or_arg = [](std::string_view name, const ScopeContext& ctx) noexcept -> bool {
    if (ctx.local_vars.contains(std::string(name))) {
      return true;
    }
    if (ctx.subprogram_decl != nullptr) {
      for (const VarDecl& lv : ctx.subprogram_decl->local_vars) {
        if (lv.name == name) {
          return true;
        }
      }
      for (const SubprogramArg& arg : ctx.subprogram_decl->args) {
        if (arg.name == name) {
          return true;
        }
      }
    }
    return false;
  };

  auto walk_expr = [&](const Expr* e, const ScopeContext& ctx, auto& self) -> Status {
    if (e == nullptr) {
      return OkStatus();
    }
    return std::visit(
        [&](const auto& node) -> Status {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, MemberExpr>) {
            SV_RETURN_IF_ERROR(self(node.base.get(), ctx, self));
            if (node.base != nullptr) {
              const ExprTypeResult base_res = resolver.TypeOf(*node.base, ctx);
              if (base_res.class_sym != nullptr && base_res.unpacked_dims.empty()) {
                const ClassMemberResult mr = index.FindMember(base_res.class_sym->id, node.member,
                                                              /*include_inherited=*/true);
                SV_RETURN_IF_ERROR(check_member_vis(mr, node.member, ctx.class_id, e->loc));
              }
            }
          } else if constexpr (std::is_same_v<T, IdentExpr>) {
            if (!node.package_scope.empty() && node.package_scope != "local") {
              if (const ClassSymbol* cls = index.FindClass(node.package_scope, ctx);
                  cls != nullptr) {
                const ClassMemberResult mr =
                    index.FindMember(cls->id, node.name, /*include_inherited=*/true);
                SV_RETURN_IF_ERROR(check_member_vis(mr, node.name, ctx.class_id, e->loc));
              }
            } else if (!node.scope_chain.empty()) {
              std::string qname;
              for (size_t i = 0; i < node.scope_chain.size(); ++i) {
                if (i > 0u) {
                  qname += "::";
                }
                qname += node.scope_chain[i].name;
              }
              if (const ClassSymbol* cls = index.FindClass(qname, ctx); cls != nullptr) {
                const ClassMemberResult mr =
                    index.FindMember(cls->id, node.name, /*include_inherited=*/true);
                SV_RETURN_IF_ERROR(check_member_vis(mr, node.name, ctx.class_id, e->loc));
              }
            } else if (ctx.class_id != kInvalidSymbolId && !is_local_or_arg(node.name, ctx)) {
              const ClassMemberResult mr =
                  index.FindMember(ctx.class_id, node.name, /*include_inherited=*/true);
              if (mr && mr.owner_class_id != ctx.class_id) {
                SV_RETURN_IF_ERROR(check_member_vis(mr, node.name, ctx.class_id, e->loc));
              }
            }
          } else if constexpr (std::is_same_v<T, IndexExpr>) {
            SV_RETURN_IF_ERROR(self(node.base.get(), ctx, self));
            SV_RETURN_IF_ERROR(self(node.index.get(), ctx, self));
          } else if constexpr (std::is_same_v<T, SliceExpr>) {
            SV_RETURN_IF_ERROR(self(node.base.get(), ctx, self));
            SV_RETURN_IF_ERROR(self(node.lhs.get(), ctx, self));
            SV_RETURN_IF_ERROR(self(node.rhs.get(), ctx, self));
          } else if constexpr (std::is_same_v<T, UnaryExpr>) {
            SV_RETURN_IF_ERROR(self(node.operand.get(), ctx, self));
          } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            SV_RETURN_IF_ERROR(self(node.lhs.get(), ctx, self));
            SV_RETURN_IF_ERROR(self(node.rhs.get(), ctx, self));
          } else if constexpr (std::is_same_v<T, TernaryExpr>) {
            SV_RETURN_IF_ERROR(self(node.cond.get(), ctx, self));
            SV_RETURN_IF_ERROR(self(node.then_expr.get(), ctx, self));
            SV_RETURN_IF_ERROR(self(node.else_expr.get(), ctx, self));
          } else if constexpr (std::is_same_v<T, CallExpr>) {
            SV_RETURN_IF_ERROR(self(node.callee.get(), ctx, self));
            for (const ExprPtr& arg : node.args) {
              SV_RETURN_IF_ERROR(self(arg.get(), ctx, self));
            }
            SV_RETURN_IF_ERROR(self(node.array_with_expr.get(), ctx, self));
          } else if constexpr (std::is_same_v<T, CastExpr>) {
            SV_RETURN_IF_ERROR(self(node.operand.get(), ctx, self));
          } else if constexpr (std::is_same_v<T, AssignExpr>) {
            SV_RETURN_IF_ERROR(self(node.lhs.get(), ctx, self));
            SV_RETURN_IF_ERROR(self(node.rhs.get(), ctx, self));
          } else if constexpr (std::is_same_v<T, ConcatExpr>) {
            for (const ExprPtr& el : node.elements) {
              SV_RETURN_IF_ERROR(self(el.get(), ctx, self));
            }
          } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
            SV_RETURN_IF_ERROR(self(node.count.get(), ctx, self));
            for (const ExprPtr& el : node.elements) {
              SV_RETURN_IF_ERROR(self(el.get(), ctx, self));
            }
          } else if constexpr (std::is_same_v<T, InsideExpr>) {
            SV_RETURN_IF_ERROR(self(node.value.get(), ctx, self));
            for (const InsideRange& r : node.ranges) {
              SV_RETURN_IF_ERROR(self(r.low.get(), ctx, self));
              SV_RETURN_IF_ERROR(self(r.high.get(), ctx, self));
            }
          } else if constexpr (std::is_same_v<T, NewExpr>) {
            SV_RETURN_IF_ERROR(self(node.array_size.get(), ctx, self));
            for (const ExprPtr& arg : node.args) {
              SV_RETURN_IF_ERROR(self(arg.get(), ctx, self));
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
              SV_RETURN_IF_ERROR(walk_expr(lv.init.get(), inner, walk_expr));
              inner.local_vars.insert_or_assign(lv.name, &lv);
            }
            for (const StmtPtr& st : node.stmts) {
              SV_RETURN_IF_ERROR(self(st.get(), inner, self));
            }
          } else if constexpr (std::is_same_v<T, ForkStmt>) {
            ScopeContext inner = ctx;
            for (const VarDecl& lv : node.locals) {
              SV_RETURN_IF_ERROR(walk_expr(lv.init.get(), inner, walk_expr));
              inner.local_vars.insert_or_assign(lv.name, &lv);
            }
            for (const StmtPtr& br : node.branches) {
              SV_RETURN_IF_ERROR(self(br.get(), inner, self));
            }
          } else if constexpr (std::is_same_v<T, AssignStmt>) {
            SV_RETURN_IF_ERROR(walk_expr(node.lhs.get(), ctx, walk_expr));
            SV_RETURN_IF_ERROR(walk_expr(node.rhs.get(), ctx, walk_expr));
          } else if constexpr (std::is_same_v<T, ExprStmt>) {
            SV_RETURN_IF_ERROR(walk_expr(node.expr.get(), ctx, walk_expr));
          } else if constexpr (std::is_same_v<T, IfStmt>) {
            SV_RETURN_IF_ERROR(walk_expr(node.cond.get(), ctx, walk_expr));
            SV_RETURN_IF_ERROR(self(node.then_branch.get(), ctx, self));
            SV_RETURN_IF_ERROR(self(node.else_branch.get(), ctx, self));
          } else if constexpr (std::is_same_v<T, CaseStmt>) {
            SV_RETURN_IF_ERROR(walk_expr(node.selector.get(), ctx, walk_expr));
            for (const CaseItem& ci : node.items) {
              for (const ExprPtr& pat : ci.patterns) {
                SV_RETURN_IF_ERROR(walk_expr(pat.get(), ctx, walk_expr));
              }
              SV_RETURN_IF_ERROR(self(ci.body.get(), ctx, self));
            }
          } else if constexpr (std::is_same_v<T, ForStmt>) {
            ScopeContext inner = ctx;
            for (const VarDecl& iv : node.init_vars) {
              SV_RETURN_IF_ERROR(walk_expr(iv.init.get(), inner, walk_expr));
              inner.local_vars.insert_or_assign(iv.name, &iv);
            }
            for (const StmtPtr& st : node.init_stmts) {
              SV_RETURN_IF_ERROR(self(st.get(), inner, self));
            }
            SV_RETURN_IF_ERROR(walk_expr(node.cond.get(), inner, walk_expr));
            for (const StmtPtr& st : node.step_stmts) {
              SV_RETURN_IF_ERROR(self(st.get(), inner, self));
            }
            SV_RETURN_IF_ERROR(self(node.body.get(), inner, self));
          } else if constexpr (std::is_same_v<T, ForeachStmt>) {
            SV_RETURN_IF_ERROR(walk_expr(node.array_expr.get(), ctx, walk_expr));
            SV_RETURN_IF_ERROR(self(node.body.get(), ctx, self));
          } else if constexpr (std::is_same_v<T, WhileStmt>) {
            SV_RETURN_IF_ERROR(walk_expr(node.cond.get(), ctx, walk_expr));
            SV_RETURN_IF_ERROR(self(node.body.get(), ctx, self));
          } else if constexpr (std::is_same_v<T, RepeatStmt>) {
            SV_RETURN_IF_ERROR(walk_expr(node.count.get(), ctx, walk_expr));
            SV_RETURN_IF_ERROR(self(node.body.get(), ctx, self));
          } else if constexpr (std::is_same_v<T, ForeverStmt> || std::is_same_v<T, DelayStmt> ||
                               std::is_same_v<T, EventCtrlStmt> || std::is_same_v<T, WaitStmt> ||
                               std::is_same_v<T, CycleDelayStmt>) {
            SV_RETURN_IF_ERROR(self(node.body.get(), ctx, self));
          } else if constexpr (std::is_same_v<T, ReturnStmt>) {
            SV_RETURN_IF_ERROR(walk_expr(node.value.get(), ctx, walk_expr));
          } else if constexpr (std::is_same_v<T, WaitOrderStmt>) {
            for (const ExprPtr& ev : node.events) {
              SV_RETURN_IF_ERROR(walk_expr(ev.get(), ctx, walk_expr));
            }
            SV_RETURN_IF_ERROR(self(node.pass_stmt.get(), ctx, self));
            SV_RETURN_IF_ERROR(self(node.fail_stmt.get(), ctx, self));
          } else if constexpr (std::is_same_v<T, TriggerStmt>) {
            SV_RETURN_IF_ERROR(walk_expr(node.delay.get(), ctx, walk_expr));
            SV_RETURN_IF_ERROR(walk_expr(node.event_expr.get(), ctx, walk_expr));
          } else if constexpr (std::is_same_v<T, ImmediateAssertStmt>) {
            SV_RETURN_IF_ERROR(walk_expr(node.cond.get(), ctx, walk_expr));
            SV_RETURN_IF_ERROR(self(node.pass_stmt.get(), ctx, self));
            SV_RETURN_IF_ERROR(self(node.fail_stmt.get(), ctx, self));
          } else if constexpr (std::is_same_v<T, ExpectStmt>) {
            SV_RETURN_IF_ERROR(self(node.pass_stmt.get(), ctx, self));
            SV_RETURN_IF_ERROR(self(node.fail_stmt.get(), ctx, self));
          } else if constexpr (std::is_same_v<T, CheckerInstStmt>) {
            for (const auto& [_, pe] : node.port_conns) {
              SV_RETURN_IF_ERROR(walk_expr(pe.get(), ctx, walk_expr));
            }
          }
          return OkStatus();
        },
        s->node);
  };

  auto walk_sub = [&](const SubprogramDecl& sub, ScopeContext ctx) -> Status {
    if (const auto sit = sub_by_decl.find(&sub); sit != sub_by_decl.end()) {
      if (const SubprogramSymbol* sym = index.GetSubprogram(sit->second); sym != nullptr) {
        ctx.subprogram_id = sym->id;
        if (sym->owner_kind == ScopeKind::kClass) {
          ctx = resolver.MakeClassScope(sym->owner_id);
          ctx.subprogram_id = sym->id;
        }
      }
    }
    ctx.subprogram_decl = &sub;
    for (const VarDecl& lv : sub.local_vars) {
      SV_RETURN_IF_ERROR(walk_expr(lv.init.get(), ctx, walk_expr));
    }
    for (const StmtPtr& st : sub.body) {
      SV_RETURN_IF_ERROR(walk_stmt(st.get(), ctx, walk_stmt));
    }
    return OkStatus();
  };

  auto walk_class = [&](const ClassDecl& cls, auto& self) -> Status {
    ScopeContext cls_ctx;
    if (const auto cit = class_by_decl.find(&cls); cit != class_by_decl.end()) {
      cls_ctx = resolver.MakeClassScope(cit->second);
    }
    for (const VarDecl& f : cls.fields) {
      SV_RETURN_IF_ERROR(walk_expr(f.init.get(), cls_ctx, walk_expr));
    }
    for (const SubprogramDecl& m : cls.methods) {
      SV_RETURN_IF_ERROR(walk_sub(m, cls_ctx));
    }
    for (const ClassDecl& nested : cls.nested_classes) {
      SV_RETURN_IF_ERROR(self(nested, self));
    }
    return OkStatus();
  };

  auto walk_items = [&](const std::vector<ModuleItem>& items, const ScopeContext& ctx,
                        auto& self) -> Status {
    for (const ModuleItem& item : items) {
      Status st = std::visit(
          [&](const auto& node) -> Status {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, VarDecl>) {
              return walk_expr(node.init.get(), ctx, walk_expr);
            } else if constexpr (std::is_same_v<T, ContinuousAssignDecl>) {
              SV_RETURN_IF_ERROR(walk_expr(node.lhs.get(), ctx, walk_expr));
              return walk_expr(node.rhs.get(), ctx, walk_expr);
            } else if constexpr (std::is_same_v<T, ProcessDecl>) {
              return walk_stmt(node.body.get(), ctx, walk_stmt);
            } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
              return walk_sub(node, ctx);
            } else if constexpr (std::is_same_v<T, ClassDecl>) {
              return walk_class(node, walk_class);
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

// =============================================================================
// 6c. IEEE 1800-2023 §8.15 / §8.19 / §8.21 / §8.24 Abstract Class, Instance `const`,
//     and Out-of-Block `extern` Method Validation
// =============================================================================

Status ValidateAbstractConstAndExternClasses(const CompilationUnit& unit, const DesignIndex& index,
                                             const TypeResolver& resolver,
                                             const EmitConformanceErrorFn& emit_error) {
  auto simple_dt_sig = [](const DataType& dt) -> std::string {
    switch (dt.kind) {
      case BaseTypeKind::kVoid:
        return "void";
      case BaseTypeKind::kInt:
        return "int";
      case BaseTypeKind::kInteger:
        return "integer";
      case BaseTypeKind::kShortint:
        return "shortint";
      case BaseTypeKind::kLongint:
        return "longint";
      case BaseTypeKind::kByte:
        return "byte";
      case BaseTypeKind::kBit:
        return "bit";
      case BaseTypeKind::kLogic:
        return "logic";
      case BaseTypeKind::kReal:
        return dt.is_shortreal ? "shortreal" : "real";
      case BaseTypeKind::kString:
        return "string";
      case BaseTypeKind::kChandle:
        return "chandle";
      case BaseTypeKind::kEvent:
        return "event";
      case BaseTypeKind::kNamed:
        return dt.type_name;
      default:
        return {};
    }
  };

  // 1. Validate out-of-block `extern` method signature parity across unit, packages, and modules.
  auto check_oob_methods = [&](const std::vector<ModuleItem>& items,
                               const ScopeContext& ctx) -> Status {
    for (const ModuleItem& item : items) {
      const auto* sub = std::get_if<SubprogramDecl>(&item.node);
      if (sub == nullptr) {
        continue;
      }
      const size_t sep = sub->name.rfind("::");
      if (sep == std::string::npos) {
        continue;
      }
      std::string cls_name = sub->name.substr(0, sep);
      if (const size_t hp = cls_name.find('#'); hp != std::string::npos) {
        cls_name = cls_name.substr(0, hp);
      }
      if (const size_t last_col = cls_name.rfind("::"); last_col != std::string::npos) {
        cls_name = cls_name.substr(last_col + 2u);
      }
      const std::string method_name = sub->name.substr(sep + 2u);
      const ClassSymbol* cls = index.FindClass(cls_name, ctx);
      if (cls == nullptr) {
        continue;
      }
      const auto mit = cls->methods_by_name.find(method_name);
      if (mit == cls->methods_by_name.end()) {
        SV_RETURN_IF_ERROR(
            emit_error(sv::Format("out-of-block method '{}::{}' has no matching 'extern' prototype",
                                  cls_name, method_name),
                       sub->loc));
        continue;
      }
      const MethodSymbol* ms = index.GetSubprogram(mit->second);
      if (ms == nullptr || ms->proto_decl == nullptr) {
        SV_RETURN_IF_ERROR(emit_error(
            sv::Format("out-of-block method '{}::{}' does not match an 'extern' prototype",
                       cls_name, method_name),
            sub->loc));
        continue;
      }
      const SubprogramDecl& proto = *ms->proto_decl;
      if (sub->is_task != proto.is_task) {
        SV_RETURN_IF_ERROR(emit_error(
            sv::Format(
                "out-of-block method '{}::{}' does not match function/task kind of prototype",
                cls_name, method_name),
            sub->loc));
      }
      if (!sub->is_task && !proto.is_task && method_name != "new") {
        const std::string body_ret = simple_dt_sig(sub->return_type);
        const std::string proto_ret = simple_dt_sig(proto.return_type);
        if (!body_ret.empty() && !proto_ret.empty() && body_ret != proto_ret) {
          SV_RETURN_IF_ERROR(emit_error(
              sv::Format("return type '{}' of out-of-block method '{}::{}' does not match '{}'",
                         body_ret, cls_name, method_name, proto_ret),
              sub->loc));
        }
      }
      if (sub->args.size() != proto.args.size()) {
        SV_RETURN_IF_ERROR(
            emit_error(sv::Format("out-of-block method '{}::{}' has {} argument(s), expected {}",
                                  cls_name, method_name, sub->args.size(), proto.args.size()),
                       sub->loc));
      } else {
        for (size_t i = 0; i < sub->args.size(); ++i) {
          const PortDir bd =
              (sub->args[i].dir == PortDir::kNone) ? PortDir::kInput : sub->args[i].dir;
          const PortDir pd =
              (proto.args[i].dir == PortDir::kNone) ? PortDir::kInput : proto.args[i].dir;
          if (bd != pd) {
            SV_RETURN_IF_ERROR(emit_error(
                sv::Format("argument '{}' direction mismatch in out-of-block method '{}::{}'",
                           sub->args[i].name, cls_name, method_name),
                sub->loc));
          }
          const std::string bt = simple_dt_sig(sub->args[i].type);
          const std::string pt = simple_dt_sig(proto.args[i].type);
          if (!bt.empty() && !pt.empty() && bt != pt) {
            SV_RETURN_IF_ERROR(emit_error(
                sv::Format("argument '{}' type '{}' in out-of-block method '{}::{}' does not "
                           "match prototype type '{}'",
                           sub->args[i].name, bt, cls_name, method_name, pt),
                sub->loc));
          }
        }
      }
    }
    return OkStatus();
  };

  SV_RETURN_IF_ERROR(check_oob_methods(unit.unit_items, ScopeContext{}));
  for (const PackageDecl& pkg : unit.packages) {
    ScopeContext pctx;
    if (const PackageSymbol* ps = index.FindPackage(pkg.name); ps != nullptr) {
      pctx = resolver.MakePackageScope(ps->id);
    }
    SV_RETURN_IF_ERROR(check_oob_methods(pkg.items, pctx));
  }
  for (const ModuleDecl& mod : unit.modules) {
    ScopeContext mctx;
    if (const ModuleSymbol* ms = index.FindModule(mod.name); ms != nullptr) {
      mctx = resolver.MakeModuleScope(ms->id);
    }
    SV_RETURN_IF_ERROR(check_oob_methods(mod.items, mctx));
  }

  // 2. Walk statements to catch abstract `virtual class` instantiation (`new()`) and illegal
  //    assignments to global/instance `const` class properties (§8.19, §8.21).
  auto is_direct_ctor_new = [](const Expr* rhs) -> const NewExpr* {
    if (rhs == nullptr) {
      return nullptr;
    }
    const auto* ne = std::get_if<NewExpr>(&rhs->node);
    if (ne == nullptr || ne->array_size != nullptr || ne->is_shallow_copy) {
      return nullptr;
    }
    return ne;
  };

  auto make_owner_scope = [&](ScopeKind kind, uint32_t id) -> ScopeContext {
    switch (kind) {
      case ScopeKind::kPackage:
        return resolver.MakePackageScope(id);
      case ScopeKind::kModule:
        return resolver.MakeModuleScope(id);
      case ScopeKind::kClass:
        return resolver.MakeClassScope(id);
      default:
        return ScopeContext{};
    }
  };

  auto type_is_class_type_param = [&](const DataType& dt, const ScopeContext& ctx, uint32_t depth,
                                      auto& self) -> bool {
    if (depth > 8u || dt.kind != BaseTypeKind::kNamed || dt.type_name.empty()) {
      return false;
    }
    const ScopedSymbolResult sym = dt.package_name.empty()
                                       ? index.LookupVisibleSymbol(dt.type_name, ctx)
                                       : index.LookupScopedSymbol(dt.package_name, dt.type_name);
    if (sym.kind == ScopedSymbolResult::Kind::kParam && sym.param_sym != nullptr &&
        sym.param_sym->is_type_param) {
      return true;
    }
    if (sym.kind == ScopedSymbolResult::Kind::kTypedef && sym.typedef_sym != nullptr &&
        sym.typedef_sym->decl != nullptr) {
      const ScopeContext oc =
          make_owner_scope(sym.typedef_sym->owner_kind, sym.typedef_sym->owner_id);
      return self(sym.typedef_sym->decl->type, oc, depth + 1u, self);
    }
    return false;
  };

  auto lhs_is_class_type_param = [&](const Expr* lhs, const ScopeContext& ctx) -> bool {
    while (lhs != nullptr) {
      if (const auto* idx = std::get_if<IndexExpr>(&lhs->node); idx != nullptr) {
        lhs = idx->base.get();
        continue;
      }
      if (const auto* sl = std::get_if<SliceExpr>(&lhs->node); sl != nullptr) {
        lhs = sl->base.get();
        continue;
      }
      break;
    }
    if (lhs == nullptr) {
      return false;
    }
    if (const auto* id = std::get_if<IdentExpr>(&lhs->node); id != nullptr) {
      if (id->package_scope.empty() && id->scope_chain.empty()) {
        if (const auto it = ctx.local_vars.find(id->name);
            it != ctx.local_vars.end() && it->second != nullptr) {
          return type_is_class_type_param(it->second->type, ctx, 0u, type_is_class_type_param);
        }
        if (ctx.subprogram_decl != nullptr) {
          for (const SubprogramArg& arg : ctx.subprogram_decl->args) {
            if (arg.name == id->name) {
              return type_is_class_type_param(arg.type, ctx, 0u, type_is_class_type_param);
            }
          }
          if (ctx.subprogram_decl->name == id->name) {
            return type_is_class_type_param(ctx.subprogram_decl->return_type, ctx, 0u,
                                            type_is_class_type_param);
          }
        }
        if (ctx.class_id != kInvalidSymbolId) {
          const ClassMemberResult mr = index.FindMember(ctx.class_id, id->name);
          if (mr.kind == ClassMemberResult::Kind::kField && mr.field != nullptr &&
              mr.field->decl != nullptr) {
            return type_is_class_type_param(mr.field->decl->type,
                                            resolver.MakeClassScope(mr.owner_class_id), 0u,
                                            type_is_class_type_param);
          }
        }
      }
      const ScopedSymbolResult sym = id->package_scope.empty()
                                         ? index.LookupVisibleSymbol(id->name, ctx)
                                         : index.LookupScopedSymbol(id->package_scope, id->name);
      if (sym.kind == ScopedSymbolResult::Kind::kVar && sym.var_sym != nullptr &&
          sym.var_sym->decl != nullptr) {
        const ScopeContext oc = make_owner_scope(sym.var_sym->owner_kind, sym.var_sym->owner_id);
        return type_is_class_type_param(sym.var_sym->decl->type, oc, 0u, type_is_class_type_param);
      }
      return false;
    }
    if (const auto* me = std::get_if<MemberExpr>(&lhs->node);
        me != nullptr && me->base != nullptr) {
      const ClassSymbol* base_cls = nullptr;
      if (std::holds_alternative<ThisExpr>(me->base->node) && ctx.class_id != kInvalidSymbolId) {
        base_cls = index.GetClass(ctx.class_id);
      } else {
        base_cls = resolver.TypeOf(*me->base, ctx).class_sym;
      }
      if (base_cls != nullptr) {
        const ClassMemberResult mr = index.FindMember(base_cls->id, me->member);
        if (mr.kind == ClassMemberResult::Kind::kField && mr.field != nullptr &&
            mr.field->decl != nullptr) {
          return type_is_class_type_param(mr.field->decl->type,
                                          resolver.MakeClassScope(mr.owner_class_id), 0u,
                                          type_is_class_type_param);
        }
      }
    }
    return false;
  };

  auto check_abstract_new = [&](const ExprTypeResult& target_ty, bool target_is_type_param,
                                const NewExpr* ne, const ScopeContext& ctx,
                                SourceLoc loc) -> Status {
    if (ne == nullptr) {
      return OkStatus();
    }
    const ClassSymbol* cls = nullptr;
    if (!ne->class_scope.empty()) {
      const ScopedSymbolResult scoped = index.LookupVisibleSymbol(ne->class_scope.Str(), ctx);
      if (scoped.kind == ScopedSymbolResult::Kind::kParam && scoped.param_sym != nullptr &&
          scoped.param_sym->is_type_param) {
        return OkStatus();
      }
      cls = index.FindClass(ne->class_scope.Str(), ctx);
    } else {
      if (target_is_type_param) {
        return OkStatus();
      }
      cls = target_ty.class_sym;
    }
    if (cls != nullptr && (cls->is_virtual || cls->is_interface_class)) {
      return emit_error(sv::Format("cannot instantiate abstract class '{}'", cls->name), loc);
    }
    return OkStatus();
  };

  auto check_const_prop_lhs = [&](const Expr* lhs, const ScopeContext& ctx,
                                  uint32_t enclosing_ctor_cls_id, SourceLoc loc) -> Status {
    if (lhs == nullptr) {
      return OkStatus();
    }
    if (const auto* id = std::get_if<IdentExpr>(&lhs->node);
        id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      if (ctx.class_id != kInvalidSymbolId && !ctx.local_vars.contains(id->name)) {
        const ClassMemberResult mr = index.FindMember(ctx.class_id, id->name);
        if (mr.kind == ClassMemberResult::Kind::kField && mr.field != nullptr &&
            mr.field->is_const && mr.field->decl != nullptr) {
          const bool has_init = (mr.field->decl->init != nullptr);
          if (has_init) {
            return emit_error(
                sv::Format("cannot assign to global const class property '{}'", id->name), loc);
          }
          if (enclosing_ctor_cls_id != mr.owner_class_id) {
            return emit_error(
                sv::Format("cannot assign to instance const property '{}' outside class "
                           "constructor 'new'",
                           id->name),
                loc);
          }
        }
      }
      return OkStatus();
    }
    if (const auto* me = std::get_if<MemberExpr>(&lhs->node);
        me != nullptr && me->base != nullptr) {
      const bool via_this = std::holds_alternative<ThisExpr>(me->base->node);
      const ClassSymbol* base_cls = nullptr;
      if (via_this && ctx.class_id != kInvalidSymbolId) {
        base_cls = index.GetClass(ctx.class_id);
      } else {
        const ExprTypeResult bt = resolver.TypeOf(*me->base, ctx);
        base_cls = bt.class_sym;
      }
      if (base_cls != nullptr) {
        const ClassMemberResult mr = index.FindMember(base_cls->id, me->member);
        if (mr.kind == ClassMemberResult::Kind::kField && mr.field != nullptr &&
            mr.field->is_const && mr.field->decl != nullptr) {
          const bool has_init = (mr.field->decl->init != nullptr);
          if (has_init) {
            return emit_error(
                sv::Format("cannot assign to global const class property '{}'", me->member), loc);
          }
          if (!via_this || enclosing_ctor_cls_id != mr.owner_class_id) {
            return emit_error(
                sv::Format("cannot assign to instance const property '{}' outside class "
                           "constructor 'new'",
                           me->member),
                loc);
          }
        }
      }
    }
    return OkStatus();
  };

  auto walk_stmt = [&](const Stmt* s, const ScopeContext& ctx, uint32_t ctor_cls_id,
                       auto& self) -> Status {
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
              if (const NewExpr* ne = is_direct_ctor_new(lv.init.get()); ne != nullptr) {
                ExprTypeResult lt;
                const ResolvedType rt = resolver.ResolveDataType(lv.type, inner);
                if (rt.kind == BaseTypeKind::kNamed) {
                  lt.class_sym = index.FindClass(rt.type_name, inner);
                }
                const bool is_tp =
                    type_is_class_type_param(lv.type, inner, 0u, type_is_class_type_param);
                SV_RETURN_IF_ERROR(check_abstract_new(lt, is_tp, ne, inner, lv.loc));
              }
            }
            for (const StmtPtr& st : node.stmts) {
              SV_RETURN_IF_ERROR(self(st.get(), inner, ctor_cls_id, self));
            }
          } else if constexpr (std::is_same_v<T, AssignStmt>) {
            if (node.lhs != nullptr) {
              SV_RETURN_IF_ERROR(check_const_prop_lhs(node.lhs.get(), ctx, ctor_cls_id, s->loc));
              if (const NewExpr* ne = is_direct_ctor_new(node.rhs.get()); ne != nullptr) {
                const ExprTypeResult lt = resolver.TypeOf(*node.lhs, ctx);
                const bool is_tp = lhs_is_class_type_param(node.lhs.get(), ctx);
                SV_RETURN_IF_ERROR(check_abstract_new(lt, is_tp, ne, ctx, s->loc));
              }
            }
          } else if constexpr (std::is_same_v<T, IfStmt>) {
            SV_RETURN_IF_ERROR(self(node.then_branch.get(), ctx, ctor_cls_id, self));
            SV_RETURN_IF_ERROR(self(node.else_branch.get(), ctx, ctor_cls_id, self));
          } else if constexpr (std::is_same_v<T, CaseStmt>) {
            for (const CaseItem& ci : node.items) {
              SV_RETURN_IF_ERROR(self(ci.body.get(), ctx, ctor_cls_id, self));
            }
          } else if constexpr (std::is_same_v<T, ForStmt>) {
            ScopeContext inner = ctx;
            for (const VarDecl& iv : node.init_vars) {
              inner.local_vars.insert_or_assign(iv.name, &iv);
            }
            SV_RETURN_IF_ERROR(self(node.body.get(), inner, ctor_cls_id, self));
          } else if constexpr (std::is_same_v<T, ForeachStmt> || std::is_same_v<T, WhileStmt> ||
                               std::is_same_v<T, RepeatStmt> || std::is_same_v<T, ForeverStmt> ||
                               std::is_same_v<T, DelayStmt> || std::is_same_v<T, EventCtrlStmt> ||
                               std::is_same_v<T, WaitStmt> || std::is_same_v<T, CycleDelayStmt>) {
            SV_RETURN_IF_ERROR(self(node.body.get(), ctx, ctor_cls_id, self));
          } else if constexpr (std::is_same_v<T, ForkStmt>) {
            for (const StmtPtr& br : node.branches) {
              SV_RETURN_IF_ERROR(self(br.get(), ctx, ctor_cls_id, self));
            }
          } else if constexpr (std::is_same_v<T, ImmediateAssertStmt> ||
                               std::is_same_v<T, WaitOrderStmt> || std::is_same_v<T, ExpectStmt>) {
            SV_RETURN_IF_ERROR(self(node.pass_stmt.get(), ctx, ctor_cls_id, self));
            SV_RETURN_IF_ERROR(self(node.fail_stmt.get(), ctx, ctor_cls_id, self));
          }
          return OkStatus();
        },
        s->node);
  };

  auto walk_sub = [&](const SubprogramDecl& sub, const ScopeContext& ctx,
                      uint32_t owner_cls_id) -> Status {
    ScopeContext sctx = ctx;
    uint32_t eff_ctor_cls = kInvalidSymbolId;
    if (sub.name == "new" && owner_cls_id != kInvalidSymbolId) {
      eff_ctor_cls = owner_cls_id;
    } else if (const size_t sep = sub.name.rfind("::"); sep != std::string::npos) {
      std::string cls_n = sub.name.substr(0, sep);
      if (const size_t hp = cls_n.find('#'); hp != std::string::npos) {
        cls_n = cls_n.substr(0, hp);
      }
      if (const ClassSymbol* cs = index.FindClass(cls_n, ctx); cs != nullptr) {
        sctx = resolver.MakeClassScope(cs->id);
        if (sub.name.substr(sep + 2u) == "new") {
          eff_ctor_cls = cs->id;
        }
      }
    }
    sctx.subprogram_decl = &sub;
    for (const VarDecl& lv : sub.local_vars) {
      sctx.local_vars.insert_or_assign(lv.name, &lv);
      if (const NewExpr* ne = is_direct_ctor_new(lv.init.get()); ne != nullptr) {
        ExprTypeResult lt;
        const ResolvedType rt = resolver.ResolveDataType(lv.type, sctx);
        if (rt.kind == BaseTypeKind::kNamed) {
          lt.class_sym = index.FindClass(rt.type_name, sctx);
        }
        const bool is_tp = type_is_class_type_param(lv.type, sctx, 0u, type_is_class_type_param);
        SV_RETURN_IF_ERROR(check_abstract_new(lt, is_tp, ne, sctx, lv.loc));
      }
    }
    for (const StmtPtr& st : sub.body) {
      SV_RETURN_IF_ERROR(walk_stmt(st.get(), sctx, eff_ctor_cls, walk_stmt));
    }
    return OkStatus();
  };

  auto walk_cls = [&](const ClassDecl& cls, const ScopeContext& parent_ctx, auto& self) -> Status {
    ScopeContext cctx = parent_ctx;
    uint32_t cid = kInvalidSymbolId;
    if (const ClassSymbol* cs = index.FindClass(cls.name, parent_ctx); cs != nullptr) {
      cctx = resolver.MakeClassScope(cs->id);
      cid = cs->id;
    }
    for (const ClassDecl& nested : cls.nested_classes) {
      SV_RETURN_IF_ERROR(self(nested, cctx, self));
    }
    for (const SubprogramDecl& m : cls.methods) {
      SV_RETURN_IF_ERROR(walk_sub(m, cctx, cid));
    }
    return OkStatus();
  };

  auto walk_items = [&](const std::vector<ModuleItem>& items, const ScopeContext& ctx,
                        auto& self) -> Status {
    for (const ModuleItem& item : items) {
      Status st = std::visit(
          [&](const auto& node) -> Status {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, VarDecl>) {
              if (const NewExpr* ne = is_direct_ctor_new(node.init.get()); ne != nullptr) {
                ExprTypeResult lt;
                const ResolvedType rt = resolver.ResolveDataType(node.type, ctx);
                if (rt.kind == BaseTypeKind::kNamed) {
                  lt.class_sym = index.FindClass(rt.type_name, ctx);
                }
                const bool is_tp =
                    type_is_class_type_param(node.type, ctx, 0u, type_is_class_type_param);
                return check_abstract_new(lt, is_tp, ne, ctx, node.loc);
              }
            } else if constexpr (std::is_same_v<T, ClassDecl>) {
              return walk_cls(node, ctx, walk_cls);
            } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
              return walk_sub(node, ctx, kInvalidSymbolId);
            } else if constexpr (std::is_same_v<T, ProcessDecl>) {
              return walk_stmt(node.body.get(), ctx, kInvalidSymbolId, walk_stmt);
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

}  // namespace sv::sema::detail
