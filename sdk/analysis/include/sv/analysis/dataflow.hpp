/// @file
/// @brief Intra-procedural CFG and CRTP lattice dataflow engine (`sv::analysis`).
///
/// Layer 1.5 (`sv::analysis`): depends strictly on `sv::base`, `sv::syntax`, and
/// `sv::sema`. Implements a reusable Template-Method forward lattice dataflow
/// walker (`ProceduralFlowWalker`) and a concrete definite-assignment analyzer
/// (`DefiniteAssignAnalyzer`) supporting:
///   - IEEE 1800-2023 §9.2.2.2   Inferred latch detection in `always_comb` (`ANL-LAT-001`)
///   - IEEE 1800-2023 §6.8       Uninitialized procedural local read detection (`ANL-DFW-001`)
///   - IEEE 1800-2023 §9.2.2.2.1 Implicit sensitivity set extraction with bounded pure
///                               module-local function inlining.

#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "sv/analysis/types.hpp"
#include "sv/base/error.hpp"
#include "sv/base/logic4.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/ast.hpp"

namespace sv::analysis {

/// Control-flow exit disposition produced when walking a procedural statement.
enum class FlowExit : uint8_t {
  kNormal = 0,
  kReturn = 1,
  kBreak = 2,
  kContinue = 3,
};

/// Template-Method (CRTP) forward lattice dataflow walker over IEEE 1800-2023
/// SystemVerilog procedural statements (`syntax::Stmt`).
///
/// Subclasses (`Derived`) supply the abstract domain `State`, a lattice meet
/// operator `State Join(const State& lhs, const State& rhs) const`, and any
/// statement/expression transfer hooks needed for their analysis.
template <typename Derived, typename State>
class ProceduralFlowWalker {
 public:
  /// Walks `stmt` starting from `state`, updating `state` in place with the
  /// post-statement lattice state and returning the control-flow disposition.
  FlowExit WalkStmt(const syntax::Stmt* stmt, State& state) {
    if (stmt == nullptr || Self().IsCancelled()) {
      return FlowExit::kNormal;
    }
    const SourceLoc loc = stmt->loc;
    return std::visit(
        [this, loc, &state](const auto& node) -> FlowExit {
          return this->WalkNode(node, loc, state);
        },
        stmt->node);
  }

 protected:
  /// Default-constructs the CRTP base walker (only callable by subclasses).
  ProceduralFlowWalker() = default;
  /// Non-virtual destructor (CRTP static dispatch only).
  ~ProceduralFlowWalker() = default;

  /// Returns a mutable reference to the concrete CRTP subclass.
  [[nodiscard]] Derived& Self() noexcept { return *static_cast<Derived*>(this); }
  /// Returns a const reference to the concrete CRTP subclass.
  [[nodiscard]] const Derived& Self() const noexcept { return *static_cast<const Derived*>(this); }

  /// Returns `true` if analysis has been cooperatively cancelled.
  [[nodiscard]] bool IsCancelled() const noexcept { return false; }

  /// Returns `true` if `stmt` covers all selector values (default checks for a `default` arm).
  /// @param stmt Case statement under inspection.
  [[nodiscard]] bool IsExhaustiveCase(const syntax::CaseStmt& stmt) const {
    for (const syntax::CaseItem& item : stmt.items) {
      if (item.is_default) {
        return true;
      }
    }
    return false;
  }

  /// Returns `true` if `for` loop is statically guaranteed to execute at least one iteration.
  [[nodiscard]] bool IsLoopGuaranteedNonEmpty(const syntax::ForStmt&) const { return false; }
  /// Returns `true` if `repeat` loop is statically guaranteed to execute at least one iteration.
  [[nodiscard]] bool IsLoopGuaranteedNonEmpty(const syntax::RepeatStmt&) const { return false; }
  /// Returns `true` if `foreach` loop is statically guaranteed to execute at least one iteration.
  [[nodiscard]] bool IsLoopGuaranteedNonEmpty(const syntax::ForeachStmt&) const { return false; }
  /// Maximum number of fixpoint iterations performed per loop construct.
  [[nodiscard]] uint32_t MaxLoopFixpointSteps() const noexcept { return 8u; }
  /// Equality predicate used to detect loop fixpoint convergence.
  [[nodiscard]] bool StatesEqual(const State& lhs, const State& rhs) const { return lhs == rhs; }

