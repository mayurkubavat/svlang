// =============================================================================
// elab_conformance.cpp — IEEE 1800-2023 Semantic Conformance Checks
// =============================================================================

#include "elab_conformance.hpp"

#include <algorithm>
#include <charconv>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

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
        } else if constexpr (std::is_same_v<T, WaitOrderStmt>) {
          for (const ExprPtr& ev : node.events) {
            SV_RETURN_IF_ERROR(ValidateScopeExpr(ev.get(), true, ctx, shadowed, emit_error));
          }
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.pass_stmt.get(), ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.fail_stmt.get(), ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, TriggerStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.delay.get(), true, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.event_expr.get(), true, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.value.get(), true, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, ImmediateAssertStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.cond.get(), true, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.pass_stmt.get(), ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.fail_stmt.get(), ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, ExpectStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.pass_stmt.get(), ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.fail_stmt.get(), ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, CheckerInstStmt>) {
          for (const auto& [_, pe] : node.port_conns) {
            SV_RETURN_IF_ERROR(ValidateScopeExpr(pe.get(), true, ctx, shadowed, emit_error));
          }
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
        } else if constexpr (std::is_same_v<T, ImmediateAssertStmt> ||
                             std::is_same_v<T, WaitOrderStmt> || std::is_same_v<T, ExpectStmt>) {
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

}  // namespace

Status ValidateUnitConformanceSemantics(
    const CompilationUnit& unit, const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    const ElabScopeEnv& unit_scope, const EmitConformanceErrorFn& emit_error,
    const EmitConformanceCodedErrorFn& emit_coded) {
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
  SV_RETURN_IF_ERROR(ValidateImplicitStaticUnit(unit, emit_error));

  return OkStatus();
}

namespace {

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
    const std::unordered_map<std::string, const ElaboratedSignal*>& parent_sigs,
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
  if (const auto sit = parent_sigs.find(std::string(name)); sit != parent_sigs.end()) {
    return sit->second;
  }
  return nullptr;
}

