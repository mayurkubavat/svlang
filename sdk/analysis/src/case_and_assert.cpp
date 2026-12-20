/// @file
/// @brief IEEE 1800-2023 case-decision, overlap/completeness, comparison, and assertion static
/// checks.
///
/// Invariant: deterministic findings sorted by source location; supports both 2-state and 4-state
/// coverage modes.

// =============================================================================
// case_and_assert.cpp — 4-State Case Decision, SVA Clock & Compare Analyzers
// =============================================================================
//
// Implements Layer 1.5 (`sv::analysis`) post-elaboration static analyses:
//   - Part 1: 4-state bit-cube & Shannon-expansion Decision DAG case analyzer
//             (IEEE 1800-2023 §12.5.3).
//   - Part 2: SVA leading-clock inference across explicit clocks, enclosing
//             procedural edge controls, and `default clocking` (§16.14.6).
//   - Part 3: Tautological & impossible unsigned comparison analyzer (§11.4.4).
// =============================================================================

#include "sv/analysis/case_and_assert.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <compare>
#include <cstddef>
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

#include "sv/base/format.hpp"
#include "sv/base/logic4.hpp"
#include "sv/syntax/ast.hpp"

namespace sv::analysis {

namespace {

using syntax::AssignExpr;
using syntax::AssignPatternExpr;
using syntax::AssignStmt;
using syntax::BaseTypeKind;
using syntax::BinaryExpr;
using syntax::BinaryOp;
using syntax::BlockStmt;
using syntax::BreakStmt;
using syntax::CallExpr;
using syntax::CaseItem;
using syntax::CaseKind;
using syntax::CaseQualifier;
using syntax::CaseStmt;
using syntax::CastExpr;
using syntax::CheckerInstStmt;
using syntax::ClockingDecl;
using syntax::CompactOptional;
using syntax::ConcatExpr;
using syntax::ConcurrentAssertDecl;
using syntax::ContinueStmt;
using syntax::ContinuousAssignDecl;
using syntax::CycleDelayStmt;
using syntax::DelayStmt;
using syntax::DisableStmt;
using syntax::DollarExpr;
using syntax::EdgeKind;
using syntax::EmptyStmt;
using syntax::EventControl;
using syntax::EventCtrlStmt;
using syntax::EventTerm;
using syntax::ExpectStmt;
using syntax::Expr;
using syntax::ExprPtr;
using syntax::ExprStmt;
using syntax::ForceReleaseStmt;
using syntax::ForeachStmt;
using syntax::ForeverStmt;
using syntax::ForkStmt;
using syntax::ForStmt;
using syntax::IdentExpr;
using syntax::IfStmt;
using syntax::ImmediateAssertStmt;
using syntax::IndexExpr;
using syntax::InsideExpr;
using syntax::IntLiteralExpr;
using syntax::MatchesExpr;
using syntax::MemberExpr;
using syntax::NewExpr;
using syntax::NullExpr;
using syntax::ProcessDecl;
using syntax::ProcessKind;
using syntax::RealLiteralExpr;
using syntax::RepeatStmt;
using syntax::ReplicateExpr;
using syntax::ReturnStmt;
using syntax::SliceExpr;
using syntax::SliceKind;
using syntax::Stmt;
using syntax::StmtPtr;
using syntax::StreamExpr;
using syntax::StringLiteralExpr;
using syntax::SuperExpr;
using syntax::SvaNamedDecl;
using syntax::SvaPropertyExpr;
using syntax::SvaPropExpr;
using syntax::SvaSeqExpr;
using syntax::TaggedExpr;
using syntax::TernaryExpr;
using syntax::ThisExpr;
using syntax::TimeLiteralExpr;
using syntax::TriggerStmt;
using syntax::TypeArgExpr;
using syntax::UnaryExpr;
using syntax::UnaryOp;
using syntax::VarDecl;
using syntax::WaitOrderStmt;
using syntax::WaitStmt;
using syntax::WhileStmt;

constexpr std::string_view kClauseCase = "IEEE 1800-2023 §12.5.3";
constexpr std::string_view kClauseClock = "IEEE 1800-2023 §16.14.6";
constexpr std::string_view kClauseCompare = "IEEE 1800-2023 §11.4.4";
constexpr uint32_t kMaxExprEvalDepth = 64u;
constexpr uint32_t kMaxSvaRefDepth = 32u;

[[nodiscard]] bool IsCancelled(const AnalysisOptions& opts) noexcept {
  return opts.cancel != nullptr && opts.cancel->IsCancelled();
}

/// Exact portable 128-bit unsigned integer for lossless 2^64 coverage counting.
struct U128 {
  uint64_t hi = 0u;
  uint64_t lo = 0u;

  [[nodiscard]] static constexpr U128 Zero() noexcept { return U128{.hi = 0u, .lo = 0u}; }

  [[nodiscard]] static constexpr U128 Pow2(uint32_t exp) noexcept {
    if (exp >= 64u) {
      return U128{.hi = uint64_t{1u} << (exp - 64u), .lo = 0u};
    }
    return U128{.hi = 0u, .lo = uint64_t{1u} << exp};
  }

  [[nodiscard]] constexpr U128 operator+(const U128& rhs) const noexcept {
    const uint64_t sum_lo = lo + rhs.lo;
    const uint64_t carry = (sum_lo < lo) ? uint64_t{1u} : uint64_t{0u};
    return U128{.hi = hi + rhs.hi + carry, .lo = sum_lo};
  }

  [[nodiscard]] constexpr bool operator<(const U128& rhs) const noexcept {
    return (hi != rhs.hi) ? (hi < rhs.hi) : (lo < rhs.lo);
  }

  [[nodiscard]] constexpr bool operator==(const U128&) const noexcept = default;
};

[[nodiscard]] constexpr uint64_t DomainMask(uint32_t width) noexcept {
  if (width == 0u) {
    return 0u;
  }
  if (width >= 64u) {
    return ~uint64_t{0u};
  }
  return (uint64_t{1u} << width) - 1u;
}

[[nodiscard]] bool IsIntegralTypeKind(BaseTypeKind kind) noexcept {
  switch (kind) {
    case BaseTypeKind::kLogic:
    case BaseTypeKind::kBit:
    case BaseTypeKind::kInt:
    case BaseTypeKind::kInteger:
    case BaseTypeKind::kShortint:
    case BaseTypeKind::kLongint:
    case BaseTypeKind::kByte:
    case BaseTypeKind::kTime:
    case BaseTypeKind::kStructPacked:
    case BaseTypeKind::kUnionPacked:
    case BaseTypeKind::kUnionTagged:
    case BaseTypeKind::kEnum:
      return true;
    case BaseTypeKind::kReal:
    case BaseTypeKind::kString:
    case BaseTypeKind::kEvent:
    case BaseTypeKind::kChandle:
    case BaseTypeKind::kVoid:
    case BaseTypeKind::kNamed:
    case BaseTypeKind::kVirtualInterface:
      return false;
  }
  return false;
}

[[nodiscard]] bool IsIntegralSignal(const sema::ElaboratedSignal& sig) noexcept {
  if (!sig.unpacked_dims.empty() || sig.type.width == 0u) {
    return false;
  }
  return IsIntegralTypeKind(sig.type.kind) && sig.type.is_packed;
}

struct ClockedProcSpan {
  SourceSpan span{};
};

struct InstanceContext {
  const sema::ElaboratedInstance& inst;
  const AnalysisOptions& opts;
  std::unordered_map<std::string_view, const sema::ElaboratedSignal*> signals;
  std::unordered_map<std::string_view, const SvaNamedDecl*> sva_decls;
  std::vector<ClockedProcSpan> clocked_proc_spans;
  bool has_default_clocking = false;
  const sema::GenerateContext* active_gen_ctx = nullptr;
  std::vector<std::string_view> shadowed_locals;
  std::vector<AnalysisFinding>& findings;
  InstanceCaseAssertSummary& summary;

  [[nodiscard]] bool IsShadowedLocal(std::string_view name) const noexcept {
    for (const std::string_view local : std::views::reverse(shadowed_locals)) {
      if (local == name) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] const sema::ElaboratedSignal* LookupSignal(std::string_view name) const noexcept {
    if (IsShadowedLocal(name)) {
      return nullptr;
    }
    const auto it = signals.find(name);
    return (it != signals.end()) ? it->second : nullptr;
  }

  void Emit(std::string_view code, DiagnosticSeverity severity, std::string_view clause,
            std::string symbol_name, std::string message, SourceLoc loc) const {
    findings.push_back(AnalysisFinding{
        .code = std::string(code),
        .severity = severity,
        .clause = std::string(clause),
        .instance_path = inst.full_path,
        .symbol_name = std::move(symbol_name),
        .message = std::move(message),
        .loc = loc,
    });
  }
};

struct LocalScopeGuard {
  std::vector<std::string_view>& stack;
  size_t saved_size = 0u;

  explicit LocalScopeGuard(std::vector<std::string_view>& s) noexcept
      : stack(s), saved_size(s.size()) {}
  ~LocalScopeGuard() { stack.resize(saved_size); }