  /// Hook invoked upon entering a `begin ... end` block.
  void OnBlockEnter(const syntax::BlockStmt&, State&) {}
  /// Hook invoked upon exiting a `begin ... end` block.
  void OnBlockExit(const syntax::BlockStmt&, State&) {}
  /// Hook invoked upon entering a `fork ... join*` statement.
  void OnForkEnter(const syntax::ForkStmt&, State&) {}
  /// Hook invoked upon exiting a `fork ... join*` statement.
  void OnForkExit(const syntax::ForkStmt&, State&) {}
  /// Hook invoked upon entering a loop's lexical scope.
  void OnLoopScopeEnter(State&) {}
  /// Hook invoked upon exiting a loop's lexical scope.
  void OnLoopScopeExit(State&) {}
  /// Hook invoked upon entering a single `case` arm.
  void OnCaseArmEnter(const syntax::CaseStmt&, const syntax::CaseItem&, State&) {}
  /// Hook invoked upon exiting a single `case` arm.
  void OnCaseArmExit(const syntax::CaseStmt&, const syntax::CaseItem&, State&) {}
  /// Hook invoked for each procedural local variable declaration.
  void OnLocalVarDecl(const syntax::VarDecl&, State&) {}
  /// Hook invoked for each `foreach` loop index variable declaration.
  void OnForeachLoopVar(const std::string&, SourceLoc, State&) {}
  /// Hook invoked when an expression is read (e.g., branch condition, selector, return value).
  void OnExprRead(const syntax::Expr&, State&) {}
  /// Hook invoked for blocking/nonblocking/compound procedural assignments.
  void OnAssign(const syntax::AssignStmt&, SourceLoc, State&) {}
  /// Hook invoked for procedural `force` / `release` statements.
  void OnForceRelease(const syntax::ForceReleaseStmt&, SourceLoc, State&) {}
  /// Hook invoked for standalone expression / call statements.
  void OnExprStmt(const syntax::ExprStmt&, SourceLoc, State&) {}
  /// Hook invoked for `return` statements.
  void OnReturn(const syntax::ReturnStmt&, SourceLoc, State&) {}
  /// Hook invoked for `wait(...)` statements.
  void OnWait(const syntax::WaitStmt&, SourceLoc, State&) {}
  /// Hook invoked for `wait_order(...)` statements.
  void OnWaitOrder(const syntax::WaitOrderStmt&, SourceLoc, State&) {}
  /// Hook invoked for procedural `expect` statements.
  void OnExpect(const syntax::ExpectStmt&, SourceLoc, State&) {}
  /// Hook invoked for procedural checker instantiations.
  void OnCheckerInst(const syntax::CheckerInstStmt&, SourceLoc, State&) {}
  /// Hook invoked for `@(...)` event-control statements.
  void OnEventCtrl(const syntax::EventCtrlStmt&, SourceLoc, State&) {}
  /// Hook invoked for `#delay` statements.
  void OnDelay(const syntax::DelayStmt&, SourceLoc, State&) {}
  /// Hook invoked for `##N` cycle-delay statements.
  void OnCycleDelay(const syntax::CycleDelayStmt&, SourceLoc, State&) {}
  /// Hook invoked for `->` / `->>` event trigger statements.
  void OnTrigger(const syntax::TriggerStmt&, SourceLoc, State&) {}
  /// Hook invoked for immediate/deferred assertion statements.
  void OnImmediateAssert(const syntax::ImmediateAssertStmt&, SourceLoc, State&) {}
  /// Hook invoked for `disable` statements.
  void OnDisable(const syntax::DisableStmt&, SourceLoc, State&) {}

 private:
  FlowExit WalkNode(const syntax::EmptyStmt&, SourceLoc, State&) { return FlowExit::kNormal; }

  FlowExit WalkNode(const syntax::BlockStmt& block, SourceLoc, State& state) {
    Self().OnBlockEnter(block, state);
    for (const syntax::VarDecl& decl : block.local_vars) {
      if (Self().IsCancelled()) {
        break;
      }
      Self().OnLocalVarDecl(decl, state);
    }
    FlowExit result = FlowExit::kNormal;
    for (const syntax::StmtPtr& child : block.stmts) {
      if (Self().IsCancelled()) {
        break;
      }
      result = WalkStmt(child.get(), state);
      if (result != FlowExit::kNormal) {
        break;
      }
    }
    Self().OnBlockExit(block, state);
    return result;
  }

