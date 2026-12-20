/// @file
/// @brief Concrete intra-procedural CRTP lattice dataflow analyzer (`DefiniteAssignAnalyzer`).
///
/// Invariant: bounded pure function inlining (`kMaxFunctionInlineDepth`) and loop fixpoint
/// iteration guarantee termination.

// =============================================================================
// sv/analysis/dataflow.cpp — Intra-Procedural CFG & Lattice Dataflow Engine
// =============================================================================

#include "sv/analysis/dataflow.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace sv::analysis {
namespace {

constexpr uint32_t kDefaultMaxLoopFixpointSteps = 8u;
constexpr uint32_t kMaxTwoStateExhaustiveWidth = 6u;

[[nodiscard]] bool IsCompileTimeQuerySystemFunc(std::string_view name) noexcept {
  return name == "$bits" || name == "$typename" || name == "$left" || name == "$right" ||
         name == "$low" || name == "$high" || name == "$increment" || name == "$size" ||
         name == "$dimensions" || name == "$unpacked_dimensions";
}

[[nodiscard]] std::optional<int64_t> Logic4ToSignedI64(const Logic4& value) noexcept {
  const std::optional<uint64_t> uval = value.ToU64();
  if (!uval.has_value()) {
    return std::nullopt;
  }
  uint64_t raw = *uval;
  const uint32_t width = value.Width();
  if (value.IsSigned() && width > 0u && width < 64u) {
    const uint64_t sign_bit = uint64_t{1} << (width - 1u);
    if ((raw & sign_bit) != 0u) {
      raw |= (~uint64_t{0}) << width;
    }
  }
  return static_cast<int64_t>(raw);
}

[[nodiscard]] bool PatternMatchesLogic4(const Logic4& pattern, const Logic4& value,
                                        syntax::CaseKind kind) noexcept {
  const uint32_t width = std::max(pattern.Width(), value.Width());
  for (uint32_t bit = 0u; bit < width; ++bit) {
    const Bit4 pb = bit < pattern.Width() ? pattern.Bit(bit) : Bit4::kZero;
    const Bit4 vb = bit < value.Width() ? value.Bit(bit) : Bit4::kZero;
    if (kind == syntax::CaseKind::kCasez) {
      if (pb == Bit4::kZ || vb == Bit4::kZ) {
        continue;
      }
    } else if (kind == syntax::CaseKind::kCasex) {
      if (pb == Bit4::kZ || pb == Bit4::kX || vb == Bit4::kZ || vb == Bit4::kX) {
        continue;
      }
    }
    if (pb != vb) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] const syntax::SubprogramArg* MatchFormalArg(const syntax::SubprogramDecl& sub,
                                                          const syntax::CallExpr& call,
                                                          size_t arg_index) {
  if (arg_index < call.arg_names.size() && !call.arg_names[arg_index].empty()) {
    const std::string& target_name = call.arg_names[arg_index];
    for (const syntax::SubprogramArg& formal : sub.args) {
      if (formal.name == target_name) {
        return &formal;
      }
    }
    return nullptr;
  }
  if (arg_index < sub.args.size()) {
    return &sub.args[arg_index];
  }
  return nullptr;
}

}  // namespace

DefiniteAssignAnalyzer::DefiniteAssignAnalyzer(const sema::ElaboratedInstance& inst,
                                               const AnalysisOptions& opts,
                                               std::vector<AnalysisFinding>& findings)
    : inst_(inst), opts_(opts), findings_(findings) {
  module_signals_.reserve(inst_.ports.size() + inst_.signals.size());
  for (const sema::ElaboratedSignal& port : inst_.ports) {
    module_signals_.try_emplace(port.name, &port);
  }
  for (const sema::ElaboratedSignal& sig : inst_.signals) {
    module_signals_.try_emplace(sig.name, &sig);
  }
  subprograms_.reserve(inst_.subprograms.size());
  for (const syntax::SubprogramDecl* sub : inst_.subprograms) {
    if (sub != nullptr) {
      subprograms_.try_emplace(sub->name, sub);
    }
  }
}

ProcedureFlowSummary DefiniteAssignAnalyzer::AnalyzeProcess(uint32_t process_index,
                                                            const syntax::ProcessDecl& proc,
                                                            const sema::GenerateContext* gen_ctx) {
  active_gen_ctx_ = gen_ctx;
  scopes_.clear();
  reported_uninit_locals_.clear();
  first_write_locs_.clear();
  return_states_.clear();
  active_calls_.clear();
  next_local_id_ = 0u;
  call_depth_ = 0u;

  AssignState state;
  const FlowExit exit_kind = WalkStmt(proc.body.get(), state);

  if (!return_states_.empty()) {
    if (exit_kind == FlowExit::kReturn) {
      AssignState merged = return_states_.front();
      for (size_t i = 1u; i < return_states_.size(); ++i) {
        merged = Join(merged, return_states_[i]);
      }
      state = std::move(merged);
    } else {
      for (const AssignState& ret_state : return_states_) {
        for (const std::string& sym : ret_state.read_before_write) {
          state.read_before_write.insert(sym);
        }
        for (const std::string& sym : ret_state.may_assigned) {
          state.may_assigned.insert(sym);
        }
      }
    }
  }

  ProcedureFlowSummary summary;
  summary.process_index = process_index;
  summary.kind = proc.kind;

  for (const std::string& sym : state.read_before_write) {
    if (IsModuleSignal(sym)) {
      summary.sensitivity_reads.push_back(sym);
    }
  }
  for (const std::string& sym : state.must_assigned) {
    if (IsModuleSignal(sym)) {
      summary.definite_writes.push_back(sym);
    }
  }
  for (const std::string& sym : state.may_assigned) {
    if (IsModuleSignal(sym) && !state.must_assigned.contains(sym)) {
      summary.partial_writes.push_back(sym);
    }
  }

  std::ranges::sort(summary.sensitivity_reads);
  std::ranges::sort(summary.definite_writes);
  std::ranges::sort(summary.partial_writes);

  if (proc.kind == syntax::ProcessKind::kAlwaysComb) {
    for (const std::string& sym : summary.partial_writes) {
      SourceLoc finding_loc = proc.loc;
      if (const auto loc_it = first_write_locs_.find(sym);
          loc_it != first_write_locs_.end() && loc_it->second.IsKnown()) {
        finding_loc = loc_it->second;
      }
      findings_.push_back(AnalysisFinding{
          .code = "ANL-LAT-001",
          .severity = DiagnosticSeverity::kWarning,
          .clause = "IEEE 1800-2023 §9.2.2.2",
          .instance_path = inst_.full_path,
          .symbol_name = sym,
          .message = "inferred latch for '" + sym +
                     "' in always_comb: assigned on some but not all control-flow paths",
          .loc = finding_loc,
      });
    }
  }

  active_gen_ctx_ = nullptr;
  return summary;
}

AssignState DefiniteAssignAnalyzer::Join(const AssignState& lhs, const AssignState& rhs) const {
  AssignState joined;

  // Must-assigned = set intersection (definitely written on all incoming paths).
  const auto& smaller_must =
      lhs.must_assigned.size() <= rhs.must_assigned.size() ? lhs.must_assigned : rhs.must_assigned;
  const auto& larger_must =
      lhs.must_assigned.size() <= rhs.must_assigned.size() ? rhs.must_assigned : lhs.must_assigned;
  joined.must_assigned.reserve(smaller_must.size());
  for (const std::string& sym : smaller_must) {
    if (larger_must.contains(sym)) {
      joined.must_assigned.insert(sym);
    }
  }

  // May-assigned = set union (written on at least one incoming path).
  joined.may_assigned.reserve(lhs.may_assigned.size() + rhs.may_assigned.size());
  joined.may_assigned.insert(lhs.may_assigned.begin(), lhs.may_assigned.end());
  joined.may_assigned.insert(rhs.may_assigned.begin(), rhs.may_assigned.end());

  // Read-before-write = set union (read before overwrite on at least one incoming path).
  joined.read_before_write.reserve(lhs.read_before_write.size() + rhs.read_before_write.size());
  joined.read_before_write.insert(lhs.read_before_write.begin(), lhs.read_before_write.end());
  joined.read_before_write.insert(rhs.read_before_write.begin(), rhs.read_before_write.end());

  return joined;
}

bool DefiniteAssignAnalyzer::IsCancelled() const noexcept {
  return opts_.cancel != nullptr && opts_.cancel->IsCancelled();
}

uint32_t DefiniteAssignAnalyzer::MaxLoopFixpointSteps() const noexcept {
  return std::min(opts_.max_loop_steps, kDefaultMaxLoopFixpointSteps);
}

bool DefiniteAssignAnalyzer::IsExhaustiveCase(const syntax::CaseStmt& stmt) const {
  for (const syntax::CaseItem& item : stmt.items) {
    if (item.is_default) {
      return true;
    }
  }
  if (stmt.selector == nullptr) {
    return false;
  }

  // 1. Check complete enum member coverage for enum-typed selectors.
  std::vector<std::pair<std::string, Logic4>> enum_members;
  if (ResolveEnumMembers(*stmt.selector, enum_members) && !enum_members.empty()) {
    std::vector<bool> covered(enum_members.size(), false);
    for (const syntax::CaseItem& item : stmt.items) {
      for (const syntax::ExprPtr& pat : item.patterns) {
        if (pat == nullptr) {
          continue;
        }
        if (const auto* ident = std::get_if<syntax::IdentExpr>(&pat->node);
            ident != nullptr && ident->package_scope.empty() && ident->scope_chain.empty()) {
          for (size_t i = 0u; i < enum_members.size(); ++i) {
            if (enum_members[i].first == ident->name) {
              covered[i] = true;
            }
          }
        }
        if (stmt.kind == syntax::CaseKind::kCaseInside) {
          if (const auto* inside = std::get_if<syntax::InsideExpr>(&pat->node)) {
            for (const syntax::InsideRange& range : inside->ranges) {
              if (range.low == nullptr) {
                continue;
              }
              const std::optional<Logic4> lo_val = EvalConstExpr(*range.low);
              if (!lo_val.has_value() || !lo_val->IsKnown()) {
                continue;
              }
              if (range.high != nullptr) {
                const std::optional<Logic4> hi_val = EvalConstExpr(*range.high);
                const std::optional<int64_t> lo_i = Logic4ToSignedI64(*lo_val);
                const std::optional<int64_t> hi_i =
                    hi_val.has_value() ? Logic4ToSignedI64(*hi_val) : std::nullopt;
                if (lo_i.has_value() && hi_i.has_value()) {
                  for (size_t i = 0u; i < enum_members.size(); ++i) {
                    const std::optional<int64_t> mv = Logic4ToSignedI64(enum_members[i].second);
                    if (mv.has_value() && *mv >= *lo_i && *mv <= *hi_i) {
                      covered[i] = true;
                    }
                  }
                }
              } else {
                for (size_t i = 0u; i < enum_members.size(); ++i) {
                  if (PatternMatchesLogic4(*lo_val, enum_members[i].second,
                                           syntax::CaseKind::kCasez)) {
                    covered[i] = true;
                  }
                }
              }
            }
            continue;
          }
        }
        const std::optional<Logic4> pat_val = EvalConstExpr(*pat);
        if (pat_val.has_value()) {
          for (size_t i = 0u; i < enum_members.size(); ++i) {
            if (PatternMatchesLogic4(*pat_val, enum_members[i].second, stmt.kind)) {
              covered[i] = true;
            }
          }
        }
      }
    }
    return std::ranges::all_of(covered, [](bool v) { return v; });
  }

  // 2. Check full 2-state scalar coverage for small 2-state selectors (e.g. `bit [1:0]`).
  if (!opts_.Has(kFourStateCaseCoverage)) {
    const std::optional<uint32_t> two_state_width = ResolveTwoStateScalarWidth(*stmt.selector);
    if (two_state_width.has_value() && *two_state_width >= 1u &&
        *two_state_width <= kMaxTwoStateExhaustiveWidth) {
      const size_t total_values = size_t{1} << *two_state_width;
      std::vector<bool> covered(total_values, false);
      for (const syntax::CaseItem& item : stmt.items) {
        for (const syntax::ExprPtr& pat : item.patterns) {
          if (pat == nullptr) {
            continue;
          }
          const std::optional<Logic4> pat_val = EvalConstExpr(*pat);
          if (!pat_val.has_value()) {
            continue;
          }
          for (size_t val = 0u; val < total_values; ++val) {
            const Logic4 candidate = Logic4::FromU64(*two_state_width, val, false);
            if (PatternMatchesLogic4(*pat_val, candidate, stmt.kind)) {
              covered[val] = true;
            }
          }
        }
      }
      return std::ranges::all_of(covered, [](bool v) { return v; });
    }
  }

  return false;
}

bool DefiniteAssignAnalyzer::IsLoopGuaranteedNonEmpty(const syntax::ForStmt& stmt) const {
  if (stmt.cond == nullptr) {
    return false;
  }
  std::unordered_map<std::string, Logic4> init_consts;
  for (const syntax::VarDecl& decl : stmt.init_vars) {
    if (decl.init != nullptr) {
      if (std::optional<Logic4> val = EvalConstExpr(*decl.init, &init_consts); val.has_value()) {
        init_consts.insert_or_assign(decl.name, std::move(*val));
      }
    }
  }
  for (const syntax::StmtPtr& init_s : stmt.init_stmts) {
    if (init_s == nullptr) {
      continue;
    }
    if (const auto* assign = std::get_if<syntax::AssignStmt>(&init_s->node);
        assign != nullptr && !assign->compound_op.has_value() && assign->lhs != nullptr &&
        assign->rhs != nullptr) {
      if (const auto* ident = std::get_if<syntax::IdentExpr>(&assign->lhs->node);
          ident != nullptr && ident->package_scope.empty() && ident->scope_chain.empty()) {
        if (std::optional<Logic4> val = EvalConstExpr(*assign->rhs, &init_consts);
            val.has_value()) {
          init_consts.insert_or_assign(ident->name, std::move(*val));
        }
      }
    }
  }
  const std::optional<Logic4> cond_val = EvalConstExpr(*stmt.cond, &init_consts);
  return cond_val.has_value() && cond_val->IsKnown() && cond_val->IsTrue();
}

bool DefiniteAssignAnalyzer::IsLoopGuaranteedNonEmpty(const syntax::RepeatStmt& stmt) const {
  if (stmt.count == nullptr) {
    return false;
  }
  const std::optional<Logic4> count_val = EvalConstExpr(*stmt.count);
  if (!count_val.has_value() || !count_val->IsKnown()) {
    return false;
  }
  const std::optional<int64_t> signed_count = Logic4ToSignedI64(*count_val);
  return signed_count.has_value() && *signed_count > 0;
}

bool DefiniteAssignAnalyzer::IsLoopGuaranteedNonEmpty(const syntax::ForeachStmt& stmt) const {
  if (stmt.array_expr == nullptr) {
    return false;
  }
  const auto* ident = std::get_if<syntax::IdentExpr>(&stmt.array_expr->node);
  if (ident == nullptr || !ident->package_scope.empty() || !ident->scope_chain.empty()) {
    return false;
  }
  if (const auto it = module_signals_.find(ident->name); it != module_signals_.end()) {
    const sema::ElaboratedSignal* sig = it->second;
    if (!sig->unpacked_dims.empty()) {
      const sema::ResolvedUnpackedDim& first = sig->unpacked_dims.front();
      return (first.kind == syntax::RangeDim::Kind::kRange ||
              first.kind == syntax::RangeDim::Kind::kSize) &&
             first.count > 0u;
    }
    return sig->type.width > 0u;
  }
  return false;
}

void DefiniteAssignAnalyzer::OnBlockEnter(const syntax::BlockStmt&, AssignState&) {
  PushScope();
}

void DefiniteAssignAnalyzer::OnBlockExit(const syntax::BlockStmt&, AssignState&) {
  PopScope();
}

void DefiniteAssignAnalyzer::OnForkEnter(const syntax::ForkStmt&, AssignState&) {
  PushScope();
}

void DefiniteAssignAnalyzer::OnForkExit(const syntax::ForkStmt&, AssignState&) {
  PopScope();
}

void DefiniteAssignAnalyzer::OnLoopScopeEnter(AssignState&) {
  PushScope();
}

void DefiniteAssignAnalyzer::OnLoopScopeExit(AssignState&) {
  PopScope();
}

void DefiniteAssignAnalyzer::OnCaseArmEnter(const syntax::CaseStmt& stmt,
                                            const syntax::CaseItem& item, AssignState& state) {
  if (stmt.kind != syntax::CaseKind::kCaseMatches) {
    return;
  }
  PushScope();
  for (const syntax::ExprPtr& pat : item.patterns) {
    if (pat == nullptr) {
      continue;
    }
    if (const auto* matches = std::get_if<syntax::MatchesExpr>(&pat->node)) {
      if (!matches->bind_var.empty()) {
        const LocalVarEntry& entry =
            DeclareLocal(std::string(std::string_view(matches->bind_var)), nullptr, pat->loc);
        state.must_assigned.insert(entry.state_key);
        state.may_assigned.insert(entry.state_key);
      }
      for (const std::string& extra : matches->extra_bind_vars) {
        if (!extra.empty()) {
          const LocalVarEntry& entry = DeclareLocal(extra, nullptr, pat->loc);
          state.must_assigned.insert(entry.state_key);
          state.may_assigned.insert(entry.state_key);
        }
      }
    }
  }
}

void DefiniteAssignAnalyzer::OnCaseArmExit(const syntax::CaseStmt& stmt, const syntax::CaseItem&,
                                           AssignState&) {
  if (stmt.kind == syntax::CaseKind::kCaseMatches) {
    PopScope();
  }
}

void DefiniteAssignAnalyzer::OnLocalVarDecl(const syntax::VarDecl& decl, AssignState& state) {
  // Evaluate initializer before registering the variable in case the initializer
  // references an outer-scope variable of the same name.
  if (decl.init != nullptr) {
    OnExprRead(*decl.init, state);
  }
  const LocalVarEntry& entry = DeclareLocal(decl.name, &decl.type, decl.loc);
  if (decl.init != nullptr) {
    state.must_assigned.insert(entry.state_key);
    state.may_assigned.insert(entry.state_key);
  }
}

void DefiniteAssignAnalyzer::OnForeachLoopVar(const std::string& name, SourceLoc loc,
                                              AssignState& state) {
  const LocalVarEntry& entry = DeclareLocal(name, nullptr, loc);
  state.must_assigned.insert(entry.state_key);
  state.may_assigned.insert(entry.state_key);
}

void DefiniteAssignAnalyzer::OnExprRead(const syntax::Expr& expr, AssignState& state) {
  if (IsCancelled()) {
    return;
  }
  const SourceLoc loc = expr.loc;
  std::visit(
      [this, loc, &state](const auto& node) {
        using NodeT = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<NodeT, syntax::IntLiteralExpr> ||
                      std::is_same_v<NodeT, syntax::RealLiteralExpr> ||
                      std::is_same_v<NodeT, syntax::TimeLiteralExpr> ||
                      std::is_same_v<NodeT, syntax::StringLiteralExpr> ||
                      std::is_same_v<NodeT, syntax::DollarExpr> ||
                      std::is_same_v<NodeT, syntax::NullExpr> ||
                      std::is_same_v<NodeT, syntax::ThisExpr> ||
                      std::is_same_v<NodeT, syntax::SuperExpr> ||
                      std::is_same_v<NodeT, syntax::TypeArgExpr>) {
          return;
        } else if constexpr (std::is_same_v<NodeT, syntax::IdentExpr>) {
          if (!node.package_scope.empty() || !node.scope_chain.empty()) {
            return;
          }
          RecordRead(node.name, loc, state);
        } else if constexpr (std::is_same_v<NodeT, syntax::MemberExpr>) {
          if (node.base != nullptr) {
            OnExprRead(*node.base, state);
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::IndexExpr>) {
          if (node.base != nullptr) {
            OnExprRead(*node.base, state);
          }
          if (node.index != nullptr) {
            OnExprRead(*node.index, state);
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::SliceExpr>) {
          if (node.base != nullptr) {
            OnExprRead(*node.base, state);
          }
          if (node.lhs != nullptr) {
            OnExprRead(*node.lhs, state);
          }
          if (node.rhs != nullptr) {
            OnExprRead(*node.rhs, state);
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::ConcatExpr>) {
          for (const syntax::ExprPtr& elem : node.elements) {
            if (elem != nullptr) {
              OnExprRead(*elem, state);
            }
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::ReplicateExpr>) {
          if (node.count != nullptr) {
            OnExprRead(*node.count, state);
          }
          for (const syntax::ExprPtr& elem : node.elements) {
            if (elem != nullptr) {
              OnExprRead(*elem, state);
            }
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::AssignPatternExpr>) {
          if (node.size_expr != nullptr) {
            OnExprRead(*node.size_expr, state);
          }
          for (const syntax::PatternItem& item : node.items) {
            if (item.value != nullptr) {
              OnExprRead(*item.value, state);
            }
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::UnaryExpr>) {
          if (node.operand != nullptr) {
            OnExprRead(*node.operand, state);
            if (node.op == syntax::UnaryOp::kPreInc || node.op == syntax::UnaryOp::kPreDec ||
                node.op == syntax::UnaryOp::kPostInc || node.op == syntax::UnaryOp::kPostDec) {
              MarkLValueWritten(*node.operand, loc, state);
            }
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::BinaryExpr>) {
          if (node.lhs != nullptr) {
            OnExprRead(*node.lhs, state);
          }
          if (node.rhs != nullptr) {
            OnExprRead(*node.rhs, state);
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::TernaryExpr>) {
          if (node.cond != nullptr) {
            OnExprRead(*node.cond, state);
          }
          if (node.then_expr != nullptr) {
            OnExprRead(*node.then_expr, state);
          }
          if (node.else_expr != nullptr) {
            OnExprRead(*node.else_expr, state);
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::InsideExpr>) {
          if (node.value != nullptr) {
            OnExprRead(*node.value, state);
          }
          for (const syntax::InsideRange& range : node.ranges) {
            if (range.low != nullptr) {
              OnExprRead(*range.low, state);
            }
            if (range.high != nullptr) {
              OnExprRead(*range.high, state);
            }
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::CallExpr>) {
          const syntax::IdentExpr* ident_callee =
              node.callee != nullptr ? std::get_if<syntax::IdentExpr>(&node.callee->node) : nullptr;
          if (ident_callee != nullptr && !ident_callee->name.empty() &&
              ident_callee->name[0] == '$') {
            if (IsCompileTimeQuerySystemFunc(ident_callee->name)) {
              return;
            }
            for (const syntax::ExprPtr& arg : node.args) {
              if (arg != nullptr) {
                OnExprRead(*arg, state);
              }
            }
            if (node.clocking_arg != nullptr) {
              for (const syntax::EventTerm& term : node.clocking_arg->terms) {
                if (term.expr != nullptr) {
                  OnExprRead(*term.expr, state);
                }
              }
            }
            return;
          }

          const syntax::SubprogramDecl* local_sub = nullptr;
          if (ident_callee != nullptr && ident_callee->package_scope.empty() &&
              ident_callee->scope_chain.empty()) {
            if (const auto sub_it = subprograms_.find(ident_callee->name);
                sub_it != subprograms_.end()) {
              local_sub = sub_it->second;
            }
          } else if (node.callee != nullptr) {
            OnExprRead(*node.callee, state);
          }

          std::vector<const syntax::Expr*> output_arg_targets;
          for (size_t i = 0u; i < node.args.size(); ++i) {
            const syntax::Expr* arg = node.args[i].get();
            if (arg == nullptr) {
              continue;
            }
            const syntax::SubprogramArg* formal =
                local_sub != nullptr ? MatchFormalArg(*local_sub, node, i) : nullptr;
            if (formal != nullptr && formal->dir == syntax::PortDir::kOutput) {
              CollectLValueIndexReads(*arg, state);
              output_arg_targets.push_back(arg);
            } else {
              OnExprRead(*arg, state);
              if (formal != nullptr &&
                  (formal->dir == syntax::PortDir::kInout ||
                   (formal->dir == syntax::PortDir::kRef && !formal->is_const))) {
                output_arg_targets.push_back(arg);
              }
            }
          }

          if (local_sub != nullptr) {
            InlineSubprogramCall(*local_sub, state);
          }

          for (const syntax::Expr* target : output_arg_targets) {
            MarkLValueWritten(*target, loc, state);
          }

          if (node.has_array_with && node.array_with_expr != nullptr) {
            PushScope();
            const std::string iter_name = node.array_with_iter.empty()
                                              ? std::string("item")
                                              : std::string(std::string_view(node.array_with_iter));
            const LocalVarEntry& iter_entry = DeclareLocal(iter_name, nullptr, loc);
            state.must_assigned.insert(iter_entry.state_key);
            state.may_assigned.insert(iter_entry.state_key);
            OnExprRead(*node.array_with_expr, state);
            PopScope();
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::CastExpr>) {
          if (node.width_expr != nullptr) {
            OnExprRead(*node.width_expr, state);
          }
          if (node.operand != nullptr) {
            OnExprRead(*node.operand, state);
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::NewExpr>) {
          if (node.array_size != nullptr) {
            OnExprRead(*node.array_size, state);
          }
          for (const syntax::ExprPtr& arg : node.args) {
            if (arg != nullptr) {
              OnExprRead(*arg, state);
            }
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::TaggedExpr>) {
          if (node.value != nullptr) {
            OnExprRead(*node.value, state);
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::MatchesExpr>) {
          if (node.expr != nullptr) {
            OnExprRead(*node.expr, state);
          }
          if (node.literal_pat != nullptr) {
            OnExprRead(*node.literal_pat, state);
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::StreamExpr>) {
          if (node.slice_expr != nullptr) {
            OnExprRead(*node.slice_expr, state);
          }
          for (const syntax::ExprPtr& elem : node.elements) {
            if (elem != nullptr) {
              OnExprRead(*elem, state);
            }
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::AssignExpr>) {
          if (node.rhs != nullptr) {
            OnExprRead(*node.rhs, state);
          }
          if (node.lhs != nullptr) {
            if (node.compound_op.has_value()) {
              OnExprRead(*node.lhs, state);
            } else {
              CollectLValueIndexReads(*node.lhs, state);
            }
            MarkLValueWritten(*node.lhs, loc, state);
          }
        }
      },
      expr.node);
}

void DefiniteAssignAnalyzer::OnAssign(const syntax::AssignStmt& stmt, SourceLoc loc,
                                      AssignState& state) {
  if (stmt.intra_delay != nullptr) {
    OnExprRead(*stmt.intra_delay, state);
  }
  if (stmt.intra_cycle_delay != nullptr) {
    OnExprRead(*stmt.intra_cycle_delay, state);
  }
  if (stmt.intra_ev.has_value()) {
    for (const syntax::EventTerm& term : stmt.intra_ev->terms) {
      if (term.expr != nullptr) {
        OnExprRead(*term.expr, state);
      }
    }
  }

  // Evaluate RHS before marking LHS written so self-reads (e.g. `x = x + 1`)
  // are accurately recorded in `read_before_write`.
  if (stmt.rhs != nullptr) {
    OnExprRead(*stmt.rhs, state);
  }
  if (stmt.lhs != nullptr) {
    if (stmt.compound_op.has_value()) {
      OnExprRead(*stmt.lhs, state);
    } else {
      CollectLValueIndexReads(*stmt.lhs, state);
    }
    MarkLValueWritten(*stmt.lhs, loc, state);
  }
}

void DefiniteAssignAnalyzer::OnForceRelease(const syntax::ForceReleaseStmt& stmt, SourceLoc loc,
                                            AssignState& state) {
  if (stmt.rhs != nullptr) {
    OnExprRead(*stmt.rhs, state);
  }
  if (stmt.lhs != nullptr && (stmt.kind == syntax::ForceReleaseStmt::Kind::kForce ||
                              stmt.kind == syntax::ForceReleaseStmt::Kind::kAssign)) {
    CollectLValueIndexReads(*stmt.lhs, state);
    MarkLValueWritten(*stmt.lhs, loc, state);
  }
}

void DefiniteAssignAnalyzer::OnExprStmt(const syntax::ExprStmt& stmt, SourceLoc,
                                        AssignState& state) {
  if (stmt.expr != nullptr) {
    OnExprRead(*stmt.expr, state);
  }
}

void DefiniteAssignAnalyzer::OnReturn(const syntax::ReturnStmt&, SourceLoc, AssignState& state) {
  return_states_.push_back(state);
}

void DefiniteAssignAnalyzer::OnWait(const syntax::WaitStmt& stmt, SourceLoc, AssignState& state) {
  if (stmt.cond != nullptr) {
    OnExprRead(*stmt.cond, state);
  }
}

void DefiniteAssignAnalyzer::OnWaitOrder(const syntax::WaitOrderStmt& stmt, SourceLoc,
                                         AssignState& state) {
  for (const syntax::ExprPtr& ev : stmt.events) {
    if (ev != nullptr) {
      OnExprRead(*ev, state);
    }
  }
}

void DefiniteAssignAnalyzer::OnEventCtrl(const syntax::EventCtrlStmt& stmt, SourceLoc,
                                         AssignState& state) {
  if (!stmt.control.is_star) {
    for (const syntax::EventTerm& term : stmt.control.terms) {
      if (term.expr != nullptr) {
        OnExprRead(*term.expr, state);
      }
    }
  }
}

void DefiniteAssignAnalyzer::OnDelay(const syntax::DelayStmt& stmt, SourceLoc, AssignState& state) {
  if (stmt.delay != nullptr) {
    OnExprRead(*stmt.delay, state);
  }
}

void DefiniteAssignAnalyzer::OnCycleDelay(const syntax::CycleDelayStmt& stmt, SourceLoc,
                                          AssignState& state) {
  if (stmt.cycles != nullptr) {
    OnExprRead(*stmt.cycles, state);
  }
}

void DefiniteAssignAnalyzer::OnTrigger(const syntax::TriggerStmt& stmt, SourceLoc,
                                       AssignState& state) {
  if (stmt.delay != nullptr) {
    OnExprRead(*stmt.delay, state);
  }
  if (stmt.event_expr != nullptr) {
    OnExprRead(*stmt.event_expr, state);
  }
}

void DefiniteAssignAnalyzer::OnImmediateAssert(const syntax::ImmediateAssertStmt& stmt, SourceLoc,
                                               AssignState& state) {
  if (stmt.cond != nullptr) {
    OnExprRead(*stmt.cond, state);
  }
}

void DefiniteAssignAnalyzer::PushScope() {
  scopes_.emplace_back();
}

void DefiniteAssignAnalyzer::PopScope() {
  if (!scopes_.empty()) {
    scopes_.pop_back();
  }
}

DefiniteAssignAnalyzer::LocalVarEntry& DefiniteAssignAnalyzer::DeclareLocal(
    const std::string& name, const syntax::DataType* ast_type, SourceLoc loc) {
  if (scopes_.empty()) {
    PushScope();
  }
  const uint32_t id = next_local_id_++;
  LocalVarEntry entry{
      .id = id,
      .name = name,
      .state_key = "@local#" + std::to_string(id) + ":" + name,
      .ast_type = ast_type,
      .decl_loc = loc,
  };
  auto [it, _] = scopes_.back().vars.insert_or_assign(name, std::move(entry));
  return it->second;
}

const DefiniteAssignAnalyzer::LocalVarEntry* DefiniteAssignAnalyzer::LookupLocal(
    std::string_view name) const {
  const std::string key(name);
  for (const LocalScope& scope : std::views::reverse(scopes_)) {
    if (const auto found = scope.vars.find(key); found != scope.vars.end()) {
      return &found->second;
    }
  }
  return nullptr;
}

bool DefiniteAssignAnalyzer::IsModuleSignal(std::string_view name) const {
  return module_signals_.contains(std::string(name));
}

bool DefiniteAssignAnalyzer::IsCompileTimeConstant(std::string_view name) const {
  const std::string key(name);
  if (active_gen_ctx_ != nullptr) {
    if (active_gen_ctx_->params.contains(key) || active_gen_ctx_->array_params.contains(key)) {
      return true;
    }
  }
  return inst_.params.contains(key) || inst_.array_params.contains(key) ||
         inst_.enum_constants.contains(key);
}

void DefiniteAssignAnalyzer::RecordRead(const std::string& name, SourceLoc loc,
                                        AssignState& state) {
  if (const LocalVarEntry* local = LookupLocal(name); local != nullptr) {
    if (call_depth_ == 0u && !state.must_assigned.contains(local->state_key)) {
      if (reported_uninit_locals_.insert(local->id).second) {
        findings_.push_back(AnalysisFinding{
            .code = "ANL-DFW-001",
            .severity = DiagnosticSeverity::kWarning,
            .clause = "IEEE 1800-2023 §6.8",
            .instance_path = inst_.full_path,
            .symbol_name = local->name,
            .message =
                "procedural local variable '" + local->name + "' read before definite assignment",
            .loc = loc.IsKnown() ? loc : local->decl_loc,
        });
      }
    }
    return;
  }

  if (IsCompileTimeConstant(name)) {
    return;
  }

  if (IsModuleSignal(name) && !state.must_assigned.contains(name)) {
    state.read_before_write.insert(name);
  }
}

void DefiniteAssignAnalyzer::CollectLValueIndexReads(const syntax::Expr& lhs, AssignState& state) {
  std::visit(
      [this, &state](const auto& node) {
        using NodeT = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<NodeT, syntax::IndexExpr>) {
          if (node.index != nullptr) {
            OnExprRead(*node.index, state);
          }
          if (node.base != nullptr) {
            CollectLValueIndexReads(*node.base, state);
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::SliceExpr>) {
          if (node.lhs != nullptr) {
            OnExprRead(*node.lhs, state);
          }
          if (node.rhs != nullptr) {
            OnExprRead(*node.rhs, state);
          }
          if (node.base != nullptr) {
            CollectLValueIndexReads(*node.base, state);
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::MemberExpr>) {
          if (node.base != nullptr) {
            CollectLValueIndexReads(*node.base, state);
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::ConcatExpr>) {
          for (const syntax::ExprPtr& elem : node.elements) {
            if (elem != nullptr) {
              CollectLValueIndexReads(*elem, state);
            }
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::StreamExpr>) {
          if (node.slice_expr != nullptr) {
            OnExprRead(*node.slice_expr, state);
          }
          for (const syntax::ExprPtr& elem : node.elements) {
            if (elem != nullptr) {
              CollectLValueIndexReads(*elem, state);
            }
          }
        }
      },
      lhs.node);
}

void DefiniteAssignAnalyzer::MarkLValueWritten(const syntax::Expr& lhs, SourceLoc loc,
                                               AssignState& state) {
  const SourceLoc effective_loc = loc.IsKnown() ? loc : lhs.loc;
  std::visit(
      [this, effective_loc, &state](const auto& node) {
        using NodeT = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<NodeT, syntax::IdentExpr>) {
          if (!node.package_scope.empty() || !node.scope_chain.empty()) {
            return;
          }
          RecordTargetWrite(node.name, effective_loc, state);
        } else if constexpr (std::is_same_v<NodeT, syntax::IndexExpr> ||
                             std::is_same_v<NodeT, syntax::SliceExpr> ||
                             std::is_same_v<NodeT, syntax::MemberExpr>) {
          if (node.base != nullptr) {
            MarkLValueWritten(*node.base, effective_loc, state);
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::ConcatExpr> ||
                             std::is_same_v<NodeT, syntax::StreamExpr>) {
          for (const syntax::ExprPtr& elem : node.elements) {
            if (elem != nullptr) {
              MarkLValueWritten(*elem, effective_loc, state);
            }
          }
        }
      },
      lhs.node);
}

void DefiniteAssignAnalyzer::RecordTargetWrite(const std::string& name, SourceLoc loc,
                                               AssignState& state) {
  if (const LocalVarEntry* local = LookupLocal(name); local != nullptr) {
    state.must_assigned.insert(local->state_key);
    state.may_assigned.insert(local->state_key);
    return;
  }

  if (IsModuleSignal(name)) {
    state.must_assigned.insert(name);
    state.may_assigned.insert(name);
    if (loc.IsKnown()) {
      first_write_locs_.try_emplace(name, loc);
    }
  }
}

void DefiniteAssignAnalyzer::InlineSubprogramCall(const syntax::SubprogramDecl& sub,
                                                  AssignState& caller_state) {
  if (sub.is_task || sub.body.empty() || call_depth_ >= kMaxFunctionInlineDepth ||
      active_calls_.contains(&sub) || IsCancelled()) {
    return;
  }

  active_calls_.insert(&sub);
  ++call_depth_;

  // Isolate function lexical scope and return states from the calling procedure.
  std::vector<LocalScope> saved_scopes = std::move(scopes_);
  std::vector<AssignState> saved_returns = std::move(return_states_);
  scopes_.clear();
  return_states_.clear();

  // Propagate caller's already-written module-level variables so reads of
  // overwritten module signals inside the callee are not falsely added to the
  // implicit sensitivity set.
  AssignState func_state;
  for (const std::string& sym : caller_state.must_assigned) {
    if (IsModuleSignal(sym)) {
      func_state.must_assigned.insert(sym);
    }
  }

  PushScope();
  for (const syntax::SubprogramArg& arg : sub.args) {
    if (arg.default_value != nullptr) {
      OnExprRead(*arg.default_value, func_state);
    }
    const LocalVarEntry& entry = DeclareLocal(arg.name, &arg.type, arg.loc);
    if (arg.dir != syntax::PortDir::kOutput) {
      func_state.must_assigned.insert(entry.state_key);
      func_state.may_assigned.insert(entry.state_key);
    }
  }
  if (sub.return_type.kind != syntax::BaseTypeKind::kVoid) {
    (void)DeclareLocal(sub.name, &sub.return_type, sub.loc);
  }
  for (const syntax::VarDecl& local_var : sub.local_vars) {
    OnLocalVarDecl(local_var, func_state);
  }

  for (const syntax::StmtPtr& stmt : sub.body) {
    if (IsCancelled()) {
      break;
    }
    const FlowExit fc = WalkStmt(stmt.get(), func_state);
    if (fc != FlowExit::kNormal) {
      break;
    }
  }
  PopScope();

  // Merge all module-level reads discovered along normal and early-return paths.
  for (const std::string& sym : func_state.read_before_write) {
    if (IsModuleSignal(sym)) {
      caller_state.read_before_write.insert(sym);
    }
  }
  for (const AssignState& ret_state : return_states_) {
    for (const std::string& sym : ret_state.read_before_write) {
      if (IsModuleSignal(sym)) {
        caller_state.read_before_write.insert(sym);
      }
    }
  }

  scopes_ = std::move(saved_scopes);
  return_states_ = std::move(saved_returns);
  --call_depth_;
  active_calls_.erase(&sub);
}

std::optional<Logic4> DefiniteAssignAnalyzer::EvalConstExpr(
    const syntax::Expr& expr, const std::unordered_map<std::string, Logic4>* extra_consts) const {
  return std::visit(
      [this, extra_consts](const auto& node) -> std::optional<Logic4> {
        using NodeT = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<NodeT, syntax::IntLiteralExpr>) {
          return Logic4::ParseSvLiteral(node.raw);
        } else if constexpr (std::is_same_v<NodeT, syntax::IdentExpr>) {
          if (!node.package_scope.empty() || !node.scope_chain.empty()) {
            return std::nullopt;
          }
          if (extra_consts != nullptr) {
            if (const auto it = extra_consts->find(node.name); it != extra_consts->end()) {
              return it->second;
            }
          }
          if (active_gen_ctx_ != nullptr) {
            if (const auto it = active_gen_ctx_->params.find(node.name);
                it != active_gen_ctx_->params.end()) {
              if (const auto* l4 = std::get_if<Logic4>(&it->second)) {
                return *l4;
              }
            }
          }
          if (const auto it = inst_.enum_constants.find(node.name);
              it != inst_.enum_constants.end()) {
            return it->second;
          }
          if (const auto it = inst_.params.find(node.name); it != inst_.params.end()) {
            if (const auto* l4 = std::get_if<Logic4>(&it->second)) {
              return *l4;
            }
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<NodeT, syntax::UnaryExpr>) {
          if (node.operand == nullptr) {
            return std::nullopt;
          }
          std::optional<Logic4> val = EvalConstExpr(*node.operand, extra_consts);
          if (!val.has_value()) {
            return std::nullopt;
          }
          switch (node.op) {
            case syntax::UnaryOp::kPlus:
              return val;
            case syntax::UnaryOp::kMinus:
              return Logic4::Zero(val->Width(), val->IsSigned()).Sub(*val);
            case syntax::UnaryOp::kBitNot:
              return val->BitNot();
            case syntax::UnaryOp::kLogNot:
              if (!val->IsKnown()) {
                return std::nullopt;
              }
              return Logic4::FromU64(1u, val->IsTrue() ? 0u : 1u, false);
            default:
              return std::nullopt;
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::BinaryExpr>) {
          if (node.lhs == nullptr || node.rhs == nullptr) {
            return std::nullopt;
          }
          const std::optional<Logic4> lhs = EvalConstExpr(*node.lhs, extra_consts);
          const std::optional<Logic4> rhs = EvalConstExpr(*node.rhs, extra_consts);
          if (!lhs.has_value() || !rhs.has_value() || !lhs->IsKnown() || !rhs->IsKnown()) {
            return std::nullopt;
          }
          const uint32_t w = std::max(lhs->Width(), rhs->Width());
          const bool both_signed = lhs->IsSigned() && rhs->IsSigned();
          const Logic4 l = lhs->Resize(w, both_signed);
          const Logic4 r = rhs->Resize(w, both_signed);
          switch (node.op) {
            case syntax::BinaryOp::kAdd:
              return l.Add(r);
            case syntax::BinaryOp::kSub:
              return l.Sub(r);
            case syntax::BinaryOp::kBitAnd:
              return l.BitAnd(r);
            case syntax::BinaryOp::kBitOr:
              return l.BitOr(r);
            case syntax::BinaryOp::kBitXor:
              return l.BitXor(r);
            case syntax::BinaryOp::kShl:
            case syntax::BinaryOp::kAShl: {
              const std::optional<uint64_t> sh = rhs->ToU64();
              if (!sh.has_value() || *sh > 4096u) {
                return std::nullopt;
              }
              return lhs->Shl(static_cast<uint32_t>(*sh));
            }
            case syntax::BinaryOp::kShr: {
              const std::optional<uint64_t> sh = rhs->ToU64();
              if (!sh.has_value() || *sh > 4096u) {
                return std::nullopt;
              }
              return lhs->Shr(static_cast<uint32_t>(*sh));
            }
            case syntax::BinaryOp::kLogAnd:
              return Logic4::FromU64(1u, (lhs->IsTrue() && rhs->IsTrue()) ? 1u : 0u, false);
            case syntax::BinaryOp::kLogOr:
              return Logic4::FromU64(1u, (lhs->IsTrue() || rhs->IsTrue()) ? 1u : 0u, false);
            case syntax::BinaryOp::kEq:
            case syntax::BinaryOp::kCaseEq:
              return Logic4::FromU64(1u, l == r ? 1u : 0u, false);
            case syntax::BinaryOp::kNeq:
            case syntax::BinaryOp::kCaseNeq:
              return Logic4::FromU64(1u, l != r ? 1u : 0u, false);
            case syntax::BinaryOp::kLt:
            case syntax::BinaryOp::kLe:
            case syntax::BinaryOp::kGt:
            case syntax::BinaryOp::kGe: {
              bool cmp = false;
              if (both_signed) {
                const std::optional<int64_t> li = Logic4ToSignedI64(l);
                const std::optional<int64_t> ri = Logic4ToSignedI64(r);
                if (!li.has_value() || !ri.has_value()) {
                  return std::nullopt;
                }
                if (node.op == syntax::BinaryOp::kLt) {
                  cmp = *li < *ri;
                } else if (node.op == syntax::BinaryOp::kLe) {
                  cmp = *li <= *ri;
                } else if (node.op == syntax::BinaryOp::kGt) {
                  cmp = *li > *ri;
                } else {
                  cmp = *li >= *ri;
                }
              } else {
                const std::optional<uint64_t> lu = l.ToU64();
                const std::optional<uint64_t> ru = r.ToU64();
                if (!lu.has_value() || !ru.has_value()) {
                  return std::nullopt;
                }
                if (node.op == syntax::BinaryOp::kLt) {
                  cmp = *lu < *ru;
                } else if (node.op == syntax::BinaryOp::kLe) {
                  cmp = *lu <= *ru;
                } else if (node.op == syntax::BinaryOp::kGt) {
                  cmp = *lu > *ru;
                } else {
                  cmp = *lu >= *ru;
                }
              }
              return Logic4::FromU64(1u, cmp ? 1u : 0u, false);
            }
            default:
              return std::nullopt;
          }
        } else if constexpr (std::is_same_v<NodeT, syntax::CastExpr>) {
          if (node.operand == nullptr) {
            return std::nullopt;
          }
          std::optional<Logic4> val = EvalConstExpr(*node.operand, extra_consts);
          if (!val.has_value()) {
            return std::nullopt;
          }
          if (node.width_expr != nullptr) {
            const std::optional<Logic4> w_val = EvalConstExpr(*node.width_expr, extra_consts);
            const std::optional<uint64_t> w_u = w_val.has_value() ? w_val->ToU64() : std::nullopt;
            if (w_u.has_value() && *w_u > 0u && *w_u <= 4096u) {
              return val->Resize(static_cast<uint32_t>(*w_u), val->IsSigned());
            }
          }
          if (std::string_view(node.target_type) == "signed") {
            return val->Resize(val->Width(), true);
          }
          if (std::string_view(node.target_type) == "unsigned") {
            return val->Resize(val->Width(), false);
          }
          return val;
        } else {
          return std::nullopt;
        }
      },
      expr.node);
}

bool DefiniteAssignAnalyzer::ResolveEnumMembers(
    const syntax::Expr& selector, std::vector<std::pair<std::string, Logic4>>& out_members) const {
  if (const auto* cast = std::get_if<syntax::CastExpr>(&selector.node)) {
    if (!cast->target_type.empty()) {
      if (const auto td_it = inst_.typedefs.find(std::string(std::string_view(cast->target_type)));
          td_it != inst_.typedefs.end() && !td_it->second.enum_members.empty()) {
        out_members = td_it->second.enum_members;
        return true;
      }
    }
    if (cast->operand != nullptr) {
      return ResolveEnumMembers(*cast->operand, out_members);
    }
    return false;
  }

  const auto* ident = std::get_if<syntax::IdentExpr>(&selector.node);
  if (ident == nullptr || !ident->package_scope.empty() || !ident->scope_chain.empty()) {
    return false;
  }

  if (const LocalVarEntry* local = LookupLocal(ident->name); local != nullptr) {
    if (local->ast_type == nullptr) {
      return false;
    }
    if (local->ast_type->kind == syntax::BaseTypeKind::kNamed) {
      if (const auto td_it = inst_.typedefs.find(local->ast_type->type_name);
          td_it != inst_.typedefs.end() && !td_it->second.enum_members.empty()) {
        out_members = td_it->second.enum_members;
        return true;
      }
      return false;
    }
    if (local->ast_type->kind == syntax::BaseTypeKind::kEnum &&
        !local->ast_type->enum_members.empty()) {
      Logic4 next_val = Logic4::Zero(32u, false);
      for (const syntax::EnumMemberDecl& member : local->ast_type->enum_members) {
        if (member.range_start != nullptr) {
          out_members.clear();
          return false;
        }
        if (member.value != nullptr) {
          const std::optional<Logic4> ev = EvalConstExpr(*member.value);
          if (!ev.has_value()) {
            out_members.clear();
            return false;
          }
          next_val = *ev;
        }
        out_members.emplace_back(member.name, next_val);
        next_val = next_val.Add(Logic4::FromU64(next_val.Width(), 1u, next_val.IsSigned()));
      }
      return !out_members.empty();
    }
    return false;
  }

  if (const auto sig_it = module_signals_.find(ident->name); sig_it != module_signals_.end()) {
    if (!sig_it->second->type.enum_members.empty()) {
      out_members = sig_it->second->type.enum_members;
      return true;
    }
  }
  return false;
}

std::optional<uint32_t> DefiniteAssignAnalyzer::ResolveTwoStateScalarWidth(
    const syntax::Expr& selector) const {
  const auto* ident = std::get_if<syntax::IdentExpr>(&selector.node);
  if (ident == nullptr || !ident->package_scope.empty() || !ident->scope_chain.empty()) {
    return std::nullopt;
  }
  if (const auto sig_it = module_signals_.find(ident->name); sig_it != module_signals_.end()) {
    const sema::ResolvedType& type = sig_it->second->type;
    if (!type.four_state && sig_it->second->unpacked_dims.empty() && type.width >= 1u &&
        type.width <= kMaxTwoStateExhaustiveWidth) {
      return type.width;
    }
  }
  return std::nullopt;
}

InstanceDataflowSummary AnalyzeInstanceDataflow(const sema::ElaboratedInstance& inst,
                                                const AnalysisOptions& opts,
                                                std::vector<AnalysisFinding>& findings) {
  InstanceDataflowSummary result;
  result.instance_path = inst.full_path;

  if (!opts.Has(kLatchAndDataflow)) {
    return result;
  }

  DefiniteAssignAnalyzer analyzer(inst, opts, findings);
  result.procedures.reserve(inst.processes.size());
  for (size_t i = 0u; i < inst.processes.size(); ++i) {
    if (opts.cancel != nullptr && opts.cancel->IsCancelled()) {
      break;
    }
    const syntax::ProcessDecl* proc = inst.processes[i];
    if (proc == nullptr) {
      continue;
    }
    const sema::GenerateContext* gen_ctx =
        i < inst.process_gen_ctxs.size() ? inst.process_gen_ctxs[i].get() : nullptr;
    result.procedures.push_back(analyzer.AnalyzeProcess(static_cast<uint32_t>(i), *proc, gen_ctx));
  }
  return result;
}

}  // namespace sv::analysis