  LocalScopeGuard(const LocalScopeGuard&) = delete;
  LocalScopeGuard& operator=(const LocalScopeGuard&) = delete;
};

// =============================================================================
// Constant Expression Evaluation (IEEE 1800-2023 §5.7.1, §11.2.1)
// =============================================================================

[[nodiscard]] std::optional<Logic4> ParseFillLiteral(std::string_view raw, uint32_t target_width) {
  std::string compact;
  compact.reserve(raw.size());
  for (char ch : raw) {
    if (ch != '_' && !std::isspace(static_cast<unsigned char>(ch))) {
      compact.push_back(ch);
    }
  }
  if (compact.size() != 2u || compact[0] != '\'') {
    return std::nullopt;
  }
  const uint32_t w = (target_width == 0u) ? 1u : target_width;
  const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(compact[1])));
  if (c == '0') {
    return Logic4::Zero(w, false);
  }
  if (c == '1') {
    Logic4 out(w, false);
    for (uint32_t i = 0u; i < w; ++i) {
      out.SetBit(i, Bit4::kOne);
    }
    return out;
  }
  if (c == 'x') {
    return Logic4::AllX(w, false);
  }
  if (c == 'z' || c == '?') {
    return Logic4::AllZ(w, false);
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<Logic4> EvalConstLogic4(const Expr* expr, const InstanceContext& ctx,
                                                    uint32_t fill_width, uint32_t depth = 0u) {
  if (expr == nullptr || depth >= kMaxExprEvalDepth) {
    return std::nullopt;
  }
  return std::visit(
      [&](const auto& node) -> std::optional<Logic4> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IntLiteralExpr>) {
          if (fill_width > 0u) {
            if (auto filled = ParseFillLiteral(node.raw, fill_width); filled.has_value()) {
              return filled;
            }
          }
          return Logic4::ParseSvLiteral(node.raw);
        } else if constexpr (std::is_same_v<T, IdentExpr>) {
          if (ctx.active_gen_ctx != nullptr) {
            if (auto it = ctx.active_gen_ctx->params.find(node.name);
                it != ctx.active_gen_ctx->params.end()) {
              if (const auto* lv = std::get_if<Logic4>(&it->second); lv != nullptr) {
                return *lv;
              }
            }
          }
          if (auto it = ctx.inst.enum_constants.find(node.name);
              it != ctx.inst.enum_constants.end()) {
            return it->second;
          }
          if (!node.package_scope.empty()) {
            const std::string qualified =
                std::string(node.package_scope.c_str()) + "::" + node.name;
            if (auto it = ctx.inst.enum_constants.find(qualified);
                it != ctx.inst.enum_constants.end()) {
              return it->second;
            }
            if (auto it = ctx.inst.params.find(qualified); it != ctx.inst.params.end()) {
              if (const auto* lv = std::get_if<Logic4>(&it->second); lv != nullptr) {
                return *lv;
              }
            }
          }
          if (auto it = ctx.inst.params.find(node.name); it != ctx.inst.params.end()) {
            if (const auto* lv = std::get_if<Logic4>(&it->second); lv != nullptr) {
              return *lv;
            }
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          auto op = EvalConstLogic4(node.operand.get(), ctx, fill_width, depth + 1u);
          if (!op.has_value()) {
            return std::nullopt;
          }
          switch (node.op) {
            case UnaryOp::kPlus:
              return op;
            case UnaryOp::kMinus:
              return Logic4::Zero(op->Width(), op->IsSigned()).Sub(*op);
            case UnaryOp::kBitNot:
              return op->BitNot();
            default:
              return std::nullopt;
          }
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          auto lhs = EvalConstLogic4(node.lhs.get(), ctx, 0u, depth + 1u);
          auto rhs = EvalConstLogic4(node.rhs.get(), ctx, 0u, depth + 1u);
          if (!lhs.has_value() || !rhs.has_value()) {
            return std::nullopt;
          }
          const uint32_t w = std::max(lhs->Width(), rhs->Width());
          const bool sgn = lhs->IsSigned() && rhs->IsSigned();
          const Logic4 l = lhs->Resize(w, sgn);
          const Logic4 r = rhs->Resize(w, sgn);
          switch (node.op) {
            case BinaryOp::kAdd:
              return l.Add(r);
            case BinaryOp::kSub:
              return l.Sub(r);
            case BinaryOp::kBitAnd:
              return l.BitAnd(r);
            case BinaryOp::kBitOr:
              return l.BitOr(r);
            case BinaryOp::kBitXor:
              return l.BitXor(r);
            case BinaryOp::kBitXnor:
              return l.BitXor(r).BitNot();
            case BinaryOp::kShl:
            case BinaryOp::kAShl: {
              const auto sh = rhs->ToU64();
              if (!sh.has_value() || *sh > 64u) {
                return std::nullopt;
              }
              return lhs->Shl(static_cast<uint32_t>(*sh));
            }
            case BinaryOp::kShr: {
              const auto sh = rhs->ToU64();
              if (!sh.has_value() || *sh > 64u) {
                return std::nullopt;
              }
              return lhs->Shr(static_cast<uint32_t>(*sh));
            }
            case BinaryOp::kMul:
            case BinaryOp::kDiv:
            case BinaryOp::kMod: {
              const auto lu = l.ToU64();
              const auto ru = r.ToU64();
              if (!lu.has_value() || !ru.has_value()) {
                return std::nullopt;
              }
              if (node.op == BinaryOp::kMul) {
                return Logic4::FromU64(w, (*lu) * (*ru), sgn);
              }
              if (*ru == 0u) {
                return std::nullopt;
              }
              if (node.op == BinaryOp::kDiv) {
                return Logic4::FromU64(w, (*lu) / (*ru), sgn);
              }
              return Logic4::FromU64(w, (*lu) % (*ru), sgn);
            }
            default:
              return std::nullopt;
          }
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          if (node.elements.empty()) {
            return std::nullopt;
          }
          std::vector<Logic4> parts;
          parts.reserve(node.elements.size());
          uint32_t total_w = 0u;
          for (const ExprPtr& el : node.elements) {
            auto v = EvalConstLogic4(el.get(), ctx, 0u, depth + 1u);
            if (!v.has_value() || v->Width() == 0u || total_w + v->Width() > 64u) {
              return std::nullopt;
            }
            total_w += v->Width();
            parts.push_back(std::move(*v));
          }
          Logic4 out(total_w, false);
          uint32_t bit_pos = 0u;
          for (const Logic4& part : std::views::reverse(parts)) {
            for (uint32_t i = 0u; i < part.Width(); ++i) {
              out.SetBit(bit_pos++, part.Bit(i));
            }
          }
          return out;
        } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
          auto cnt_v = EvalConstLogic4(node.count.get(), ctx, 0u, depth + 1u);
          if (!cnt_v.has_value()) {
            return std::nullopt;
          }
          const auto cnt = cnt_v->ToU64();
          if (!cnt.has_value() || *cnt == 0u || *cnt > 64u || node.elements.empty()) {
            return std::nullopt;
          }
          std::vector<Logic4> parts;
          parts.reserve(node.elements.size());
          uint32_t unit_w = 0u;
          for (const ExprPtr& el : node.elements) {
            auto v = EvalConstLogic4(el.get(), ctx, 0u, depth + 1u);
            if (!v.has_value() || v->Width() == 0u || unit_w + v->Width() > 64u) {
              return std::nullopt;
            }
            unit_w += v->Width();
            parts.push_back(std::move(*v));
          }
          const uint64_t total_w = (*cnt) * static_cast<uint64_t>(unit_w);
          if (total_w == 0u || total_w > 64u) {
            return std::nullopt;
          }
          Logic4 out(static_cast<uint32_t>(total_w), false);
          uint32_t bit_pos = 0u;
          for (uint64_t r = 0u; r < *cnt; ++r) {
            for (const Logic4& part : std::views::reverse(parts)) {
              for (uint32_t i = 0u; i < part.Width(); ++i) {
                out.SetBit(bit_pos++, part.Bit(i));
              }
            }
          }
          return out;
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          auto op = EvalConstLogic4(node.operand.get(), ctx, fill_width, depth + 1u);
          if (!op.has_value()) {
            return std::nullopt;
          }
          if (node.width_expr != nullptr) {
            auto wv = EvalConstLogic4(node.width_expr.get(), ctx, 0u, depth + 1u);
            if (!wv.has_value()) {
              return std::nullopt;
            }
            const auto w = wv->ToU64();
            if (!w.has_value() || *w == 0u || *w > 64u) {
              return std::nullopt;
            }
            return op->Resize(static_cast<uint32_t>(*w), op->IsSigned());
          }
          if (!node.target_type.empty()) {
            const std::string_view tt(node.target_type.c_str(), node.target_type.size());
            if (tt == "signed") {
              return op->Resize(op->Width(), true);
            }
            if (tt == "unsigned") {
              return op->Resize(op->Width(), false);
            }
            if (auto it = ctx.inst.typedefs.find(std::string(tt)); it != ctx.inst.typedefs.end()) {
              if (it->second.width > 0u) {
                return op->Resize(it->second.width, it->second.is_signed);
              }
            }
          }
          return op;
        } else {
          return std::nullopt;
        }
      },
      expr->node);
}

// =============================================================================
// Part 1: 4-State Bit-Cube & Shannon-Expansion Decision DAG Case Analyzer
// =============================================================================

struct SelectorInfo {
  uint32_t width = 0u;
  bool is_signed = false;
  bool four_state = true;
  std::string symbol_name;
  const std::vector<std::pair<std::string, Logic4>>* enum_members = nullptr;
};

[[nodiscard]] const sema::ResolvedStructField* FindStructField(
    const std::vector<sema::ResolvedStructField>& fields, std::string_view name) noexcept {
  for (const sema::ResolvedStructField& f : fields) {
    if (f.name == name) {
      return &f;
    }
  }
  return nullptr;
}

[[nodiscard]] const std::vector<std::pair<std::string, Logic4>>* ResolveEnumMembers(
    const sema::ResolvedType& type, const sema::ElaboratedInstance& inst) noexcept {
  if (!type.enum_members.empty()) {
    return &type.enum_members;
  }
  if (!type.type_name.empty()) {
    if (auto it = inst.typedefs.find(type.type_name);
        it != inst.typedefs.end() && !it->second.enum_members.empty()) {
      return &it->second.enum_members;
    }
  }
  return nullptr;
}

[[nodiscard]] SelectorInfo ResolveSelectorInfo(const Expr* sel, const InstanceContext& ctx,
                                               uint32_t depth = 0u) {
  SelectorInfo info{};
  if (sel == nullptr || depth >= kMaxExprEvalDepth) {
    return info;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IdentExpr>) {
          info.symbol_name = node.name;
          if (const sema::ElaboratedSignal* sig = ctx.LookupSignal(node.name); sig != nullptr) {
            if (IsIntegralSignal(*sig)) {
              info.width = sig->type.width;
              info.is_signed = sig->type.is_signed;
              info.four_state = sig->type.four_state;
              info.enum_members = ResolveEnumMembers(sig->type, ctx.inst);
            }
          }
        } else if constexpr (std::is_same_v<T, MemberExpr>) {
          // Resolve `s.field` (or nested `s.a.b`) on packed structs.
          std::vector<std::string_view> chain;
          const Expr* cur = sel;
          while (cur != nullptr) {
            if (const auto* mem = std::get_if<MemberExpr>(&cur->node); mem != nullptr) {
              chain.push_back(mem->member);
              cur = mem->base.get();
            } else {
              break;
            }
          }
          if (cur != nullptr) {
            if (const auto* root_id = std::get_if<IdentExpr>(&cur->node); root_id != nullptr) {
              info.symbol_name = root_id->name;
              for (const std::string_view member : std::views::reverse(chain)) {
                info.symbol_name.push_back('.');
                info.symbol_name.append(member);
              }
              if (const sema::ElaboratedSignal* sig = ctx.LookupSignal(root_id->name);
                  sig != nullptr && sig->unpacked_dims.empty()) {
                const std::vector<sema::ResolvedStructField>* fields = &sig->type.struct_fields;
                const sema::ResolvedStructField* found = nullptr;
                for (const std::string_view member : std::views::reverse(chain)) {
                  found = FindStructField(*fields, member);
                  if (found == nullptr) {
                    break;
                  }
                  fields = &found->sub_fields;
                }
                if (found != nullptr && found->is_packed && !found->is_real && !found->is_void) {
                  info.width = found->width;
                  info.is_signed = found->is_signed;
                  info.four_state = found->four_state;
                }
              }
            }
          }
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          const SelectorInfo base = ResolveSelectorInfo(node.base.get(), ctx, depth + 1u);
          info.symbol_name = base.symbol_name;
          info.four_state = base.four_state;
          info.is_signed = false;
          if (node.kind == SliceKind::kIndexedPlus || node.kind == SliceKind::kIndexedMinus) {
            if (auto wv = EvalConstLogic4(node.rhs.get(), ctx, 0u); wv.has_value()) {
              if (const auto w = wv->ToU64(); w.has_value() && *w > 0u && *w <= 64u) {
                info.width = static_cast<uint32_t>(*w);
              }
            }
          } else {
            const auto lv = EvalConstLogic4(node.lhs.get(), ctx, 0u);
            const auto rv = EvalConstLogic4(node.rhs.get(), ctx, 0u);
            if (lv.has_value() && rv.has_value()) {
              const auto lu = lv->ToU64();
              const auto ru = rv->ToU64();
              if (lu.has_value() && ru.has_value()) {
                const uint64_t hi = std::max(*lu, *ru);
                const uint64_t lo = std::min(*lu, *ru);
                const uint64_t w = (hi - lo) + 1u;
                if (w > 0u && w <= 64u) {
                  info.width = static_cast<uint32_t>(w);
                }
              }
            }
          }
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          if (const auto* id = std::get_if<IdentExpr>(&node.base->node); id != nullptr) {
            info.symbol_name = id->name;
            if (const sema::ElaboratedSignal* sig = ctx.LookupSignal(id->name); sig != nullptr) {
              info.four_state = sig->type.four_state;
              if (sig->unpacked_dims.size() == 1u && IsIntegralTypeKind(sig->type.kind)) {
                info.width = sig->type.width;
                info.is_signed = sig->type.is_signed;
                info.enum_members = ResolveEnumMembers(sig->type, ctx.inst);
              } else if (sig->unpacked_dims.empty() && IsIntegralTypeKind(sig->type.kind)) {
                if (sig->type.packed_dims.size() > 1u && sig->type.packed_elem_width > 0u) {
                  info.width = sig->type.packed_elem_width;
                } else {
                  info.width = 1u;
                }
                info.is_signed = false;
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          uint32_t total = 0u;
          bool all_known = !node.elements.empty();
          bool any_four_state = false;
          for (const ExprPtr& el : node.elements) {
            const SelectorInfo sub = ResolveSelectorInfo(el.get(), ctx, depth + 1u);
            if (sub.width == 0u || total + sub.width > 64u) {
              all_known = false;
              break;
            }
            total += sub.width;
            any_four_state = any_four_state || sub.four_state;
          }
          if (all_known) {
            info.width = total;
            info.four_state = any_four_state;
            info.is_signed = false;
          }
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          const SelectorInfo sub = ResolveSelectorInfo(node.operand.get(), ctx, depth + 1u);
          info.symbol_name = sub.symbol_name;
          info.four_state = sub.four_state;
          if (node.width_expr != nullptr) {
            if (auto wv = EvalConstLogic4(node.width_expr.get(), ctx, 0u); wv.has_value()) {
              if (const auto w = wv->ToU64(); w.has_value() && *w > 0u && *w <= 64u) {
                info.width = static_cast<uint32_t>(*w);
              }
            }
          } else if (!node.target_type.empty()) {
            const std::string_view tt(node.target_type.c_str(), node.target_type.size());
            if (tt == "signed") {
              info = sub;
              info.is_signed = true;
            } else if (tt == "unsigned") {
              info = sub;
              info.is_signed = false;
            } else if (auto it = ctx.inst.typedefs.find(std::string(tt));
                       it != ctx.inst.typedefs.end()) {
              info.width = it->second.width;
              info.is_signed = it->second.is_signed;
              info.four_state = it->second.four_state;
              info.enum_members = ResolveEnumMembers(it->second, ctx.inst);
            }
          }
        } else if constexpr (std::is_same_v<T, IntLiteralExpr>) {
          if (auto lv = Logic4::ParseSvLiteral(node.raw); lv.has_value()) {
            info.width = lv->Width();
            info.is_signed = lv->IsSigned();
            info.four_state = true;
          }
        }
      },
      sel->node);
  return info;
}

[[nodiscard]] CaseBitCube MakeBitCube(const Logic4& val, uint32_t width, CaseKind kind) noexcept {
  const Logic4 sized = val.Resize(width, val.IsSigned());
  CaseBitCube cube{};
  cube.width = width;
  for (uint32_t i = 0u; i < width; ++i) {
    const Bit4 b = sized.Bit(i);
    const uint64_t bit = uint64_t{1u} << i;
    switch (b) {
      case Bit4::kZero:
        cube.care_mask |= bit;
        break;
      case Bit4::kOne:
        cube.care_mask |= bit;
        cube.val_mask |= bit;
        break;
      case Bit4::kZ:
        if (kind == CaseKind::kCasez || kind == CaseKind::kCasex || kind == CaseKind::kCaseInside) {
          // Wildcard bit: `care_mask` bit stays 0.
        } else {
          cube.care_mask |= bit;
          cube.val_mask |= bit;
          cube.xz_mask |= bit;
        }
        break;
      case Bit4::kX:
        if (kind == CaseKind::kCasex || kind == CaseKind::kCaseInside) {
          // Wildcard bit: `care_mask` bit stays 0.
        } else {
          cube.care_mask |= bit;
          cube.xz_mask |= bit;
        }
        break;
    }
  }
  return cube;
}

void DecomposeRangeToCubes(uint64_t lo, uint64_t hi, uint32_t width,
                           std::vector<CaseBitCube>& out) {
  const uint64_t mask = DomainMask(width);
  lo &= mask;
  hi &= mask;
  if (lo > hi) {
    std::swap(lo, hi);
  }
  uint64_t cur = lo;
  while (cur <= hi) {
    uint32_t tz = (cur == 0u) ? width : static_cast<uint32_t>(std::countr_zero(cur));
    if (tz > width) {
      tz = width;
    }
    const uint64_t remaining = hi - cur;
    uint32_t k = tz;
    while (k > 0u) {
      const uint64_t span = (k == 64u) ? ~uint64_t{0u} : ((uint64_t{1u} << k) - 1u);
      if (span <= remaining) {
        break;
      }
      --k;
    }
    const uint64_t span = (k == 64u) ? ~uint64_t{0u} : ((uint64_t{1u} << k) - 1u);
    const uint64_t care = (k == 64u) ? uint64_t{0u} : (mask & ~span);
    out.push_back(CaseBitCube{
        .val_mask = cur & care,
        .care_mask = care,
        .xz_mask = 0u,
        .width = width,
    });
    if (cur > ~uint64_t{0u} - span || cur + span == hi) {
      break;
    }
    cur += span + 1u;
  }
}

/// Evaluates a single case-item pattern into one or more bit-cubes.
/// Returns `false` if the pattern is non-constant or exceeds 64 bits.
[[nodiscard]] bool EvalPatternCubes(const Expr* pat, uint32_t width, CaseKind kind,
                                    const InstanceContext& ctx, std::vector<CaseBitCube>& out) {
  if (pat == nullptr || width == 0u || width > 64u) {
    return false;
  }
  if (kind == CaseKind::kCaseInside) {
    if (const auto* ie = std::get_if<InsideExpr>(&pat->node); ie != nullptr) {
      if (ie->ranges.empty()) {
        return false;
      }
      for (const syntax::InsideRange& r : ie->ranges) {
        const auto lo_v = EvalConstLogic4(r.low.get(), ctx, width);
        if (!lo_v.has_value()) {
          return false;
        }
        if (r.high == nullptr) {
          out.push_back(MakeBitCube(*lo_v, width, kind));
        } else {
          const auto hi_v = EvalConstLogic4(r.high.get(), ctx, width);
          if (!hi_v.has_value()) {
            return false;
          }
          const auto lo_u = lo_v->Resize(width, false).ToU64();
          const auto hi_u = hi_v->Resize(width, false).ToU64();
          if (!lo_u.has_value() || !hi_u.has_value()) {
            return false;
          }
          DecomposeRangeToCubes(*lo_u, *hi_u, width, out);
        }
      }
      return true;
    }
  }
  const auto val = EvalConstLogic4(pat, ctx, width);
  if (!val.has_value()) {
    return false;
  }
  out.push_back(MakeBitCube(*val, width, kind));
  return true;
}

// -----------------------------------------------------------------------------
// Bounded Shannon-Expansion Decision DAG (2-state exact count & 4-state check)
// -----------------------------------------------------------------------------

struct Cube2 {
  uint64_t care = 0u;
  uint64_t val = 0u;

  [[nodiscard]] constexpr auto operator<=>(const Cube2&) const noexcept = default;
};

struct DagMemoKey {
  uint32_t remaining_bits = 0u;
  std::vector<Cube2> cubes;
  size_t hash = 0u;

  [[nodiscard]] bool operator==(const DagMemoKey& rhs) const noexcept {
    return hash == rhs.hash && remaining_bits == rhs.remaining_bits && cubes == rhs.cubes;
  }
};

struct DagMemoKeyHash {
  [[nodiscard]] size_t operator()(const DagMemoKey& k) const noexcept { return k.hash; }
};

[[nodiscard]] size_t MixU64(uint64_t x) noexcept {
  x ^= x >> 30u;
  x *= 0xbf58476d1ce4e5b9ULL;
  x ^= x >> 27u;
  x *= 0x94d049bb133111ebULL;
  x ^= x >> 31u;
  return static_cast<size_t>(x);
}

[[nodiscard]] DagMemoKey MakeMemoKey(uint32_t remaining_bits, std::vector<Cube2> cubes) {
  size_t h = MixU64(remaining_bits);
  for (const Cube2& c : cubes) {
    h ^= MixU64(c.care) + 0x9e3779b97f4a7c15ULL + (h << 6u) + (h >> 2u);
    h ^= MixU64(c.val) + 0x9e3779b97f4a7c15ULL + (h << 6u) + (h >> 2u);
  }
  return DagMemoKey{.remaining_bits = remaining_bits, .cubes = std::move(cubes), .hash = h};
}

void NormalizeAndSortCubes2(std::vector<Cube2>& cubes) {
  std::ranges::sort(cubes);
  const auto dup = std::ranges::unique(cubes);
  cubes.erase(dup.begin(), dup.end());
}

[[nodiscard]] uint32_t PickSplitBit2(const std::vector<Cube2>& cubes, uint32_t width) noexcept {
  uint32_t best_bit = 0u;
  size_t best_count = 0u;
  uint64_t any_care = 0u;
  for (const Cube2& c : cubes) {
    any_care |= c.care;
  }
  for (uint32_t b = 0u; b < width; ++b) {
    const uint64_t mask = uint64_t{1u} << b;
    if ((any_care & mask) == 0u) {
      continue;
    }
    size_t count = 0u;
    for (const Cube2& c : cubes) {
      if ((c.care & mask) != 0u) {
        ++count;
      }
    }
    if (count >= best_count) {
      best_count = count;
      best_bit = b;
    }
  }
  return best_bit;
}

using DagMemoMap = std::unordered_map<DagMemoKey, U128, DagMemoKeyHash>;

[[nodiscard]] std::optional<U128> CountCovered2StateRec(std::vector<Cube2> cubes,
                                                        uint32_t remaining_bits, uint32_t width,
                                                        uint32_t& steps, uint32_t max_steps,
                                                        DagMemoMap& memo) {
  if (cubes.empty()) {
    return U128::Zero();
  }
  for (const Cube2& c : cubes) {
    if (c.care == 0u) {
      return U128::Pow2(remaining_bits);
    }
  }
  if (cubes.size() == 1u) {
    const auto care_bits = static_cast<uint32_t>(std::popcount(cubes[0].care));
    if (care_bits >= remaining_bits) {
      return U128{.hi = 0u, .lo = 1u};
    }
    return U128::Pow2(remaining_bits - care_bits);
  }
  if (steps >= max_steps) {
    return std::nullopt;
  }
  ++steps;

  NormalizeAndSortCubes2(cubes);
  DagMemoKey key = MakeMemoKey(remaining_bits, cubes);
  if (auto it = memo.find(key); it != memo.end()) {
    return it->second;
  }

  const uint32_t split_bit = PickSplitBit2(cubes, width);
  const uint64_t bit_mask = uint64_t{1u} << split_bit;
  const uint64_t clear_mask = ~bit_mask;

  std::vector<Cube2> co0;
  std::vector<Cube2> co1;
  co0.reserve(cubes.size());
  co1.reserve(cubes.size());
  bool co0_full = false;
  bool co1_full = false;

  for (const Cube2& c : cubes) {
    if ((c.care & bit_mask) == 0u) {
      if (!co0_full) {
        co0.push_back(c);
      }
      if (!co1_full) {
        co1.push_back(c);
      }
    } else if ((c.val & bit_mask) == 0u) {
      if (!co0_full) {
        const Cube2 next{.care = c.care & clear_mask, .val = c.val & clear_mask};
        if (next.care == 0u) {
          co0_full = true;
        } else {
          co0.push_back(next);
        }
      }
    } else {
      if (!co1_full) {
        const Cube2 next{.care = c.care & clear_mask, .val = c.val & clear_mask};
        if (next.care == 0u) {
          co1_full = true;
        } else {
          co1.push_back(next);
        }
      }
    }
  }

  const uint32_t next_rem = remaining_bits - 1u;
  std::optional<U128> count0 =
      co0_full ? std::optional<U128>(U128::Pow2(next_rem))
               : CountCovered2StateRec(std::move(co0), next_rem, width, steps, max_steps, memo);
  if (!count0.has_value()) {
    return std::nullopt;
  }
  std::optional<U128> count1 =
      co1_full ? std::optional<U128>(U128::Pow2(next_rem))
               : CountCovered2StateRec(std::move(co1), next_rem, width, steps, max_steps, memo);
  if (!count1.has_value()) {
    return std::nullopt;
  }

  const U128 total = *count0 + *count1;
  if (memo.size() < max_steps) {
    memo.emplace(std::move(key), total);
  }
  return total;
}

[[nodiscard]] std::optional<U128> CountCovered2State(const std::vector<CaseBitCube>& cubes,
                                                     uint32_t width, uint32_t max_steps) {
  std::vector<Cube2> norm;
  norm.reserve(cubes.size());
  const uint64_t mask = DomainMask(width);
  for (const CaseBitCube& c : cubes) {
    const uint64_t care = c.care_mask & mask;
    if ((c.xz_mask & care) != 0u) {
      // Requires literal X/Z on a care bit: covers zero 2-state selector values.
      continue;
    }
    norm.push_back(Cube2{.care = care, .val = c.val_mask & care});
  }
  uint32_t steps = 0u;
  DagMemoMap memo;
  return CountCovered2StateRec(std::move(norm), width, width, steps, max_steps, memo);
}

struct Cube4 {
  uint64_t care = 0u;
  uint64_t val = 0u;
  uint64_t xz = 0u;

  [[nodiscard]] constexpr auto operator<=>(const Cube4&) const noexcept = default;
};

/// Bounded 4-state Shannon-expansion tautology check over `{0, 1, X, Z}^W`.
/// Returns `true` if complete, `false` if incomplete, `std::nullopt` if budget exceeded.
[[nodiscard]] std::optional<bool> IsFourStateCompleteRec(std::vector<Cube4> cubes, uint32_t width,
                                                         uint32_t& steps, uint32_t max_steps) {
  if (cubes.empty()) {
    return false;
  }
  for (const Cube4& c : cubes) {
    if (c.care == 0u) {
      return true;
    }
  }
  if (cubes.size() == 1u) {
    // A single cube with at least one care bit leaves 3 of 4 states uncovered on that bit.
    return false;
  }
  if (steps >= max_steps) {
    return std::nullopt;
  }
  ++steps;

  std::ranges::sort(cubes);
  const auto dup = std::ranges::unique(cubes);
  cubes.erase(dup.begin(), dup.end());

  uint64_t any_care = 0u;
  for (const Cube4& c : cubes) {
    any_care |= c.care;
  }
  uint32_t split_bit = 0u;
  size_t best_count = 0u;
  for (uint32_t b = 0u; b < width; ++b) {
    const uint64_t bm = uint64_t{1u} << b;
    if ((any_care & bm) == 0u) {
      continue;
    }
    size_t cnt = 0u;
    for (const Cube4& c : cubes) {
      if ((c.care & bm) != 0u) {
        ++cnt;
      }
    }
    if (cnt >= best_count) {
      best_count = cnt;
      split_bit = b;
    }
  }

  const uint64_t bm = uint64_t{1u} << split_bit;
  const uint64_t cm = ~bm;

  // Cofactor order: X(val=0,xz=1), Z(val=1,xz=1), 0(val=0,xz=0), 1(val=1,xz=0).
  // Checking X and Z first immediately prunes 2-state-only case tables in 1 step.
  constexpr std::array<std::array<uint8_t, 2>, 4> kStateOrder = {
      {{0u, 1u}, {1u, 1u}, {0u, 0u}, {1u, 0u}}};
  for (const auto& state : kStateOrder) {
    const bool want_val = (state[0] != 0u);
    const bool want_xz = (state[1] != 0u);
    std::vector<Cube4> co;
    co.reserve(cubes.size());
    bool co_full = false;
    for (const Cube4& c : cubes) {
      if ((c.care & bm) == 0u) {
        co.push_back(c);
      } else if ((((c.val & bm) != 0u) == want_val) && (((c.xz & bm) != 0u) == want_xz)) {
        const Cube4 next{.care = c.care & cm, .val = c.val & cm, .xz = c.xz & cm};
        if (next.care == 0u) {
          co_full = true;
          break;
        }
        co.push_back(next);
      }
    }
    if (co_full) {
      continue;
    }
    const auto sub = IsFourStateCompleteRec(std::move(co), width, steps, max_steps);
    if (!sub.has_value()) {
      return std::nullopt;
    }
    if (!*sub) {
      return false;
    }
  }
  return true;
}

struct PatternCubeRecord {
  CaseBitCube cube{};
  size_t arm_index = 0u;
  size_t pat_index = 0u;
  SourceLoc loc = SourceLoc::Unknown();
};

void AnalyzeCaseStmt(const CaseStmt& cs, SourceLoc stmt_loc, InstanceContext& ctx) {
  ++ctx.summary.case_statements;
  const SelectorInfo sel = ResolveSelectorInfo(cs.selector.get(), ctx);
  const std::string sym = sel.symbol_name.empty() ? std::string("<case>") : sel.symbol_name;

  // IEEE 1800-2023 §12.5.3 decision qualifier semantics:
  //   - `unique`   : checks both overlap (`ANL-CAS-001`) and completeness (`ANL-CAS-002`).
  //   - `unique0`  : checks overlap (`ANL-CAS-001`) only; unmatched selector is permitted.
  //   - `priority` : checks completeness (`ANL-CAS-002`) only; overlapping arms are permitted.
  //   - unqualified: neither overlap nor completeness diagnostic; exact duplicates and
  //                  post-default arms (`ANL-CAS-003`) are checked for all case statements.
  const bool check_overlap =
      cs.qualifier == CaseQualifier::kUnique || cs.qualifier == CaseQualifier::kUnique0;
  const bool check_completeness =
      cs.qualifier == CaseQualifier::kUnique || cs.qualifier == CaseQualifier::kPriority;

  bool seen_default = false;
  bool has_non_constant_pattern = false;
  std::vector<PatternCubeRecord> records;
  std::vector<CaseBitCube> all_cubes;

  for (size_t arm_idx = 0u; arm_idx < cs.items.size(); ++arm_idx) {
    const CaseItem& item = cs.items[arm_idx];
    const SourceLoc arm_loc =
        (!item.patterns.empty() && item.patterns[0] != nullptr && item.patterns[0]->loc.IsKnown())
            ? item.patterns[0]->loc
            : ((item.body != nullptr && item.body->loc.IsKnown()) ? item.body->loc : stmt_loc);

    if (item.is_default) {
      if (seen_default) {
        ctx.Emit("ANL-CAS-003", DiagnosticSeverity::kWarning, kClauseCase, sym,
                 "duplicate 'default' branch in case statement is unreachable", arm_loc);
      }
      seen_default = true;
      continue;
    }

    if (seen_default) {
      ctx.Emit("ANL-CAS-003", DiagnosticSeverity::kWarning, kClauseCase, sym,
               "case item appearing after 'default' branch is unreachable/redundant", arm_loc);
    }

    if (cs.kind == CaseKind::kCaseMatches) {
      continue;
    }
    if (sel.width == 0u || sel.width > 64u) {
      continue;
    }

    for (size_t pat_idx = 0u; pat_idx < item.patterns.size(); ++pat_idx) {
      const Expr* pat = item.patterns[pat_idx].get();
      const SourceLoc pat_loc = (pat != nullptr && pat->loc.IsKnown()) ? pat->loc : arm_loc;
      std::vector<CaseBitCube> pat_cubes;
      if (!EvalPatternCubes(pat, sel.width, cs.kind, ctx, pat_cubes)) {
        has_non_constant_pattern = true;
        continue;
      }

      bool reported_overlap = false;
      bool reported_duplicate = false;
      for (const CaseBitCube& cube : pat_cubes) {
        for (const PatternCubeRecord& prev : records) {
          // Do not compare disjoint cubes decomposed from the exact same range pattern.
          if (prev.arm_index == arm_idx && prev.pat_index == pat_idx) {
            continue;
          }
          if (!reported_duplicate && cube.ExactEquals(prev.cube)) {
            ctx.Emit("ANL-CAS-003", DiagnosticSeverity::kWarning, kClauseCase, sym,
                     "redundant duplicate case item is unreachable", pat_loc);
            reported_duplicate = true;
          }
          if (check_overlap && !reported_overlap && prev.arm_index != arm_idx &&
              cube.Overlaps(prev.cube)) {
            ctx.Emit("ANL-CAS-001", DiagnosticSeverity::kWarning, kClauseCase, sym,
                     "overlapping case items in unique/unique0 case", pat_loc);
            reported_overlap = true;
          }
          if ((!check_overlap || reported_overlap) && reported_duplicate) {
            break;
          }
        }
        records.push_back(PatternCubeRecord{
            .cube = cube,
            .arm_index = arm_idx,
            .pat_index = pat_idx,
            .loc = pat_loc,
        });
        all_cubes.push_back(cube);
      }
    }
  }

  // Completeness check when qualified `unique`/`priority`, no `default` branch is present,
  // and all patterns are constant.
  if (!check_completeness || cs.kind == CaseKind::kCaseMatches || seen_default ||
      has_non_constant_pattern || sel.width == 0u || sel.width > 64u) {
    return;
  }

  // Known enum selector domain: check coverage over every declared enum member value.
  if (sel.enum_members != nullptr && !sel.enum_members->empty()) {
    size_t total_members = 0u;
    size_t covered_members = 0u;
    std::vector<CaseBitCube> seen_enum_vals;
    seen_enum_vals.reserve(sel.enum_members->size());
    for (const auto& [mname, mval] : *sel.enum_members) {
      (void)mname;
      const CaseBitCube mcube = MakeBitCube(mval, sel.width, CaseKind::kCase);
      bool already_counted = false;
      for (const CaseBitCube& prev : seen_enum_vals) {
        if (prev.ExactEquals(mcube)) {
          already_counted = true;
          break;
        }
      }
      if (already_counted) {
        continue;
      }
      seen_enum_vals.push_back(mcube);
      ++total_members;

      bool covered = false;
      for (const CaseBitCube& c : all_cubes) {
        if (c.Overlaps(mcube)) {
          covered = true;
          break;
        }
      }
      if (covered) {
        ++covered_members;
      }
    }
    if (covered_members < total_members) {
      ctx.Emit("ANL-CAS-002", DiagnosticSeverity::kWarning, kClauseCase, sym,
               sv::Format("incomplete unique/priority case statement missing default or uncovered "
                          "values ({}/{} enum members covered)",
                          covered_members, total_members),
               stmt_loc);
    }
    return;
  }

  // 4-state full coverage check when explicitly enabled on a 4-state selector.
  if (ctx.opts.Has(kFourStateCaseCoverage) && sel.four_state) {
    const uint64_t mask = DomainMask(sel.width);
    std::vector<Cube4> cubes4;
    cubes4.reserve(all_cubes.size());
    for (const CaseBitCube& c : all_cubes) {
      const uint64_t care = c.care_mask & mask;
      cubes4.push_back(Cube4{.care = care, .val = c.val_mask & care, .xz = c.xz_mask & care});
    }
    uint32_t steps = 0u;
    const auto complete4 =
        IsFourStateCompleteRec(std::move(cubes4), sel.width, steps, ctx.opts.max_case_steps);
    if (complete4.has_value() && !*complete4) {
      ctx.Emit("ANL-CAS-002", DiagnosticSeverity::kWarning, kClauseCase, sym,
               "incomplete unique/priority case statement missing default or uncovered values "
               "(4-state X/Z values uncovered)",
               stmt_loc);
    }
    return;
  }

  // Exact 2-state Shannon-expansion Decision DAG coverage check over [0, 2^W - 1].
  const auto covered = CountCovered2State(all_cubes, sel.width, ctx.opts.max_case_steps);
  if (covered.has_value() && *covered < U128::Pow2(sel.width)) {
    ctx.Emit("ANL-CAS-002", DiagnosticSeverity::kWarning, kClauseCase, sym,
             "incomplete unique/priority case statement missing default or uncovered values",
             stmt_loc);
  }
}

// =============================================================================
// Part 2: SVA Leading-Clock Inference Analyzer (IEEE 1800-2023 §16.14.6)
// =============================================================================

[[nodiscard]] bool HasEdgeEventControl(const EventControl& ev) noexcept {
  if (ev.is_star || ev.terms.empty()) {
    return false;
  }
  for (const EventTerm& term : ev.terms) {
    if (term.edge == EdgeKind::kPosedge || term.edge == EdgeKind::kNegedge ||
        term.edge == EdgeKind::kEdge) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] bool HasExplicitEventControl(const CompactOptional<EventControl>& ev) noexcept {
  return ev.has_value() && !(*ev).is_star && !(*ev).terms.empty();
}

[[nodiscard]] bool LocBeforeOrEqual(SourceLoc a, SourceLoc b) noexcept {
  if (a.line != b.line) {
    return a.line < b.line;
  }
  return a.column <= b.column;
}

[[nodiscard]] bool SpanContainsLoc(const SourceSpan& span, SourceLoc loc) noexcept {
  if (!span.IsKnown() || !span.end.IsKnown() || !loc.IsKnown()) {
    return false;
  }
  if (span.start.file != loc.file || span.end.file != loc.file) {
    return false;
  }
  return LocBeforeOrEqual(span.start, loc) && LocBeforeOrEqual(loc, span.end);
}

void CollectClockedProcSpans(const ProcessDecl& proc, std::vector<ClockedProcSpan>& out) {
  if (proc.kind != ProcessKind::kAlwaysFf && proc.kind != ProcessKind::kAlways) {
    return;
  }
  const Stmt* body = proc.body.get();
  if (body == nullptr) {
    return;
  }
  if (const auto* ev = std::get_if<EventCtrlStmt>(&body->node); ev != nullptr) {
    if (HasEdgeEventControl(ev->control)) {
      if (body->span.IsKnown() && body->span.end.IsKnown()) {
        out.push_back(ClockedProcSpan{.span = body->span});
      } else if (ev->body != nullptr && ev->body->span.IsKnown() && ev->body->span.end.IsKnown()) {
        out.push_back(ClockedProcSpan{.span = ev->body->span});
      }
    }
  }
}

[[nodiscard]] std::string_view ExtractCalleeName(const Expr* expr) noexcept {
  if (expr == nullptr) {
    return {};
  }
  if (const auto* id = std::get_if<IdentExpr>(&expr->node); id != nullptr) {
    return id->name;
  }
  if (const auto* call = std::get_if<CallExpr>(&expr->node); call != nullptr) {
    if (call->callee != nullptr) {
      if (const auto* id = std::get_if<IdentExpr>(&call->callee->node); id != nullptr) {
        return id->name;
      }
    }
  }
  return {};
}

[[nodiscard]] bool PropHasExplicitClock(
    const SvaPropertyExpr& prop,
    const std::unordered_map<std::string_view, const SvaNamedDecl*>& decls,
    std::unordered_set<std::string_view>& visited, uint32_t depth);

[[nodiscard]] bool SeqExprHasNamedClock(
    const SvaSeqExpr* seq, const std::unordered_map<std::string_view, const SvaNamedDecl*>& decls,
    std::unordered_set<std::string_view>& visited, uint32_t depth) {
  if (seq == nullptr || depth >= kMaxSvaRefDepth) {
    return false;
  }
  switch (seq->kind) {
    case SvaSeqExpr::Kind::kBool: {
      const std::string_view name = ExtractCalleeName(seq->expr.get());
      if (name.empty() || visited.contains(name)) {
        return false;
      }
      if (const auto it = decls.find(name); it != decls.end() && it->second != nullptr) {
        visited.insert(name);
        return PropHasExplicitClock(it->second->body, decls, visited, depth + 1u);
      }
      return false;
    }
    case SvaSeqExpr::Kind::kConcat:
    case SvaSeqExpr::Kind::kRepeat:
    case SvaSeqExpr::Kind::kMatchItem:
      return SeqExprHasNamedClock(seq->lhs.get(), decls, visited, depth + 1u) ||
             (seq->lhs == nullptr &&
              SeqExprHasNamedClock(seq->rhs.get(), decls, visited, depth + 1u));
    case SvaSeqExpr::Kind::kThroughout:
      return SeqExprHasNamedClock(seq->rhs.get(), decls, visited, depth + 1u);
    case SvaSeqExpr::Kind::kIntersect:
    case SvaSeqExpr::Kind::kWithin:
    case SvaSeqExpr::Kind::kAnd:
    case SvaSeqExpr::Kind::kOr:
      return SeqExprHasNamedClock(seq->lhs.get(), decls, visited, depth + 1u) ||
             SeqExprHasNamedClock(seq->rhs.get(), decls, visited, depth + 1u);
    case SvaSeqExpr::Kind::kClocked:
      return true;
  }
  return false;
}

[[nodiscard]] bool PropAstHasNamedClock(
    const SvaPropExpr* prop, const std::unordered_map<std::string_view, const SvaNamedDecl*>& decls,
    std::unordered_set<std::string_view>& visited, uint32_t depth) {
  if (prop == nullptr || depth >= kMaxSvaRefDepth) {
    return false;
  }
  switch (prop->kind) {
    case SvaPropExpr::Kind::kSequence:
      return SeqExprHasNamedClock(prop->seq.get(), decls, visited, depth + 1u);
    case SvaPropExpr::Kind::kOverlapImpl:
    case SvaPropExpr::Kind::kNonOverlapImpl:
      return SeqExprHasNamedClock(prop->seq.get(), decls, visited, depth + 1u) ||
             PropAstHasNamedClock(prop->rhs.get(), decls, visited, depth + 1u);
    case SvaPropExpr::Kind::kNot:
    case SvaPropExpr::Kind::kNexttime:
    case SvaPropExpr::Kind::kSNexttime:
    case SvaPropExpr::Kind::kAcceptOn:
    case SvaPropExpr::Kind::kRejectOn:
    case SvaPropExpr::Kind::kSyncAcceptOn:
    case SvaPropExpr::Kind::kSyncRejectOn:
    case SvaPropExpr::Kind::kAlways:
    case SvaPropExpr::Kind::kSAlways:
    case SvaPropExpr::Kind::kSEventually:
    case SvaPropExpr::Kind::kEventually:
      return PropAstHasNamedClock(prop->lhs.get(), decls, visited, depth + 1u);
    case SvaPropExpr::Kind::kAnd:
    case SvaPropExpr::Kind::kOr:
    case SvaPropExpr::Kind::kIff:
    case SvaPropExpr::Kind::kImplies:
    case SvaPropExpr::Kind::kIfElse:
    case SvaPropExpr::Kind::kUntil:
    case SvaPropExpr::Kind::kSUntil:
    case SvaPropExpr::Kind::kUntilWith:
    case SvaPropExpr::Kind::kSUntilWith:
      return PropAstHasNamedClock(prop->lhs.get(), decls, visited, depth + 1u) ||
             PropAstHasNamedClock(prop->rhs.get(), decls, visited, depth + 1u);
    case SvaPropExpr::Kind::kClocked:
      return true;
  }
  return false;
}

[[nodiscard]] bool PropHasExplicitClock(
    const SvaPropertyExpr& prop,
    const std::unordered_map<std::string_view, const SvaNamedDecl*>& decls,
    std::unordered_set<std::string_view>& visited, uint32_t depth) {
  if (depth >= kMaxSvaRefDepth) {
    return false;
  }
  if (HasExplicitEventControl(prop.clock_event)) {
    return true;
  }
  if (!prop.ref_name.empty()) {
    const std::string_view ref(prop.ref_name.c_str(), prop.ref_name.size());
    if (!visited.contains(ref)) {
      if (const auto it = decls.find(ref); it != decls.end() && it->second != nullptr) {
        visited.insert(ref);
        if (PropHasExplicitClock(it->second->body, decls, visited, depth + 1u)) {
          return true;
        }
      }
    }
  }
  if (!prop.antecedent.empty() && !prop.antecedent[0].seq_ref.empty()) {
    const std::string_view sref = prop.antecedent[0].seq_ref;
    if (!visited.contains(sref)) {
      if (const auto it = decls.find(sref); it != decls.end() && it->second != nullptr) {
        visited.insert(sref);
        if (PropHasExplicitClock(it->second->body, decls, visited, depth + 1u)) {
          return true;
        }
      }
    }
  }
  if (prop.root_prop != nullptr &&
      PropAstHasNamedClock(prop.root_prop.get(), decls, visited, depth + 1u)) {
    return true;
  }
  if (prop.root_seq != nullptr &&
      SeqExprHasNamedClock(prop.root_seq.get(), decls, visited, depth + 1u)) {
    return true;
  }
  return false;
}

[[nodiscard]] std::string_view AssertKindName(ConcurrentAssertDecl::Kind kind) noexcept {
  switch (kind) {
    case ConcurrentAssertDecl::Kind::kAssert:
      return "assert property";
    case ConcurrentAssertDecl::Kind::kAssume:
      return "assume property";
    case ConcurrentAssertDecl::Kind::kCover:
      return "cover property";
    case ConcurrentAssertDecl::Kind::kRestrict:
      return "restrict property";
  }
  return "assert property";
}

void AnalyzeConcurrentAssertions(InstanceContext& ctx) {
  for (const ConcurrentAssertDecl* ca : ctx.inst.concurrent_asserts) {
    if (IsCancelled(ctx.opts)) {
      return;
    }
    if (ca == nullptr) {
      continue;
    }
    ++ctx.summary.assertions;

    // IEEE 1800-2023 §16.14.6 leading-clock precedence:
    // (1) Explicit clocking event on the assertion or referenced property/sequence.
    std::unordered_set<std::string_view> visited;
    bool has_clock = PropHasExplicitClock(ca->prop, ctx.sva_decls, visited, 0u);

    // (2) Enclosing procedural `always_ff`/`always` edge event control.
    if (!has_clock && ca->loc.IsKnown()) {
      for (const ClockedProcSpan& ps : ctx.clocked_proc_spans) {
        if (SpanContainsLoc(ps.span, ca->loc)) {
          has_clock = true;
          break;
        }
      }
    }

    // (3) `default clocking` declaration in enclosing scope.
    if (!has_clock && ctx.has_default_clocking) {
      has_clock = true;
    }

    if (has_clock) {
      ++ctx.summary.inferred_clocks;
    } else {
      const std::string sym =
          ca->label.empty() ? std::string("<anonymous>") : std::string(ca->label.c_str());
      ctx.Emit("ANL-CLK-001", DiagnosticSeverity::kWarning, kClauseClock, sym,
               sv::Format("no leading clock could be inferred for concurrent {} (no explicit "
                          "clocking event, enclosing procedural edge clock, or default clocking)",
                          AssertKindName(ca->kind)),
               ca->loc);
    }
  }
}

// =============================================================================
// Part 3: Tautological & Impossible Comparison Analyzer (IEEE 1800-2023 §11.4.4)
// =============================================================================

struct LiteralConstInfo {
  uint64_t u64_val = 0u;
  bool exceeds_u64 = false;  ///< Known positive value >= 2^64.
};

[[nodiscard]] std::optional<LiteralConstInfo> ExtractIntLiteralConst(const Expr* expr) {
  if (expr == nullptr) {
    return std::nullopt;
  }
  const Expr* inner = expr;
  while (inner != nullptr) {
    const auto* u = std::get_if<UnaryExpr>(&inner->node);
    if (u == nullptr || u->op != UnaryOp::kPlus) {
      break;
    }
    inner = u->operand.get();
  }
  if (inner == nullptr) {
    return std::nullopt;
  }
  const auto* lit = std::get_if<IntLiteralExpr>(&inner->node);
  if (lit == nullptr) {
    return std::nullopt;
  }
  const auto lv = Logic4::ParseSvLiteral(lit->raw);
  if (!lv.has_value() || !lv->IsKnown()) {
    return std::nullopt;
  }
  if (const auto u = lv->ToU64(); u.has_value()) {
    return LiteralConstInfo{.u64_val = *u, .exceeds_u64 = false};
  }
  // Known value with non-zero bits at position >= 64: strictly greater than 2^63 - 1.
  return LiteralConstInfo{.u64_val = 0u, .exceeds_u64 = true};
}

[[nodiscard]] bool IsComparisonOp(BinaryOp op) noexcept {
  switch (op) {
    case BinaryOp::kEq:
    case BinaryOp::kNeq:
    case BinaryOp::kLt:
    case BinaryOp::kLe:
    case BinaryOp::kGt:
    case BinaryOp::kGe:
      return true;
    default:
      return false;
  }
}

[[nodiscard]] BinaryOp FlipComparisonOp(BinaryOp op) noexcept {
  switch (op) {
    case BinaryOp::kLt:
      return BinaryOp::kGt;
    case BinaryOp::kLe:
      return BinaryOp::kGe;
    case BinaryOp::kGt:
      return BinaryOp::kLt;
    case BinaryOp::kGe:
      return BinaryOp::kLe;
    case BinaryOp::kEq:
    case BinaryOp::kNeq:
    default:
      return op;
  }
}

[[nodiscard]] std::string_view ComparisonOpText(BinaryOp op) noexcept {
  switch (op) {
    case BinaryOp::kEq:
      return "==";
    case BinaryOp::kNeq:
      return "!=";
    case BinaryOp::kLt:
      return "<";
    case BinaryOp::kLe:
      return "<=";
    case BinaryOp::kGt:
      return ">";
    case BinaryOp::kGe:
      return ">=";
    default:
      return "?";
  }
}

void CheckComparisonExpr(const BinaryExpr& bin, SourceLoc loc, const InstanceContext& ctx) {
  if (!IsComparisonOp(bin.op) || bin.lhs == nullptr || bin.rhs == nullptr) {
    return;
  }

  const sema::ElaboratedSignal* sig = nullptr;
  std::optional<LiteralConstInfo> lit;
  BinaryOp norm_op = bin.op;

  if (const auto* lhs_id = std::get_if<IdentExpr>(&bin.lhs->node); lhs_id != nullptr) {
    sig = ctx.LookupSignal(lhs_id->name);
    if (sig != nullptr) {
      lit = ExtractIntLiteralConst(bin.rhs.get());
    }
  }
  if ((sig == nullptr || !lit.has_value())) {
    if (const auto* rhs_id = std::get_if<IdentExpr>(&bin.rhs->node); rhs_id != nullptr) {
      const sema::ElaboratedSignal* rhs_sig = ctx.LookupSignal(rhs_id->name);
      if (rhs_sig != nullptr) {
        const auto lhs_lit = ExtractIntLiteralConst(bin.lhs.get());
        if (lhs_lit.has_value()) {
          sig = rhs_sig;
          lit = lhs_lit;
          norm_op = FlipComparisonOp(bin.op);
        }
      }
    }
  }

  if (sig == nullptr || !lit.has_value() || !IsIntegralSignal(*sig)) {
    return;
  }
  if (sig->type.is_signed) {
    return;
  }

  const uint32_t width = sig->type.width;
  if (!lit->exceeds_u64 && lit->u64_val == 0u) {
    if (norm_op == BinaryOp::kLt) {
      ctx.Emit("ANL-CMP-001", DiagnosticSeverity::kWarning, kClauseCompare, sig->name,
               sv::Format("unsigned {}-bit signal '{}' < 0 is always false", width, sig->name),
               loc);
      return;
    }
    if (norm_op == BinaryOp::kGe) {
      ctx.Emit("ANL-CMP-001", DiagnosticSeverity::kWarning, kClauseCompare, sig->name,
               sv::Format("unsigned {}-bit signal '{}' >= 0 is always true", width, sig->name),
               loc);
      return;
    }
  }

  if (width >= 1u && width <= 63u &&
      (norm_op == BinaryOp::kEq || norm_op == BinaryOp::kNeq || norm_op == BinaryOp::kGt ||
       norm_op == BinaryOp::kGe)) {
    const uint64_t max_val = (uint64_t{1u} << width) - 1u;
    if (lit->exceeds_u64 || lit->u64_val > max_val) {
      const std::string_view outcome = (norm_op == BinaryOp::kNeq) ? "always true" : "always false";
      if (lit->exceeds_u64) {
        ctx.Emit("ANL-CMP-002", DiagnosticSeverity::kWarning, kClauseCompare, sig->name,
                 sv::Format("unsigned {}-bit signal '{}' {} constant exceeding 2^{}-1 ({}) is {}",
                            width, sig->name, ComparisonOpText(norm_op), width, max_val, outcome),
                 loc);
      } else {
        ctx.Emit(
            "ANL-CMP-002", DiagnosticSeverity::kWarning, kClauseCompare, sig->name,
            sv::Format("unsigned {}-bit signal '{}' {} {} exceeds maximum value {} and is {}",
                       width, sig->name, ComparisonOpText(norm_op), lit->u64_val, max_val, outcome),
            loc);
      }
    }
  }
}

void WalkExprForCompare(const Expr* expr, const InstanceContext& ctx) {
  if (expr == nullptr || IsCancelled(ctx.opts)) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BinaryExpr>) {
          CheckComparisonExpr(node, expr->loc, ctx);
          WalkExprForCompare(node.lhs.get(), ctx);
          WalkExprForCompare(node.rhs.get(), ctx);
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          WalkExprForCompare(node.operand.get(), ctx);
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          WalkExprForCompare(node.cond.get(), ctx);
          WalkExprForCompare(node.then_expr.get(), ctx);
          WalkExprForCompare(node.else_expr.get(), ctx);
        } else if constexpr (std::is_same_v<T, MemberExpr>) {
          WalkExprForCompare(node.base.get(), ctx);
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          WalkExprForCompare(node.base.get(), ctx);
          WalkExprForCompare(node.index.get(), ctx);
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          WalkExprForCompare(node.base.get(), ctx);
          WalkExprForCompare(node.lhs.get(), ctx);
          WalkExprForCompare(node.rhs.get(), ctx);
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          for (const ExprPtr& el : node.elements) {
            WalkExprForCompare(el.get(), ctx);
          }
        } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
          WalkExprForCompare(node.count.get(), ctx);
          for (const ExprPtr& el : node.elements) {
            WalkExprForCompare(el.get(), ctx);
          }
        } else if constexpr (std::is_same_v<T, AssignPatternExpr>) {
          WalkExprForCompare(node.size_expr.get(), ctx);
          for (const syntax::PatternItem& pi : node.items) {
            WalkExprForCompare(pi.value.get(), ctx);
          }
        } else if constexpr (std::is_same_v<T, InsideExpr>) {
          WalkExprForCompare(node.value.get(), ctx);
          for (const syntax::InsideRange& r : node.ranges) {
            WalkExprForCompare(r.low.get(), ctx);
            WalkExprForCompare(r.high.get(), ctx);
          }
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          WalkExprForCompare(node.callee.get(), ctx);
          for (const ExprPtr& arg : node.args) {
            WalkExprForCompare(arg.get(), ctx);
          }
          WalkExprForCompare(node.array_with_expr.get(), ctx);
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          WalkExprForCompare(node.width_expr.get(), ctx);
          WalkExprForCompare(node.operand.get(), ctx);
        } else if constexpr (std::is_same_v<T, NewExpr>) {
          WalkExprForCompare(node.array_size.get(), ctx);
          for (const ExprPtr& arg : node.args) {
            WalkExprForCompare(arg.get(), ctx);
          }
        } else if constexpr (std::is_same_v<T, TaggedExpr>) {
          WalkExprForCompare(node.value.get(), ctx);
        } else if constexpr (std::is_same_v<T, MatchesExpr>) {
          WalkExprForCompare(node.expr.get(), ctx);
          WalkExprForCompare(node.literal_pat.get(), ctx);
        } else if constexpr (std::is_same_v<T, StreamExpr>) {
          WalkExprForCompare(node.slice_expr.get(), ctx);
          for (const ExprPtr& el : node.elements) {
            WalkExprForCompare(el.get(), ctx);
          }
        } else if constexpr (std::is_same_v<T, AssignExpr>) {
          WalkExprForCompare(node.lhs.get(), ctx);
          WalkExprForCompare(node.rhs.get(), ctx);
        } else if constexpr (std::is_same_v<T, IntLiteralExpr> ||
                             std::is_same_v<T, RealLiteralExpr> ||
                             std::is_same_v<T, TimeLiteralExpr> ||
                             std::is_same_v<T, StringLiteralExpr> ||
                             std::is_same_v<T, DollarExpr> || std::is_same_v<T, NullExpr> ||
                             std::is_same_v<T, ThisExpr> || std::is_same_v<T, SuperExpr> ||
                             std::is_same_v<T, IdentExpr> || std::is_same_v<T, TypeArgExpr>) {
          // Leaf expression nodes.
        }
      },
      expr->node);
}