  FlowExit WalkNode(const syntax::ForkStmt& fork_stmt, SourceLoc, State& state) {
    Self().OnForkEnter(fork_stmt, state);
    for (const syntax::VarDecl& decl : fork_stmt.locals) {
      if (Self().IsCancelled()) {
        break;
      }
      Self().OnLocalVarDecl(decl, state);
    }
    if (!fork_stmt.branches.empty()) {
      const State entry = state;
      bool has_joined = false;
      State joined = entry;
      for (const syntax::StmtPtr& branch : fork_stmt.branches) {
        if (Self().IsCancelled()) {
          break;
        }
        State branch_state = entry;
        (void)WalkStmt(branch.get(), branch_state);
        if (!has_joined) {
          joined = std::move(branch_state);
          has_joined = true;
        } else {
          joined = Self().Join(joined, branch_state);
        }
      }
      if (has_joined) {
        if (fork_stmt.join_kind == syntax::ForkJoinKind::kJoin) {
          state = std::move(joined);
        } else {
          state = Self().Join(entry, joined);
        }
      }
    }
    Self().OnForkExit(fork_stmt, state);
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::AssignStmt& stmt, SourceLoc loc, State& state) {
    Self().OnAssign(stmt, loc, state);
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::ForceReleaseStmt& stmt, SourceLoc loc, State& state) {
    Self().OnForceRelease(stmt, loc, state);
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::ExprStmt& stmt, SourceLoc loc, State& state) {
    Self().OnExprStmt(stmt, loc, state);
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::IfStmt& stmt, SourceLoc, State& state) {
    if (stmt.cond != nullptr) {
      Self().OnExprRead(*stmt.cond, state);
    }
    State then_state = state;
    const FlowExit then_exit = stmt.then_branch != nullptr
                                   ? WalkStmt(stmt.then_branch.get(), then_state)
                                   : FlowExit::kNormal;
    State else_state = state;
    const FlowExit else_exit = stmt.else_branch != nullptr
                                   ? WalkStmt(stmt.else_branch.get(), else_state)
                                   : FlowExit::kNormal;

    if (then_exit == FlowExit::kReturn && else_exit != FlowExit::kReturn) {
      state = std::move(else_state);
      return else_exit;
    }
    if (else_exit == FlowExit::kReturn && then_exit != FlowExit::kReturn) {
      state = std::move(then_state);
      return then_exit;
    }
    state = Self().Join(then_state, else_state);
    if (then_exit == FlowExit::kReturn && else_exit == FlowExit::kReturn) {
      return FlowExit::kReturn;
    }
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::CaseStmt& stmt, SourceLoc, State& state) {
    if (stmt.selector != nullptr) {
      Self().OnExprRead(*stmt.selector, state);
    }
    for (const syntax::CaseItem& item : stmt.items) {
      for (const syntax::ExprPtr& pat : item.patterns) {
        if (pat != nullptr) {
          Self().OnExprRead(*pat, state);
        }
      }
    }
    if (stmt.items.empty()) {
      return FlowExit::kNormal;
    }

    const bool exhaustive = Self().IsExhaustiveCase(stmt);
    bool has_normal = false;
    State joined_normal = state;
    bool has_return = false;
    State joined_return = state;

    for (const syntax::CaseItem& item : stmt.items) {
      if (Self().IsCancelled()) {
        return FlowExit::kNormal;
      }
      State arm_state = state;
      Self().OnCaseArmEnter(stmt, item, arm_state);
      const FlowExit arm_exit =
          item.body != nullptr ? WalkStmt(item.body.get(), arm_state) : FlowExit::kNormal;
      Self().OnCaseArmExit(stmt, item, arm_state);

      if (arm_exit == FlowExit::kReturn) {
        if (!has_return) {
          joined_return = std::move(arm_state);
          has_return = true;
        } else {
          joined_return = Self().Join(joined_return, arm_state);
        }
      } else {
        if (!has_normal) {
          joined_normal = std::move(arm_state);
          has_normal = true;
        } else {
          joined_normal = Self().Join(joined_normal, arm_state);
        }
      }
    }

    if (!exhaustive) {
      if (!has_normal) {
        joined_normal = state;
        has_normal = true;
      } else {
        joined_normal = Self().Join(joined_normal, state);
      }
    }

    if (has_normal) {
      state = std::move(joined_normal);
      return FlowExit::kNormal;
    }
    if (has_return) {
      state = std::move(joined_return);
      return FlowExit::kReturn;
    }
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::ForStmt& stmt, SourceLoc, State& state) {
    Self().OnLoopScopeEnter(state);
    for (const syntax::VarDecl& decl : stmt.init_vars) {
      if (Self().IsCancelled()) {
        break;
      }
      Self().OnLocalVarDecl(decl, state);
    }
    for (const syntax::StmtPtr& init_s : stmt.init_stmts) {
      if (Self().IsCancelled()) {
        break;
      }
      (void)WalkStmt(init_s.get(), state);
    }
    if (stmt.cond != nullptr) {
      Self().OnExprRead(*stmt.cond, state);
    }

    auto run_iteration = [&](State& iter_state) {
      const FlowExit body_exit =
          stmt.body != nullptr ? WalkStmt(stmt.body.get(), iter_state) : FlowExit::kNormal;
      if (body_exit != FlowExit::kBreak && body_exit != FlowExit::kReturn) {
        for (const syntax::StmtPtr& step_s : stmt.step_stmts) {
          if (Self().IsCancelled()) {
            break;
          }
          (void)WalkStmt(step_s.get(), iter_state);
        }
        if (stmt.cond != nullptr) {
          Self().OnExprRead(*stmt.cond, iter_state);
        }
      }
    };

    const uint32_t max_steps = std::max<uint32_t>(1u, Self().MaxLoopFixpointSteps());
    if (Self().IsLoopGuaranteedNonEmpty(stmt)) {
      State iter1 = state;
      run_iteration(iter1);
      State acc = iter1;
      for (uint32_t step = 1u; step < max_steps && !Self().IsCancelled(); ++step) {
        State next_iter = acc;
        run_iteration(next_iter);
        State merged = Self().Join(iter1, next_iter);
        if (Self().StatesEqual(merged, acc)) {
          break;
        }
        acc = std::move(merged);
      }
      state = std::move(acc);
    } else {
      const State entry = state;
      State acc = entry;
      for (uint32_t step = 0u; step < max_steps && !Self().IsCancelled(); ++step) {
        State next_iter = acc;
        run_iteration(next_iter);
        State merged = Self().Join(entry, next_iter);
        if (Self().StatesEqual(merged, acc)) {
          break;
        }
        acc = std::move(merged);
      }
      state = std::move(acc);
    }

    Self().OnLoopScopeExit(state);
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::ForeachStmt& stmt, SourceLoc loc, State& state) {
    Self().OnLoopScopeEnter(state);
    for (const std::string& var_name : stmt.loop_vars) {
      if (!var_name.empty()) {
        Self().OnForeachLoopVar(var_name, loc, state);
      }
    }

    const uint32_t max_steps = std::max<uint32_t>(1u, Self().MaxLoopFixpointSteps());
    if (Self().IsLoopGuaranteedNonEmpty(stmt)) {
      State iter1 = state;
      if (stmt.body != nullptr) {
        (void)WalkStmt(stmt.body.get(), iter1);
      }
      State acc = iter1;
      for (uint32_t step = 1u; step < max_steps && !Self().IsCancelled(); ++step) {
        State next_iter = acc;
        if (stmt.body != nullptr) {
          (void)WalkStmt(stmt.body.get(), next_iter);
        }
        State merged = Self().Join(iter1, next_iter);
        if (Self().StatesEqual(merged, acc)) {
          break;
        }
        acc = std::move(merged);
      }
      state = std::move(acc);
    } else {
      const State entry = state;
      State acc = entry;
      for (uint32_t step = 0u; step < max_steps && !Self().IsCancelled(); ++step) {
        State next_iter = acc;
        if (stmt.body != nullptr) {
          (void)WalkStmt(stmt.body.get(), next_iter);
        }
        State merged = Self().Join(entry, next_iter);
        if (Self().StatesEqual(merged, acc)) {
          break;
        }
        acc = std::move(merged);
      }
      state = std::move(acc);
    }

    Self().OnLoopScopeExit(state);
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::WhileStmt& stmt, SourceLoc, State& state) {
    const uint32_t max_steps = std::max<uint32_t>(1u, Self().MaxLoopFixpointSteps());
    if (stmt.is_do_while) {
      State iter1 = state;
      const FlowExit first_exit =
          stmt.body != nullptr ? WalkStmt(stmt.body.get(), iter1) : FlowExit::kNormal;
      if (first_exit != FlowExit::kBreak && first_exit != FlowExit::kReturn &&
          stmt.cond != nullptr) {
        Self().OnExprRead(*stmt.cond, iter1);
      }
      State acc = iter1;
      for (uint32_t step = 1u; step < max_steps && !Self().IsCancelled(); ++step) {
        State next_iter = acc;
        const FlowExit body_exit =
            stmt.body != nullptr ? WalkStmt(stmt.body.get(), next_iter) : FlowExit::kNormal;
        if (body_exit != FlowExit::kBreak && body_exit != FlowExit::kReturn &&
            stmt.cond != nullptr) {
          Self().OnExprRead(*stmt.cond, next_iter);
        }
        State merged = Self().Join(iter1, next_iter);
        if (Self().StatesEqual(merged, acc)) {
          break;
        }
        acc = std::move(merged);
      }
      state = std::move(acc);
      return FlowExit::kNormal;
    }

    if (stmt.cond != nullptr) {
      Self().OnExprRead(*stmt.cond, state);
    }
    const State entry = state;
    State acc = entry;
    for (uint32_t step = 0u; step < max_steps && !Self().IsCancelled(); ++step) {
      State next_iter = acc;
      const FlowExit body_exit =
          stmt.body != nullptr ? WalkStmt(stmt.body.get(), next_iter) : FlowExit::kNormal;
      if (body_exit != FlowExit::kBreak && body_exit != FlowExit::kReturn && stmt.cond != nullptr) {
        Self().OnExprRead(*stmt.cond, next_iter);
      }
      State merged = Self().Join(entry, next_iter);
      if (Self().StatesEqual(merged, acc)) {
        break;
      }
      acc = std::move(merged);
    }
    state = std::move(acc);
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::RepeatStmt& stmt, SourceLoc, State& state) {
    if (stmt.count != nullptr) {
      Self().OnExprRead(*stmt.count, state);
    }
    const uint32_t max_steps = std::max<uint32_t>(1u, Self().MaxLoopFixpointSteps());
    if (Self().IsLoopGuaranteedNonEmpty(stmt)) {
      State iter1 = state;
      if (stmt.body != nullptr) {
        (void)WalkStmt(stmt.body.get(), iter1);
      }
      State acc = iter1;
      for (uint32_t step = 1u; step < max_steps && !Self().IsCancelled(); ++step) {
        State next_iter = acc;
        if (stmt.body != nullptr) {
          (void)WalkStmt(stmt.body.get(), next_iter);
        }
        State merged = Self().Join(iter1, next_iter);
        if (Self().StatesEqual(merged, acc)) {
          break;
        }
        acc = std::move(merged);
      }
      state = std::move(acc);
    } else {
      const State entry = state;
      State acc = entry;
      for (uint32_t step = 0u; step < max_steps && !Self().IsCancelled(); ++step) {
        State next_iter = acc;
        if (stmt.body != nullptr) {
          (void)WalkStmt(stmt.body.get(), next_iter);
        }
        State merged = Self().Join(entry, next_iter);
        if (Self().StatesEqual(merged, acc)) {
          break;
        }
        acc = std::move(merged);
      }
      state = std::move(acc);
    }
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::ForeverStmt& stmt, SourceLoc, State& state) {
    if (stmt.body != nullptr) {
      State iter1 = state;
      (void)WalkStmt(stmt.body.get(), iter1);
      State iter2 = iter1;
      (void)WalkStmt(stmt.body.get(), iter2);
      state = Self().Join(iter1, iter2);
    }
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::DelayStmt& stmt, SourceLoc loc, State& state) {
    Self().OnDelay(stmt, loc, state);
    if (stmt.body != nullptr) {
      return WalkStmt(stmt.body.get(), state);
    }
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::EventCtrlStmt& stmt, SourceLoc loc, State& state) {
    Self().OnEventCtrl(stmt, loc, state);
    if (stmt.body != nullptr) {
      return WalkStmt(stmt.body.get(), state);
    }
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::WaitStmt& stmt, SourceLoc loc, State& state) {
    Self().OnWait(stmt, loc, state);
    if (stmt.body != nullptr) {
      return WalkStmt(stmt.body.get(), state);
    }
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::WaitOrderStmt& stmt, SourceLoc loc, State& state) {
    Self().OnWaitOrder(stmt, loc, state);
    if (stmt.pass_stmt != nullptr || stmt.fail_stmt != nullptr) {
      State pass_state = state;
      if (stmt.pass_stmt != nullptr) {
        (void)WalkStmt(stmt.pass_stmt.get(), pass_state);
      }
      State fail_state = state;
      if (stmt.fail_stmt != nullptr) {
        (void)WalkStmt(stmt.fail_stmt.get(), fail_state);
      }
      state = Self().Join(pass_state, fail_state);
    }
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::ExpectStmt& stmt, SourceLoc loc, State& state) {
    Self().OnExpect(stmt, loc, state);
    if (stmt.pass_stmt != nullptr || stmt.fail_stmt != nullptr) {
      State pass_state = state;
      if (stmt.pass_stmt != nullptr) {
        (void)WalkStmt(stmt.pass_stmt.get(), pass_state);
      }
      State fail_state = state;
      if (stmt.fail_stmt != nullptr) {
        (void)WalkStmt(stmt.fail_stmt.get(), fail_state);
      }
      state = Self().Join(pass_state, fail_state);
    }
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::CheckerInstStmt& stmt, SourceLoc loc, State& state) {
    Self().OnCheckerInst(stmt, loc, state);
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::DisableStmt& stmt, SourceLoc loc, State& state) {
    Self().OnDisable(stmt, loc, state);
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::TriggerStmt& stmt, SourceLoc loc, State& state) {
    Self().OnTrigger(stmt, loc, state);
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::CycleDelayStmt& stmt, SourceLoc loc, State& state) {
    Self().OnCycleDelay(stmt, loc, state);
    if (stmt.body != nullptr) {
      return WalkStmt(stmt.body.get(), state);
    }
    return FlowExit::kNormal;
  }