std::optional<uint32_t> InferPortConnExprWidth(
    const Expr* e, const std::unordered_map<std::string, const ElaboratedSignal*>& parent_sigs,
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
    if (sl->kind == SliceKind::kIndexedPlus || sl->kind == SliceKind::kIndexedMinus) {
      if (sl->rhs != nullptr) {
        if (const auto* rlit = std::get_if<IntLiteralExpr>(&sl->rhs->node); rlit != nullptr) {
          const auto w = ParsePlainDecimalU32(rlit->raw);
          if (w.has_value() && *w > 0u) {
            return w;
          }
        }
      }
      return std::nullopt;
    }
    if (const auto* base_id = BareIdentOf(sl->base.get()); base_id != nullptr) {
      const ElaboratedSignal* bsig = LookupParentSignal(base_id->name, parent_sigs, gen_prefix);
      if (bsig != nullptr && IsCheckableIntegralSignal(*bsig) &&
          bsig->type.packed_elem_width == 0u && sl->lhs != nullptr && sl->rhs != nullptr) {
        const auto* llit = std::get_if<IntLiteralExpr>(&sl->lhs->node);
        const auto* rlit = std::get_if<IntLiteralExpr>(&sl->rhs->node);
        if (llit != nullptr && rlit != nullptr) {
          const auto hi = ParsePlainDecimalU32(llit->raw);
          const auto lo = ParsePlainDecimalU32(rlit->raw);
          if (hi.has_value() && lo.has_value()) {
            return (*hi >= *lo) ? (*hi - *lo + 1u) : (*lo - *hi + 1u);
          }
        }
      }
    }
    return std::nullopt;
  }
  if (const auto* ix = std::get_if<IndexExpr>(&e->node); ix != nullptr) {
    if (const auto* base_id = BareIdentOf(ix->base.get()); base_id != nullptr) {
      const ElaboratedSignal* bsig = LookupParentSignal(base_id->name, parent_sigs, gen_prefix);
      if (bsig != nullptr && IsCheckableIntegralSignal(*bsig) &&
          bsig->type.packed_elem_width == 0u) {
        return 1u;
      }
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
    const std::unordered_map<std::string, const ElaboratedSignal*>& parent_sigs,
    const EmitConformanceWarningFn& emit_warning,
    std::unordered_set<std::string>& reported_port_warns) {
  if (!emit_warning || child.inst_ast == nullptr || child.decl == nullptr ||
      child.decl->is_primitive || child.is_interface || child.is_checker ||
      child.array_elem_index.has_value()) {
    return;
  }
  std::unordered_map<std::string_view, const ElaboratedSignal*> child_ports;
  child_ports.reserve(child.ports.size());
  for (const ElaboratedSignal& p : child.ports) {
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
      if (pos_idx < child.ports.size()) {
        port = &child.ports[pos_idx];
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
  declared.reserve(inst.ports.size() + inst.signals.size() + inst.params.size() +
                   inst.enum_constants.size() + inst.children.size() + 16u);
  for (const ElaboratedSignal& p : inst.ports) {
    declared.insert(p.name);
  }
  for (const ElaboratedSignal& s : inst.signals) {
    declared.insert(s.name);
    if (const size_t dot = s.name.rfind('.'); dot != std::string::npos) {
      declared.insert(std::string_view(s.name).substr(dot + 1u));
    }
  }
  for (const auto& [k, _] : inst.params) {
    declared.insert(k);
  }
  for (const auto& [k, _] : inst.array_params) {
    declared.insert(k);
  }
  for (const auto& [k, _] : inst.aggregate_params) {
    declared.insert(k);
  }
  for (const auto& [k, _] : inst.enum_constants) {
    declared.insert(k);
  }
  for (const SubprogramDecl* sub : inst.subprograms) {
    if (sub != nullptr) {
      declared.insert(sub->name);
    }
  }
  for (const ClockingDecl* cb : inst.clockings) {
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
    if (gctx != nullptr) {
      const std::string key(name);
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

  for (size_t i = 0; i < inst.assigns.size(); ++i) {
    const ContinuousAssignDecl* ca = inst.assigns[i];
    if (ca == nullptr) {
      continue;
    }
    const GenerateContext* gctx =
        (i < inst.assign_gen_ctxs.size()) ? inst.assign_gen_ctxs[i].get() : nullptr;
    SV_RETURN_IF_ERROR(check_net_expr(ca->lhs.get(), gctx, ca->loc, check_net_expr));
  }
  for (const AliasDecl* al : inst.aliases) {
    if (al == nullptr) {
      continue;
    }
    for (const ExprPtr& net : al->nets) {
      SV_RETURN_IF_ERROR(check_net_expr(net.get(), nullptr, al->loc, check_net_expr));
    }
  }
  for (size_t i = 0; i < inst.gates.size(); ++i) {
    const GateInstDecl* g = inst.gates[i];
    if (g == nullptr) {
      continue;
    }
    const GenerateContext* gctx =
        (i < inst.gate_gen_ctxs.size()) ? inst.gate_gen_ctxs[i].get() : nullptr;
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

Status ValidateInstanceConformanceSemanticsRec(
    const ElaboratedInstance& inst, const EmitConformanceErrorFn& emit_error,
    const EmitConformanceWarningFn& emit_warning, std::string_view default_nettype,
    const EmitConformanceCodedErrorFn& emit_coded,
    std::unordered_set<const CanonicalInstanceBody*>& validated_bodies,
    std::unordered_set<std::string>& reported_port_warns) {
  const CanonicalInstanceBody* body_ptr = inst.canonical_body.get();
  const bool same_children =
      (body_ptr != nullptr && inst.children.size() == body_ptr->child_specs.size());

  std::unordered_map<std::string, const ElaboratedSignal*> parent_sigs;
  if (emit_warning && !inst.children.empty()) {
    parent_sigs.reserve(inst.ports.size() + inst.signals.size());
    for (const ElaboratedSignal& p : inst.ports) {
      parent_sigs.insert_or_assign(p.name, &p);
    }
    for (const ElaboratedSignal& s : inst.signals) {
      parent_sigs.insert_or_assign(s.name, &s);
    }
  }

  if (same_children && validated_bodies.contains(body_ptr)) {
    for (const ElaboratedInstance& child : inst.children) {
      if (emit_warning) {
        CheckChildPortWidthMismatches(inst, child, parent_sigs, emit_warning, reported_port_warns);
      }
      SV_RETURN_IF_ERROR(ValidateInstanceConformanceSemanticsRec(
          child, emit_error, emit_warning, default_nettype, emit_coded, validated_bodies,
          reported_port_warns));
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
  for (const ElaboratedInstance& child : inst.children) {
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
    if (emit_warning) {
      CheckChildPortWidthMismatches(inst, child, parent_sigs, emit_warning, reported_port_warns);
    }
    SV_RETURN_IF_ERROR(
        ValidateInstanceConformanceSemanticsRec(child, emit_error, emit_warning, default_nettype,
                                                emit_coded, validated_bodies, reported_port_warns));
  }

  // IEEE 1800-2023 §23.9: Warn when a procedural local variable shadows a module-level signal/port.
  if (emit_warning && !inst.processes.empty()) {
    std::unordered_set<std::string> mod_sig_names;
    mod_sig_names.reserve(inst.ports.size() + inst.signals.size());
    for (const ElaboratedSignal& p : inst.ports) {
      mod_sig_names.insert(p.name);
    }
    for (const ElaboratedSignal& s : inst.signals) {
      if (s.gen_ctx == nullptr) {
        mod_sig_names.insert(s.name);
      }
    }
    for (const ProcessDecl* proc : inst.processes) {
      if (proc != nullptr) {
        CheckShadowedStmtDecls(proc->body.get(), mod_sig_names, inst.module_name, emit_warning);
      }
    }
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
    for (const ContinuousAssignDecl* ca : inst.assigns) {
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
      for (const ProcessDecl* proc : inst.processes) {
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
  return ValidateInstanceConformanceSemanticsRec(inst, emit_error, emit_warning, default_nettype,
                                                 coded_fn, validated_bodies, reported_port_warns);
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