// =============================================================================
// Recursive Statement Walker (drives Part 1 & Part 3 over `inst.processes`)
// =============================================================================

void WalkStmt(const Stmt* stmt, InstanceContext& ctx) {
  if (stmt == nullptr || IsCancelled(ctx.opts)) {
    return;
  }
  const bool run_case = ctx.opts.Has(kCaseDecision);
  const bool run_cmp = ctx.opts.Has(kAssertionAndCompare);

  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockStmt>) {
          LocalScopeGuard guard(ctx.shadowed_locals);
          for (const VarDecl& lv : node.local_vars) {
            if (run_cmp) {
              WalkExprForCompare(lv.init.get(), ctx);
            }
            ctx.shadowed_locals.push_back(lv.name);
          }
          for (const StmtPtr& s : node.stmts) {
            WalkStmt(s.get(), ctx);
          }
        } else if constexpr (std::is_same_v<T, ForkStmt>) {
          LocalScopeGuard guard(ctx.shadowed_locals);
          for (const VarDecl& lv : node.locals) {
            if (run_cmp) {
              WalkExprForCompare(lv.init.get(), ctx);
            }
            ctx.shadowed_locals.push_back(lv.name);
          }
          for (const StmtPtr& b : node.branches) {
            WalkStmt(b.get(), ctx);
          }
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
          if (run_cmp) {
            WalkExprForCompare(node.lhs.get(), ctx);
            WalkExprForCompare(node.rhs.get(), ctx);
            WalkExprForCompare(node.intra_delay.get(), ctx);
            WalkExprForCompare(node.intra_cycle_delay.get(), ctx);
          }
        } else if constexpr (std::is_same_v<T, ForceReleaseStmt>) {
          if (run_cmp) {
            WalkExprForCompare(node.lhs.get(), ctx);
            WalkExprForCompare(node.rhs.get(), ctx);
          }
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
          if (run_cmp) {
            WalkExprForCompare(node.expr.get(), ctx);
          }
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          if (run_cmp) {
            WalkExprForCompare(node.cond.get(), ctx);
          }
          WalkStmt(node.then_branch.get(), ctx);
          WalkStmt(node.else_branch.get(), ctx);
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          if (run_case) {
            AnalyzeCaseStmt(node, stmt->loc, ctx);
          }
          if (run_cmp) {
            WalkExprForCompare(node.selector.get(), ctx);
          }
          for (const CaseItem& item : node.items) {
            if (run_cmp) {
              for (const ExprPtr& pat : item.patterns) {
                WalkExprForCompare(pat.get(), ctx);
              }
            }
            WalkStmt(item.body.get(), ctx);
          }
        } else if constexpr (std::is_same_v<T, ForStmt>) {
          LocalScopeGuard guard(ctx.shadowed_locals);
          for (const VarDecl& iv : node.init_vars) {
            if (run_cmp) {
              WalkExprForCompare(iv.init.get(), ctx);
            }
            ctx.shadowed_locals.push_back(iv.name);
          }
          for (const StmtPtr& s : node.init_stmts) {
            WalkStmt(s.get(), ctx);
          }
          if (run_cmp) {
            WalkExprForCompare(node.cond.get(), ctx);
          }
          for (const StmtPtr& s : node.step_stmts) {
            WalkStmt(s.get(), ctx);
          }
          WalkStmt(node.body.get(), ctx);
        } else if constexpr (std::is_same_v<T, ForeachStmt>) {
          if (run_cmp) {
            WalkExprForCompare(node.array_expr.get(), ctx);
          }
          LocalScopeGuard guard(ctx.shadowed_locals);
          for (const std::string& lv : node.loop_vars) {
            ctx.shadowed_locals.push_back(lv);
          }
          WalkStmt(node.body.get(), ctx);
        } else if constexpr (std::is_same_v<T, WhileStmt>) {
          if (run_cmp) {
            WalkExprForCompare(node.cond.get(), ctx);
          }
          WalkStmt(node.body.get(), ctx);
        } else if constexpr (std::is_same_v<T, RepeatStmt>) {
          if (run_cmp) {
            WalkExprForCompare(node.count.get(), ctx);
          }
          WalkStmt(node.body.get(), ctx);
        } else if constexpr (std::is_same_v<T, ForeverStmt>) {
          WalkStmt(node.body.get(), ctx);
        } else if constexpr (std::is_same_v<T, DelayStmt>) {
          if (run_cmp) {
            WalkExprForCompare(node.delay.get(), ctx);
          }
          WalkStmt(node.body.get(), ctx);
        } else if constexpr (std::is_same_v<T, EventCtrlStmt>) {
          WalkStmt(node.body.get(), ctx);
        } else if constexpr (std::is_same_v<T, WaitStmt>) {
          if (run_cmp) {
            WalkExprForCompare(node.cond.get(), ctx);
          }
          WalkStmt(node.body.get(), ctx);
        } else if constexpr (std::is_same_v<T, WaitOrderStmt>) {
          if (run_cmp) {
            for (const syntax::ExprPtr& ev : node.events) {
              WalkExprForCompare(ev.get(), ctx);
            }
          }
          WalkStmt(node.pass_stmt.get(), ctx);
          WalkStmt(node.fail_stmt.get(), ctx);
        } else if constexpr (std::is_same_v<T, ExpectStmt>) {
          WalkStmt(node.pass_stmt.get(), ctx);
          WalkStmt(node.fail_stmt.get(), ctx);
        } else if constexpr (std::is_same_v<T, CheckerInstStmt>) {
          if (run_cmp) {
            for (const auto& [_, pe] : node.port_conns) {
              WalkExprForCompare(pe.get(), ctx);
            }
          }
        } else if constexpr (std::is_same_v<T, TriggerStmt>) {
          if (run_cmp) {
            WalkExprForCompare(node.delay.get(), ctx);
            WalkExprForCompare(node.event_expr.get(), ctx);
          }
        } else if constexpr (std::is_same_v<T, CycleDelayStmt>) {
          if (run_cmp) {
            WalkExprForCompare(node.cycles.get(), ctx);
          }
          WalkStmt(node.body.get(), ctx);
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
          if (run_cmp) {
            WalkExprForCompare(node.value.get(), ctx);
          }
        } else if constexpr (std::is_same_v<T, ImmediateAssertStmt>) {
          if (run_cmp) {
            WalkExprForCompare(node.cond.get(), ctx);
          }
          WalkStmt(node.pass_stmt.get(), ctx);
          WalkStmt(node.fail_stmt.get(), ctx);
        } else if constexpr (std::is_same_v<T, EmptyStmt> || std::is_same_v<T, DisableStmt> ||
                             std::is_same_v<T, BreakStmt> || std::is_same_v<T, ContinueStmt>) {
          // Leaf statements with no nested case/comparison nodes.
        }
      },
      stmt->node);
}

}  // namespace