  FlowExit WalkNode(const syntax::ReturnStmt& stmt, SourceLoc loc, State& state) {
    if (stmt.value != nullptr) {
      Self().OnExprRead(*stmt.value, state);
    }
    Self().OnReturn(stmt, loc, state);
    return FlowExit::kReturn;
  }

  FlowExit WalkNode(const syntax::BreakStmt&, SourceLoc, State&) { return FlowExit::kBreak; }

  FlowExit WalkNode(const syntax::ContinueStmt&, SourceLoc, State&) { return FlowExit::kContinue; }

  FlowExit WalkNode(const syntax::ImmediateAssertStmt& stmt, SourceLoc loc, State& state) {
    Self().OnImmediateAssert(stmt, loc, state);
    if (stmt.pass_stmt != nullptr || stmt.fail_stmt != nullptr) {
      State pass_state = state;
      if (stmt.pass_stmt != nullptr) {
        (void)WalkStmt(stmt.pass_stmt.get(), pass_state);
      }
      State fail_state = state;
      if (stmt.fail_stmt != nullptr) {
        (void)WalkStmt(stmt.fail_stmt.get(), fail_state);
      }
      state = Self().Join(pass_state, fail_state);
    }
    return FlowExit::kNormal;
  }
};

/// Abstract lattice state for definite-assignment, inferred-latch, and implicit
/// sensitivity analysis.
struct AssignState {
  std::unordered_set<std::string> must_assigned;  ///< Variables definitely written on all paths.
  std::unordered_set<std::string> may_assigned;   ///< Variables written on at least one path.
  std::unordered_set<std::string>
      read_before_write;  ///< Variables read before definite assignment.

  /// Component-wise lattice state equality check for loop fixpoint convergence.
  [[nodiscard]] bool operator==(const AssignState& rhs) const {
    return must_assigned == rhs.must_assigned && may_assigned == rhs.may_assigned &&
           read_before_write == rhs.read_before_write;
  }
};

/// Post-analysis summary for a single procedural block in an elaborated instance.
struct ProcedureFlowSummary {
  uint32_t process_index = 0u;                               ///< 0-based process index in instance.
  syntax::ProcessKind kind = syntax::ProcessKind::kInitial;  ///< Procedural block kind.
  std::vector<std::string> sensitivity_reads;  ///< Extracted implicit sensitivity inputs.
  std::vector<std::string> definite_writes;    ///< Signals written along every path.
  std::vector<std::string> partial_writes;     ///< Signals written on some (not all) paths.
};

/// Aggregate intra-procedural dataflow summary for all processes of an instance.
struct InstanceDataflowSummary {
  std::string instance_path;                     ///< Hierarchical instance path.
  std::vector<ProcedureFlowSummary> procedures;  ///< Per-process summaries in source order.
};

/// Concrete forward lattice dataflow analyzer implementing IEEE 1800-2023
/// §9.2.2.2 latch detection, §6.8 uninitialized local read detection, and
/// §9.2.2.2.1 implicit sensitivity extraction with bounded pure function inlining.
class DefiniteAssignAnalyzer : public ProceduralFlowWalker<DefiniteAssignAnalyzer, AssignState> {
 public:
  /// Maximum recursive call depth when inlining pure module-local functions.
  static constexpr uint32_t kMaxFunctionInlineDepth = 16u;