InstanceCaseAssertSummary AnalyzeInstanceCaseAndAssert(const sema::ElaboratedInstance& inst,
                                                       const AnalysisOptions& opts,
                                                       std::vector<AnalysisFinding>& findings) {
  InstanceCaseAssertSummary summary{};
  summary.instance_path = inst.full_path;

  if (IsCancelled(opts)) {
    return summary;
  }
  const bool run_case = opts.Has(kCaseDecision);
  const bool run_assert_cmp = opts.Has(kAssertionAndCompare);
  if (!run_case && !run_assert_cmp) {
    return summary;
  }

  InstanceContext ctx{
      .inst = inst,
      .opts = opts,
      .signals = {},
      .sva_decls = {},
      .clocked_proc_spans = {},
      .has_default_clocking = false,
      .active_gen_ctx = nullptr,
      .shadowed_locals = {},
      .findings = findings,
      .summary = summary,
  };

  ctx.signals.reserve(inst.ports.size() + inst.signals.size());
  for (const sema::ElaboratedSignal& p : inst.ports) {
    ctx.signals.emplace(p.name, &p);
  }
  for (const sema::ElaboratedSignal& s : inst.signals) {
    ctx.signals.emplace(s.name, &s);
  }

  if (run_assert_cmp) {
    ctx.sva_decls.reserve(inst.sva_decls.size());
    for (const SvaNamedDecl* sd : inst.sva_decls) {
      if (sd != nullptr && !sd->name.empty()) {
        ctx.sva_decls.emplace(sd->name, sd);
      }
    }
    for (const ClockingDecl* cb : inst.clockings) {
      if (cb != nullptr && cb->is_default) {
        ctx.has_default_clocking = true;
        break;
      }
    }
    for (const ProcessDecl* proc : inst.processes) {
      if (proc != nullptr) {
        CollectClockedProcSpans(*proc, ctx.clocked_proc_spans);
      }
    }
    AnalyzeConcurrentAssertions(ctx);
  }

  // Walk procedural blocks for Part 1 (case decisions) and Part 3 (comparisons).
  for (size_t i = 0u; i < inst.processes.size(); ++i) {
    if (IsCancelled(opts)) {
      return summary;
    }
    const ProcessDecl* proc = inst.processes[i];
    if (proc == nullptr) {
      continue;
    }
    ctx.active_gen_ctx =
        (i < inst.process_gen_ctxs.size()) ? inst.process_gen_ctxs[i].get() : nullptr;
    WalkStmt(proc->body.get(), ctx);
  }
  ctx.active_gen_ctx = nullptr;

  // Walk continuous assignments for Part 3 (tautological/impossible comparisons).
  if (run_assert_cmp) {
    for (size_t i = 0u; i < inst.assigns.size(); ++i) {
      if (IsCancelled(opts)) {
        return summary;
      }
      const ContinuousAssignDecl* ca = inst.assigns[i];
      if (ca == nullptr) {
        continue;
      }
      ctx.active_gen_ctx =
          (i < inst.assign_gen_ctxs.size()) ? inst.assign_gen_ctxs[i].get() : nullptr;
      WalkExprForCompare(ca->lhs.get(), ctx);
      WalkExprForCompare(ca->rhs.get(), ctx);
      WalkExprForCompare(ca->delay.get(), ctx);
    }
    ctx.active_gen_ctx = nullptr;
  }

  return summary;
}

}  // namespace sv::analysis