  /// Constructs an analyzer bound to elaborated instance `inst`.
  /// @param inst Borrowed elaborated module instance (must outlive analyzer).
  /// @param opts Analysis configuration and cancellation token.
  /// @param findings Output vector receiving emitted `ANL-LAT-001` / `ANL-DFW-001` findings.
  DefiniteAssignAnalyzer(const sema::ElaboratedInstance& inst, const AnalysisOptions& opts,
                         std::vector<AnalysisFinding>& findings);

  /// Runs definite-assignment, latch, and sensitivity analysis on `proc`.
  /// @param process_index 0-based process index within `inst`.
  /// @param proc Procedural block AST node to analyze.
  /// @param gen_ctx Optional enclosing generate-block context.
  /// @return Per-procedure summary of sensitivity reads and definite/partial writes.
  [[nodiscard]] ProcedureFlowSummary AnalyzeProcess(uint32_t process_index,
                                                    const syntax::ProcessDecl& proc,
                                                    const sema::GenerateContext* gen_ctx = nullptr);

  /// Lattice meet operator at control-flow merge points:
  ///   - `must_assigned`     = intersection(lhs, rhs)
  ///   - `may_assigned`      = union(lhs, rhs)
  ///   - `read_before_write` = union(lhs, rhs)
  /// @param lhs First branch post-state.
  /// @param rhs Second branch post-state.
  /// @return Joined lattice state.
  [[nodiscard]] AssignState Join(const AssignState& lhs, const AssignState& rhs) const;

  /// Returns `true` if analysis has been cancelled via `AnalysisOptions`.
  [[nodiscard]] bool IsCancelled() const noexcept;
  /// Returns `true` if `stmt` exhaustively covers its enum/2-state/default domain.
  [[nodiscard]] bool IsExhaustiveCase(const syntax::CaseStmt& stmt) const;
  /// Returns `true` if `for` loop executes at least once based on constant bounds.
  [[nodiscard]] bool IsLoopGuaranteedNonEmpty(const syntax::ForStmt& stmt) const;
  /// Returns `true` if `repeat` loop count evaluates to a positive constant.
  [[nodiscard]] bool IsLoopGuaranteedNonEmpty(const syntax::RepeatStmt& stmt) const;
  /// Returns `true` if `foreach` target array has a non-empty constant dimension.
  [[nodiscard]] bool IsLoopGuaranteedNonEmpty(const syntax::ForeachStmt& stmt) const;
  /// Returns configured maximum loop fixpoint iteration count.
  [[nodiscard]] uint32_t MaxLoopFixpointSteps() const noexcept;

  /// Pushes a lexical scope upon entering `block`.
  void OnBlockEnter(const syntax::BlockStmt& block, AssignState& state);
  /// Pops the lexical scope upon exiting `block`.
  void OnBlockExit(const syntax::BlockStmt& block, AssignState& state);
  /// Pushes a lexical scope upon entering `fork_stmt`.
  void OnForkEnter(const syntax::ForkStmt& fork_stmt, AssignState& state);
  /// Pops the lexical scope upon exiting `fork_stmt`.
  void OnForkExit(const syntax::ForkStmt& fork_stmt, AssignState& state);
  /// Pushes a lexical scope for loop-local variables.
  void OnLoopScopeEnter(AssignState& state);
  /// Pops the loop-local lexical scope.
  void OnLoopScopeExit(AssignState& state);
  /// Hook on entering a `case` arm.
  void OnCaseArmEnter(const syntax::CaseStmt& stmt, const syntax::CaseItem& item,
                      AssignState& state);
  /// Hook on exiting a `case` arm.
  void OnCaseArmExit(const syntax::CaseStmt& stmt, const syntax::CaseItem& item,
                     AssignState& state);
  /// Registers procedural local variable `decl` and processes its initializer if present.
  void OnLocalVarDecl(const syntax::VarDecl& decl, AssignState& state);
  /// Registers `foreach` index variable `name` as definitely initialized.
  void OnForeachLoopVar(const std::string& name, SourceLoc loc, AssignState& state);
  /// Walks `expr` recording read-before-write references and sensitivity inputs.
  void OnExprRead(const syntax::Expr& expr, AssignState& state);
  /// Processes RHS reads, LHS index reads, and LHS target writes for `stmt`.
  void OnAssign(const syntax::AssignStmt& stmt, SourceLoc loc, AssignState& state);
  /// Processes procedural `force`/`release` expression reads and target writes.
  void OnForceRelease(const syntax::ForceReleaseStmt& stmt, SourceLoc loc, AssignState& state);
  /// Processes expression statements including bounded pure local function inlining.
  void OnExprStmt(const syntax::ExprStmt& stmt, SourceLoc loc, AssignState& state);
  /// Records return-path lattice state for `return` statements.
  void OnReturn(const syntax::ReturnStmt& stmt, SourceLoc loc, AssignState& state);
  /// Processes `wait` condition expression reads.
  void OnWait(const syntax::WaitStmt& stmt, SourceLoc loc, AssignState& state);
  /// Processes `wait_order` event arguments.
  void OnWaitOrder(const syntax::WaitOrderStmt& stmt, SourceLoc loc, AssignState& state);
  /// Processes `@(...)` event control expression reads.
  void OnEventCtrl(const syntax::EventCtrlStmt& stmt, SourceLoc loc, AssignState& state);
  /// Processes `#delay` expression reads.
  void OnDelay(const syntax::DelayStmt& stmt, SourceLoc loc, AssignState& state);
  /// Processes `##N` cycle-delay expression reads.
  void OnCycleDelay(const syntax::CycleDelayStmt& stmt, SourceLoc loc, AssignState& state);
  /// Processes `->` event trigger target reads.
  void OnTrigger(const syntax::TriggerStmt& stmt, SourceLoc loc, AssignState& state);
  /// Processes immediate assertion condition expression reads.
  void OnImmediateAssert(const syntax::ImmediateAssertStmt& stmt, SourceLoc loc,
                         AssignState& state);

 private:
  struct LocalVarEntry {
    uint32_t id = 0u;
    std::string name;
    std::string state_key;
    const syntax::DataType* ast_type = nullptr;
    SourceLoc decl_loc = SourceLoc::Unknown();
  };

  struct LocalScope {
    std::unordered_map<std::string, LocalVarEntry> vars;
  };

  void PushScope();
  void PopScope();
  LocalVarEntry& DeclareLocal(const std::string& name, const syntax::DataType* ast_type,
                              SourceLoc loc);
  [[nodiscard]] const LocalVarEntry* LookupLocal(std::string_view name) const;
  [[nodiscard]] bool IsModuleSignal(std::string_view name) const;
  [[nodiscard]] bool IsCompileTimeConstant(std::string_view name) const;

  void RecordRead(const std::string& name, SourceLoc loc, AssignState& state);
  void CollectLValueIndexReads(const syntax::Expr& lhs, AssignState& state);
  void MarkLValueWritten(const syntax::Expr& lhs, SourceLoc loc, AssignState& state);
  void RecordTargetWrite(const std::string& name, SourceLoc loc, AssignState& state);
  void InlineSubprogramCall(const syntax::SubprogramDecl& sub, AssignState& caller_state);

  [[nodiscard]] std::optional<Logic4> EvalConstExpr(
      const syntax::Expr& expr,
      const std::unordered_map<std::string, Logic4>* extra_consts = nullptr) const;
  [[nodiscard]] bool ResolveEnumMembers(
      const syntax::Expr& selector, std::vector<std::pair<std::string, Logic4>>& out_members) const;
  [[nodiscard]] std::optional<uint32_t> ResolveTwoStateScalarWidth(
      const syntax::Expr& selector) const;

  const sema::ElaboratedInstance& inst_;
  const AnalysisOptions& opts_;
  std::vector<AnalysisFinding>& findings_;
  const sema::GenerateContext* active_gen_ctx_ = nullptr;

  std::unordered_map<std::string, const sema::ElaboratedSignal*> module_signals_;
  std::unordered_map<std::string, const syntax::SubprogramDecl*> subprograms_;

  std::vector<LocalScope> scopes_;
  std::unordered_set<uint32_t> reported_uninit_locals_;
  std::unordered_map<std::string, SourceLoc> first_write_locs_;
  std::vector<AssignState> return_states_;
  std::unordered_set<const syntax::SubprogramDecl*> active_calls_;
  uint32_t next_local_id_ = 0u;
  uint32_t call_depth_ = 0u;
};

/// Runs intra-procedural CFG and lattice dataflow analysis across all processes
/// in `inst`, emitting `ANL-LAT-001` and `ANL-DFW-001` findings into `findings`.
[[nodiscard]] InstanceDataflowSummary AnalyzeInstanceDataflow(
    const sema::ElaboratedInstance& inst, const AnalysisOptions& opts,
    std::vector<AnalysisFinding>& findings);

}  // namespace sv::analysis
