/// @file
/// @brief Bit-level multi-driver, mixed procedural/continuous, and net-type conflict analyzer.
///
/// Invariant: tracks bit-range intervals per signal across continuous assigns, processes, and child
/// ports.

// =============================================================================
// driver_tracker.cpp — Longest Static Prefix Bit-Range Driver Tracker
// =============================================================================
//
// Implements `sv::analysis::AnalyzeInstanceDrivers` via a Disjoint Bit-Interval
// Map and recursive IEEE 1800-2023 §11.5.3 Longest Static Prefix extractor.
// =============================================================================

#include "sv/analysis/driver_tracker.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "sv/base/logic4.hpp"
#include "sv/syntax/ast.hpp"

namespace sv::analysis {

namespace {

constexpr uint32_t kMaxConstEvalDepth = 64u;
constexpr int64_t kMaxUnpackedSliceExpansion = 256;

[[nodiscard]] bool FieldPathOverlaps(std::string_view a, std::string_view b) noexcept {
  if (a.empty() || b.empty() || a == b) {
    return true;
  }
  if (a.size() < b.size() && b.starts_with(a) && (b[a.size()] == '.' || b[a.size()] == '[')) {
    return true;
  }
  if (b.size() < a.size() && a.starts_with(b) && (a[b.size()] == '.' || a[b.size()] == '[')) {
    return true;
  }
  return false;
}

[[nodiscard]] bool IsStrictFieldPrefix(std::string_view prefix, std::string_view full) noexcept {
  if (prefix.size() >= full.size()) {
    return false;
  }
  if (prefix.empty()) {
    return true;
  }
  return full.starts_with(prefix) && (full[prefix.size()] == '.' || full[prefix.size()] == '[');
}

[[nodiscard]] bool IsProcedural(DriverKind kind) noexcept {
  switch (kind) {
    case DriverKind::kAlwaysComb:
    case DriverKind::kAlwaysFf:
    case DriverKind::kAlwaysLatch:
    case DriverKind::kAlwaysLegacy:
    case DriverKind::kInitial:
      return true;
    case DriverKind::kContinuousAssign:
    case DriverKind::kChildPortOutput:
      return false;
  }
  return false;
}

[[nodiscard]] std::optional<DriverKind> ProcessKindToDriverKind(syntax::ProcessKind kind) noexcept {
  switch (kind) {
    case syntax::ProcessKind::kAlwaysComb:
      return DriverKind::kAlwaysComb;
    case syntax::ProcessKind::kAlwaysFf:
      return DriverKind::kAlwaysFf;
    case syntax::ProcessKind::kAlwaysLatch:
      return DriverKind::kAlwaysLatch;
    case syntax::ProcessKind::kAlways:
      return DriverKind::kAlwaysLegacy;
    case syntax::ProcessKind::kInitial:
      return DriverKind::kInitial;
    case syntax::ProcessKind::kFinal:
      return std::nullopt;
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<int64_t> Logic4ToI64(const Logic4& val) noexcept {
  if (!val.IsKnown() || val.Width() > 64u) {
    return std::nullopt;
  }
  const std::optional<uint64_t> raw = val.ToU64();
  if (!raw.has_value()) {
    return std::nullopt;
  }
  uint64_t bits = *raw;
  if (val.IsSigned() && val.Width() > 0u && val.Width() < 64u) {
    const uint64_t sign_bit = uint64_t{1} << (val.Width() - 1u);
    if ((bits & sign_bit) != 0u) {
      bits |= (~uint64_t{0} << val.Width());
    }
  }
  return static_cast<int64_t>(bits);
}

[[nodiscard]] std::optional<int64_t> ConstValueToI64(const sema::ConstValue& cv) noexcept {
  if (const auto* l4 = std::get_if<Logic4>(&cv); l4 != nullptr) {
    return Logic4ToI64(*l4);
  }
  return std::nullopt;
}

[[nodiscard]] int64_t SafeAdd(int64_t a, int64_t b) noexcept {
  return static_cast<int64_t>(static_cast<uint64_t>(a) + static_cast<uint64_t>(b));
}

[[nodiscard]] int64_t SafeSub(int64_t a, int64_t b) noexcept {
  return static_cast<int64_t>(static_cast<uint64_t>(a) - static_cast<uint64_t>(b));
}

[[nodiscard]] int64_t SafeMul(int64_t a, int64_t b) noexcept {
  return static_cast<int64_t>(static_cast<uint64_t>(a) * static_cast<uint64_t>(b));
}

[[nodiscard]] int64_t SafeNeg(int64_t a) noexcept {
  return static_cast<int64_t>(uint64_t{0} - static_cast<uint64_t>(a));
}

[[nodiscard]] std::optional<int64_t> SafePow(int64_t base, int64_t exp) noexcept {
  if (exp < 0) {
    if (base == 0) {
      return std::nullopt;
    }
    if (base == 1) {
      return 1;
    }
    if (base == -1) {
      return (exp % 2 == 0) ? 1 : -1;
    }
    return 0;
  }
  if (exp > 62) {
    if (base == 0) {
      return 0;
    }
    if (base == 1) {
      return 1;
    }
    if (base == -1) {
      return (exp % 2 == 0) ? 1 : -1;
    }
    return std::nullopt;
  }
  uint64_t result = 1u;
  auto cur = static_cast<uint64_t>(base);
  auto e = static_cast<uint64_t>(exp);
  while (e > 0u) {
    if ((e & 1u) != 0u) {
      result *= cur;
    }
    cur *= cur;
    e >>= 1u;
  }
  return static_cast<int64_t>(result);
}

[[nodiscard]] int64_t PackedDimStride(const std::vector<std::pair<int32_t, int32_t>>& dims,
                                      size_t dim_idx) noexcept {
  int64_t stride = 1;
  for (size_t i = dim_idx + 1u; i < dims.size(); ++i) {
    const int64_t msb = dims[i].first;
    const int64_t lsb = dims[i].second;
    const int64_t span = (msb >= lsb) ? (msb - lsb + 1) : (lsb - msb + 1);
    if (span <= 0) {
      return 0;
    }
    stride = SafeMul(stride, span);
  }
  return stride;
}

[[nodiscard]] const sema::ResolvedStructField* FindStructField(
    const std::vector<sema::ResolvedStructField>* fields, std::string_view name) noexcept {
  if (fields == nullptr) {
    return nullptr;
  }
  for (const sema::ResolvedStructField& f : *fields) {
    if (f.name == name) {
      return &f;
    }
  }
  return nullptr;
}

struct SelectStep {
  enum class Kind : uint8_t {
    kMember,
    kIndex,
    kSlice,
  };
  Kind kind = Kind::kMember;
  const syntax::Expr* node = nullptr;
};

/// Collects all module-level signal drivers from an `ElaboratedInstance`.
class DriverCollector {
 public:
  DriverCollector(const sema::ElaboratedInstance& inst, const AnalysisOptions& opts,
                  std::vector<DriverRecord>& out_drivers)
      : inst_(inst), opts_(opts), drivers_(out_drivers) {
    signals_.reserve(inst_.ports.size() + inst_.signals.size());
    for (const sema::ElaboratedSignal& p : inst_.ports) {
      signals_.insert_or_assign(p.name, &p);
    }
    for (const sema::ElaboratedSignal& s : inst_.signals) {
      signals_.insert_or_assign(s.name, &s);
    }
    subprograms_.reserve(inst_.subprograms.size());
    for (const syntax::SubprogramDecl* sub : inst_.subprograms) {
      if (sub != nullptr && !sub->name.empty()) {
        subprograms_.insert_or_assign(sub->name, sub);
      }
    }
  }

  [[nodiscard]] const sema::ElaboratedSignal* FindSignalExact(std::string_view name) const {
    const auto it = signals_.find(name);
    return it == signals_.end() ? nullptr : it->second;
  }

  void CollectAll() {
    if (IsCancelled()) {
      return;
    }
    CollectContinuousAssigns();
    if (IsCancelled()) {
      return;
    }
    CollectProcesses();
    if (IsCancelled()) {
      return;
    }
    CollectChildPortOutputs();
  }

 private:
  [[nodiscard]] bool IsCancelled() const noexcept {
    return opts_.cancel != nullptr && opts_.cancel->IsCancelled();
  }

  [[nodiscard]] uint32_t AllocDriverId() noexcept { return next_driver_id_++; }

  [[nodiscard]] bool IsLocalShadowed(std::string_view name) const {
    for (const auto& scope : std::views::reverse(local_scopes_)) {
      if (scope.contains(name)) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] const sema::ElaboratedSignal* ResolveModuleSignal(
      std::string_view name, const sema::GenerateContext* gen_ctx) const {
    if (name.empty() || IsLocalShadowed(name)) {
      return nullptr;
    }
    if (gen_ctx != nullptr && !gen_ctx->prefix.empty()) {
      std::string prefixed;
      prefixed.reserve(gen_ctx->prefix.size() + 1u + name.size());
      prefixed.append(gen_ctx->prefix);
      prefixed.push_back('.');
      prefixed.append(name);
      if (const auto it = signals_.find(prefixed); it != signals_.end()) {
        return it->second;
      }
    }
    if (const auto it = signals_.find(name); it != signals_.end()) {
      return it->second;
    }
    return nullptr;
  }

  [[nodiscard]] std::optional<int64_t> EvalConstInt(const syntax::Expr* expr,
                                                    const sema::GenerateContext* gen_ctx,
                                                    uint32_t depth = 0u) const {
    if (expr == nullptr || depth > kMaxConstEvalDepth) {
      return std::nullopt;
    }
    return std::visit(
        [&](const auto& node) -> std::optional<int64_t> {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, syntax::IntLiteralExpr>) {
            const std::optional<Logic4> parsed = Logic4::ParseSvLiteral(node.raw);
            return parsed.has_value() ? Logic4ToI64(*parsed) : std::nullopt;
          } else if constexpr (std::is_same_v<T, syntax::IdentExpr>) {
            if (IsLocalShadowed(node.name)) {
              return std::nullopt;
            }
            if (gen_ctx != nullptr) {
              if (const auto git = gen_ctx->params.find(node.name); git != gen_ctx->params.end()) {
                return ConstValueToI64(git->second);
              }
            }
            if (const auto pit = inst_.params.find(node.name); pit != inst_.params.end()) {
              return ConstValueToI64(pit->second);
            }
            if (const auto eit = inst_.enum_constants.find(node.name);
                eit != inst_.enum_constants.end()) {
              return Logic4ToI64(eit->second);
            }
            if (!node.package_scope.empty()) {
              std::string qualified;
              qualified.reserve(node.package_scope.size() + 2u + node.name.size());
              qualified.append(node.package_scope);
              qualified.append("::");
              qualified.append(node.name);
              if (const auto pit = inst_.params.find(qualified); pit != inst_.params.end()) {
                return ConstValueToI64(pit->second);
              }
              if (const auto eit = inst_.enum_constants.find(qualified);
                  eit != inst_.enum_constants.end()) {
                return Logic4ToI64(eit->second);
              }
            }
            return std::nullopt;
          } else if constexpr (std::is_same_v<T, syntax::UnaryExpr>) {
            const std::optional<int64_t> op = EvalConstInt(node.operand.get(), gen_ctx, depth + 1u);
            if (!op.has_value()) {
              return std::nullopt;
            }
            switch (node.op) {
              case syntax::UnaryOp::kPlus:
                return op;
              case syntax::UnaryOp::kMinus:
                return SafeNeg(*op);
              case syntax::UnaryOp::kBitNot:
                return static_cast<int64_t>(~static_cast<uint64_t>(*op));
              case syntax::UnaryOp::kLogNot:
                return *op == 0 ? int64_t{1} : int64_t{0};
              default:
                return std::nullopt;
            }
          } else if constexpr (std::is_same_v<T, syntax::BinaryExpr>) {
            const std::optional<int64_t> lhs = EvalConstInt(node.lhs.get(), gen_ctx, depth + 1u);
            const std::optional<int64_t> rhs = EvalConstInt(node.rhs.get(), gen_ctx, depth + 1u);
            if (!lhs.has_value() || !rhs.has_value()) {
              return std::nullopt;
            }
            const int64_t a = *lhs;
            const int64_t b = *rhs;
            switch (node.op) {
              case syntax::BinaryOp::kAdd:
                return SafeAdd(a, b);
              case syntax::BinaryOp::kSub:
                return SafeSub(a, b);
              case syntax::BinaryOp::kMul:
                return SafeMul(a, b);
              case syntax::BinaryOp::kDiv:
                if (b == 0 || (a == std::numeric_limits<int64_t>::min() && b == -1)) {
                  return std::nullopt;
                }
                return a / b;
              case syntax::BinaryOp::kMod:
                if (b == 0 || (a == std::numeric_limits<int64_t>::min() && b == -1)) {
                  return std::nullopt;
                }
                return a % b;
              case syntax::BinaryOp::kPow:
                return SafePow(a, b);
              case syntax::BinaryOp::kBitAnd:
                return static_cast<int64_t>(static_cast<uint64_t>(a) & static_cast<uint64_t>(b));
              case syntax::BinaryOp::kBitOr:
                return static_cast<int64_t>(static_cast<uint64_t>(a) | static_cast<uint64_t>(b));
              case syntax::BinaryOp::kBitXor:
                return static_cast<int64_t>(static_cast<uint64_t>(a) ^ static_cast<uint64_t>(b));
              case syntax::BinaryOp::kBitXnor:
                return static_cast<int64_t>(~(static_cast<uint64_t>(a) ^ static_cast<uint64_t>(b)));
              case syntax::BinaryOp::kLogAnd:
                return (a != 0 && b != 0) ? int64_t{1} : int64_t{0};
              case syntax::BinaryOp::kLogOr:
                return (a != 0 || b != 0) ? int64_t{1} : int64_t{0};
              case syntax::BinaryOp::kEq:
              case syntax::BinaryOp::kCaseEq:
              case syntax::BinaryOp::kWildEq:
                return (a == b) ? int64_t{1} : int64_t{0};
              case syntax::BinaryOp::kNeq:
              case syntax::BinaryOp::kCaseNeq:
              case syntax::BinaryOp::kWildNeq:
                return (a != b) ? int64_t{1} : int64_t{0};
              case syntax::BinaryOp::kLt:
                return (a < b) ? int64_t{1} : int64_t{0};
              case syntax::BinaryOp::kLe:
                return (a <= b) ? int64_t{1} : int64_t{0};
              case syntax::BinaryOp::kGt:
                return (a > b) ? int64_t{1} : int64_t{0};
              case syntax::BinaryOp::kGe:
                return (a >= b) ? int64_t{1} : int64_t{0};
              case syntax::BinaryOp::kShl:
              case syntax::BinaryOp::kAShl:
                if (b < 0 || b >= 64) {
                  return std::nullopt;
                }
                return static_cast<int64_t>(static_cast<uint64_t>(a) << static_cast<unsigned>(b));
              case syntax::BinaryOp::kShr:
                if (b < 0 || b >= 64) {
                  return std::nullopt;
                }
                return static_cast<int64_t>(static_cast<uint64_t>(a) >> static_cast<unsigned>(b));
              case syntax::BinaryOp::kAShr: {
                if (b < 0 || b >= 64) {
                  return std::nullopt;
                }
                const auto shift = static_cast<unsigned>(b);
                if (shift == 0u) {
                  return a;
                }
                const uint64_t logical = static_cast<uint64_t>(a) >> shift;
                const uint64_t sign_fill =
                    (a < 0) ? (~uint64_t{0u} << (64u - shift)) : uint64_t{0u};
                return static_cast<int64_t>(logical | sign_fill);
              }
              case syntax::BinaryOp::kImplies:
                return (a == 0 || b != 0) ? int64_t{1} : int64_t{0};
              case syntax::BinaryOp::kIff:
                return ((a != 0) == (b != 0)) ? int64_t{1} : int64_t{0};
            }
            return std::nullopt;
          } else if constexpr (std::is_same_v<T, syntax::TernaryExpr>) {
            const std::optional<int64_t> cond = EvalConstInt(node.cond.get(), gen_ctx, depth + 1u);
            if (!cond.has_value()) {
              return std::nullopt;
            }
            return EvalConstInt(*cond != 0 ? node.then_expr.get() : node.else_expr.get(), gen_ctx,
                                depth + 1u);
          } else if constexpr (std::is_same_v<T, syntax::CastExpr>) {
            return EvalConstInt(node.operand.get(), gen_ctx, depth + 1u);
          } else if constexpr (std::is_same_v<T, syntax::CallExpr>) {
            const auto* callee_id = node.callee != nullptr
                                        ? std::get_if<syntax::IdentExpr>(&node.callee->node)
                                        : nullptr;
            if (callee_id == nullptr || node.args.size() != 1u) {
              return std::nullopt;
            }
            if (callee_id->name == "$clog2") {
              const std::optional<int64_t> arg =
                  EvalConstInt(node.args[0].get(), gen_ctx, depth + 1u);
              if (!arg.has_value() || *arg < 0) {
                return std::nullopt;
              }
              if (*arg <= 1) {
                return int64_t{0};
              }
              return static_cast<int64_t>(std::bit_width(static_cast<uint64_t>(*arg - 1)));
            }
            if (callee_id->name == "$bits") {
              if (node.args[0] != nullptr) {
                if (const auto* arg_id = std::get_if<syntax::IdentExpr>(&node.args[0]->node);
                    arg_id != nullptr) {
                  if (const sema::ElaboratedSignal* sig =
                          ResolveModuleSignal(arg_id->name, gen_ctx);
                      sig != nullptr) {
                    return static_cast<int64_t>(sig->type.width);
                  }
                }
              }
            }
            return std::nullopt;
          } else {
            return std::nullopt;
          }
        },
        expr->node);
  }

  void RecordPrefix(StaticPrefix prefix, DriverKind kind, uint32_t proc_id, SourceLoc loc) {
    drivers_.push_back(DriverRecord{
        .prefix = std::move(prefix),
        .kind = kind,
        .process_id = proc_id,
        .loc = loc,
    });
  }

  /// Extracts one or more IEEE 1800-2023 §11.5.3 Longest Static Prefixes from an LHS expression.
  void ExtractLhs(const syntax::Expr* lhs, const sema::GenerateContext* gen_ctx, DriverKind kind,
                  uint32_t proc_id, SourceLoc fallback_loc,
                  const std::optional<int32_t>& inst_array_idx = std::nullopt,
                  uint32_t inst_array_total = 0u, uint32_t port_width = 0u) {
    if (lhs == nullptr) {
      return;
    }
    const SourceLoc loc = lhs->loc.IsKnown() ? lhs->loc : fallback_loc;

    if (const auto* concat = std::get_if<syntax::ConcatExpr>(&lhs->node); concat != nullptr) {
      for (const syntax::ExprPtr& elem : concat->elements) {
        ExtractLhs(elem.get(), gen_ctx, kind, proc_id, loc);
      }
      return;
    }
    if (const auto* stream = std::get_if<syntax::StreamExpr>(&lhs->node); stream != nullptr) {
      for (const syntax::ExprPtr& elem : stream->elements) {
        ExtractLhs(elem.get(), gen_ctx, kind, proc_id, loc);
      }
      return;
    }
    if (const auto* pat = std::get_if<syntax::AssignPatternExpr>(&lhs->node); pat != nullptr) {
      for (const syntax::PatternItem& item : pat->items) {
        ExtractLhs(item.value.get(), gen_ctx, kind, proc_id, loc);
      }
      return;
    }

    // Unwind select chain from outermost to root identifier.
    std::vector<SelectStep> steps;
    const syntax::Expr* cur = lhs;
    while (cur != nullptr) {
      if (const auto* mem = std::get_if<syntax::MemberExpr>(&cur->node); mem != nullptr) {
        steps.push_back(SelectStep{.kind = SelectStep::Kind::kMember, .node = cur});
        cur = mem->base.get();
      } else if (const auto* idx = std::get_if<syntax::IndexExpr>(&cur->node); idx != nullptr) {
        steps.push_back(SelectStep{.kind = SelectStep::Kind::kIndex, .node = cur});
        cur = idx->base.get();
      } else if (const auto* sl = std::get_if<syntax::SliceExpr>(&cur->node); sl != nullptr) {
        steps.push_back(SelectStep{.kind = SelectStep::Kind::kSlice, .node = cur});
        cur = sl->base.get();
      } else {
        break;
      }
    }

    if (cur == nullptr) {
      return;
    }
    const auto* root_id = std::get_if<syntax::IdentExpr>(&cur->node);
    if (root_id == nullptr || !root_id->package_scope.empty() || !root_id->scope_chain.empty()) {
      return;
    }

    const sema::ElaboratedSignal* sig = ResolveModuleSignal(root_id->name, gen_ctx);
    if (sig == nullptr) {
      return;
    }

    StaticPrefix prefix;
    prefix.root_signal = sig->name;
    prefix.bit_range = BitRange{.lo = 0, .hi = 0, .is_full = true};

    size_t remaining_unpacked = sig->unpacked_dims.size();
    const std::vector<std::pair<int32_t, int32_t>>& packed_dims = sig->type.packed_dims;
    const bool has_multidim_packed = packed_dims.size() > 1u;
    size_t packed_dim_idx = 0u;
    int64_t packed_bit_base = 0;
    bool tracking_multidim_packed = has_multidim_packed;
    const std::vector<sema::ResolvedStructField>* struct_fields =
        sig->type.struct_fields.empty() ? nullptr : &sig->type.struct_fields;

    // Walk from root to leaf, terminating on the first dynamic index per IEEE 1800-2023 §11.5.3.
    for (size_t ri = steps.size(); ri > 0u; --ri) {
      const SelectStep& step = steps[ri - 1u];
      if (step.kind == SelectStep::Kind::kMember) {
        const auto& mem = std::get<syntax::MemberExpr>(step.node->node);
        if (!prefix.field_path.empty()) {
          prefix.field_path.push_back('.');
        }
        prefix.field_path.append(mem.member);
        remaining_unpacked = 0u;
        tracking_multidim_packed = false;
        if (const sema::ResolvedStructField* fld = FindStructField(struct_fields, mem.member);
            fld != nullptr) {
          struct_fields = fld->sub_fields.empty() ? nullptr : &fld->sub_fields;
        } else {
          struct_fields = nullptr;
        }
      } else if (step.kind == SelectStep::Kind::kIndex) {
        const auto& idx = std::get<syntax::IndexExpr>(step.node->node);
        const std::optional<int64_t> val = EvalConstInt(idx.index.get(), gen_ctx);
        if (!val.has_value()) {
          // Non-constant index terminates the Longest Static Prefix (§11.5.3).
          break;
        }
        const int64_t c = *val;
        if (remaining_unpacked > 0u) {
          --remaining_unpacked;
          if (!prefix.array_index.has_value() && prefix.field_path.empty()) {
            prefix.array_index = c;
          } else {
            prefix.field_path.push_back('[');
            prefix.field_path.append(std::to_string(c));
            prefix.field_path.push_back(']');
          }
        } else if (tracking_multidim_packed && packed_dim_idx < packed_dims.size()) {
          const int64_t msb = packed_dims[packed_dim_idx].first;
          const int64_t lsb = packed_dims[packed_dim_idx].second;
          const int64_t stride = PackedDimStride(packed_dims, packed_dim_idx);
          if (stride <= 0) {
            break;
          }
          const int64_t elem_off = (msb >= lsb) ? SafeSub(c, lsb) : SafeSub(lsb, c);
          packed_bit_base = SafeAdd(packed_bit_base, SafeMul(elem_off, stride));
          prefix.bit_range = BitRange{
              .lo = packed_bit_base,
              .hi = SafeAdd(packed_bit_base, stride - 1),
              .is_full = false,
          };
          ++packed_dim_idx;
        } else {
          prefix.bit_range = BitRange{.lo = c, .hi = c, .is_full = false};
        }
      } else {
        const auto& sl = std::get<syntax::SliceExpr>(step.node->node);
        const std::optional<int64_t> lhs_val = EvalConstInt(sl.lhs.get(), gen_ctx);
        const std::optional<int64_t> rhs_val = EvalConstInt(sl.rhs.get(), gen_ctx);
        if (!lhs_val.has_value() || !rhs_val.has_value()) {
          // Non-constant part-select bound terminates the Longest Static Prefix (§11.5.3).
          break;
        }
        int64_t slice_lo = 0;
        int64_t slice_hi = 0;
        switch (sl.kind) {
          case syntax::SliceKind::kConstRange:
            slice_lo = std::min(*lhs_val, *rhs_val);
            slice_hi = std::max(*lhs_val, *rhs_val);
            break;
          case syntax::SliceKind::kIndexedPlus:
            if (*rhs_val <= 0) {
              break;
            }
            slice_lo = *lhs_val;
            slice_hi = SafeAdd(*lhs_val, *rhs_val - 1);
            break;
          case syntax::SliceKind::kIndexedMinus:
            if (*rhs_val <= 0) {
              break;
            }
            slice_lo = SafeSub(*lhs_val, *rhs_val - 1);
            slice_hi = *lhs_val;
            break;
        }
        if ((sl.kind == syntax::SliceKind::kIndexedPlus ||
             sl.kind == syntax::SliceKind::kIndexedMinus) &&
            *rhs_val <= 0) {
          break;
        }

        if (remaining_unpacked > 0u) {
          --remaining_unpacked;
          if (slice_lo == slice_hi && !prefix.array_index.has_value() &&
              prefix.field_path.empty()) {
            prefix.array_index = slice_lo;
          } else if (ri == 1u && !prefix.array_index.has_value() && prefix.field_path.empty() &&
                     (slice_hi - slice_lo) < kMaxUnpackedSliceExpansion) {
            for (int64_t elem = slice_lo; elem <= slice_hi; ++elem) {
              StaticPrefix elem_prefix = prefix;
              elem_prefix.array_index = elem;
              RecordPrefix(std::move(elem_prefix), kind, proc_id, loc);
            }
            return;
          } else {
            break;
          }
        } else if (tracking_multidim_packed && packed_dim_idx < packed_dims.size()) {
          const int64_t msb = packed_dims[packed_dim_idx].first;
          const int64_t lsb = packed_dims[packed_dim_idx].second;
          const int64_t stride = PackedDimStride(packed_dims, packed_dim_idx);
          if (stride <= 0) {
            break;
          }
          const int64_t off_a = (msb >= lsb) ? SafeSub(slice_lo, lsb) : SafeSub(lsb, slice_lo);
          const int64_t off_b = (msb >= lsb) ? SafeSub(slice_hi, lsb) : SafeSub(lsb, slice_hi);
          const int64_t min_off = std::min(off_a, off_b);
          const int64_t max_off = std::max(off_a, off_b);
          prefix.bit_range = BitRange{
              .lo = SafeAdd(packed_bit_base, SafeMul(min_off, stride)),
              .hi = SafeAdd(packed_bit_base, SafeAdd(SafeMul(max_off + 1, stride), -1)),
              .is_full = false,
          };
          ++packed_dim_idx;
        } else {
          prefix.bit_range = BitRange{.lo = slice_lo, .hi = slice_hi, .is_full = false};
        }
      }
    }

    // IEEE 1800-2023 §23.3.3.5: Instance-array port slicing when a whole array or wide packed
    // bus connects to an unrolled instance array element.
    if (inst_array_idx.has_value() && inst_array_total > 1u && steps.empty()) {
      const int64_t elem_i = *inst_array_idx;
      if (!sig->unpacked_dims.empty() && !prefix.array_index.has_value()) {
        prefix.array_index = elem_i;
      } else if (prefix.bit_range.is_full && port_width > 0u &&
                 static_cast<uint64_t>(sig->type.width) >=
                     static_cast<uint64_t>(port_width) * static_cast<uint64_t>(inst_array_total)) {
        const auto w = static_cast<int64_t>(port_width);
        const int64_t lo = SafeAdd(static_cast<int64_t>(sig->type.lsb), SafeMul(elem_i, w));
        prefix.bit_range = BitRange{.lo = lo, .hi = SafeAdd(lo, w - 1), .is_full = false};
      }
    }

    RecordPrefix(std::move(prefix), kind, proc_id, loc);
  }

  /// Scans an expression for embedded assignments (`a = b`, `a += 1`, `a++`, `--a`)
  /// and calls to module-local tasks/functions that drive outputs or module variables.
  void ScanExprSideEffects(const syntax::Expr* expr, const sema::GenerateContext* gen_ctx,
                           DriverKind kind, uint32_t proc_id, SourceLoc fallback_loc) {
    if (expr == nullptr) {
      return;
    }
    const SourceLoc loc = expr->loc.IsKnown() ? expr->loc : fallback_loc;
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, syntax::AssignExpr>) {
            ExtractLhs(node.lhs.get(), gen_ctx, kind, proc_id, loc);
            ScanExprSideEffects(node.rhs.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::UnaryExpr>) {
            if (node.op == syntax::UnaryOp::kPreInc || node.op == syntax::UnaryOp::kPostInc ||
                node.op == syntax::UnaryOp::kPreDec || node.op == syntax::UnaryOp::kPostDec) {
              ExtractLhs(node.operand.get(), gen_ctx, kind, proc_id, loc);
            } else {
              ScanExprSideEffects(node.operand.get(), gen_ctx, kind, proc_id, loc);
            }
          } else if constexpr (std::is_same_v<T, syntax::BinaryExpr>) {
            ScanExprSideEffects(node.lhs.get(), gen_ctx, kind, proc_id, loc);
            ScanExprSideEffects(node.rhs.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::TernaryExpr>) {
            ScanExprSideEffects(node.cond.get(), gen_ctx, kind, proc_id, loc);
            ScanExprSideEffects(node.then_expr.get(), gen_ctx, kind, proc_id, loc);
            ScanExprSideEffects(node.else_expr.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::ConcatExpr>) {
            for (const syntax::ExprPtr& e : node.elements) {
              ScanExprSideEffects(e.get(), gen_ctx, kind, proc_id, loc);
            }
          } else if constexpr (std::is_same_v<T, syntax::ReplicateExpr>) {
            for (const syntax::ExprPtr& e : node.elements) {
              ScanExprSideEffects(e.get(), gen_ctx, kind, proc_id, loc);
            }
          } else if constexpr (std::is_same_v<T, syntax::CastExpr>) {
            ScanExprSideEffects(node.operand.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::CallExpr>) {
            const syntax::SubprogramDecl* target_sub = nullptr;
            if (node.callee != nullptr) {
              if (const auto* cid = std::get_if<syntax::IdentExpr>(&node.callee->node);
                  cid != nullptr && cid->package_scope.empty() && cid->scope_chain.empty()) {
                if (const auto sit = subprograms_.find(cid->name); sit != subprograms_.end()) {
                  target_sub = sit->second;
                }
              }
            }
            for (size_t i = 0u; i < node.args.size(); ++i) {
              const syntax::Expr* arg_expr = node.args[i].get();
              if (target_sub != nullptr) {
                const syntax::SubprogramArg* formal = nullptr;
                if (i < node.arg_names.size() && !node.arg_names[i].empty()) {
                  for (const syntax::SubprogramArg& fa : target_sub->args) {
                    if (fa.name == node.arg_names[i]) {
                      formal = &fa;
                      break;
                    }
                  }
                } else if (i < target_sub->args.size()) {
                  formal = &target_sub->args[i];
                }
                if (formal != nullptr && (formal->dir == syntax::PortDir::kOutput ||
                                          formal->dir == syntax::PortDir::kInout)) {
                  ExtractLhs(arg_expr, gen_ctx, kind, proc_id, loc);
                }
              }
              ScanExprSideEffects(arg_expr, gen_ctx, kind, proc_id, loc);
            }
            if (target_sub != nullptr && active_subprograms_.insert(target_sub).second) {
              std::unordered_set<std::string_view> sub_locals;
              sub_locals.insert(target_sub->name);
              for (const syntax::SubprogramArg& fa : target_sub->args) {
                sub_locals.insert(fa.name);
              }
              for (const syntax::VarDecl& lv : target_sub->local_vars) {
                sub_locals.insert(lv.name);
              }
              local_scopes_.push_back(std::move(sub_locals));
              for (const syntax::StmtPtr& st : target_sub->body) {
                VisitStmt(st.get(), gen_ctx, kind, proc_id, loc);
              }
              local_scopes_.pop_back();
              active_subprograms_.erase(target_sub);
            }
          }
        },
        expr->node);
  }

  void VisitStmt(const syntax::Stmt* stmt, const sema::GenerateContext* gen_ctx, DriverKind kind,
                 uint32_t proc_id, SourceLoc fallback_loc) {
    if (stmt == nullptr || IsCancelled()) {
      return;
    }
    const SourceLoc loc = stmt->loc.IsKnown() ? stmt->loc : fallback_loc;

    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, syntax::BlockStmt>) {
            std::unordered_set<std::string_view> scope;
            for (const syntax::VarDecl& lv : node.local_vars) {
              scope.insert(lv.name);
            }
            local_scopes_.push_back(std::move(scope));
            for (const syntax::StmtPtr& s : node.stmts) {
              VisitStmt(s.get(), gen_ctx, kind, proc_id, loc);
            }
            local_scopes_.pop_back();
          } else if constexpr (std::is_same_v<T, syntax::ForkStmt>) {
            std::unordered_set<std::string_view> scope;
            for (const syntax::VarDecl& lv : node.locals) {
              scope.insert(lv.name);
            }
            local_scopes_.push_back(std::move(scope));
            for (const syntax::StmtPtr& br : node.branches) {
              VisitStmt(br.get(), gen_ctx, kind, proc_id, loc);
            }
            local_scopes_.pop_back();
          } else if constexpr (std::is_same_v<T, syntax::AssignStmt>) {
            ExtractLhs(node.lhs.get(), gen_ctx, kind, proc_id, loc);
            ScanExprSideEffects(node.rhs.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::ExprStmt>) {
            ScanExprSideEffects(node.expr.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::IfStmt>) {
            ScanExprSideEffects(node.cond.get(), gen_ctx, kind, proc_id, loc);
            VisitStmt(node.then_branch.get(), gen_ctx, kind, proc_id, loc);
            VisitStmt(node.else_branch.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::CaseStmt>) {
            ScanExprSideEffects(node.selector.get(), gen_ctx, kind, proc_id, loc);
            for (const syntax::CaseItem& item : node.items) {
              VisitStmt(item.body.get(), gen_ctx, kind, proc_id, loc);
            }
          } else if constexpr (std::is_same_v<T, syntax::ForStmt>) {
            std::unordered_set<std::string_view> scope;
            for (const syntax::VarDecl& iv : node.init_vars) {
              scope.insert(iv.name);
            }
            local_scopes_.push_back(std::move(scope));
            for (const syntax::StmtPtr& init_s : node.init_stmts) {
              VisitStmt(init_s.get(), gen_ctx, kind, proc_id, loc);
            }
            ScanExprSideEffects(node.cond.get(), gen_ctx, kind, proc_id, loc);
            for (const syntax::StmtPtr& step_s : node.step_stmts) {
              VisitStmt(step_s.get(), gen_ctx, kind, proc_id, loc);
            }
            VisitStmt(node.body.get(), gen_ctx, kind, proc_id, loc);
            local_scopes_.pop_back();
          } else if constexpr (std::is_same_v<T, syntax::ForeachStmt>) {
            std::unordered_set<std::string_view> scope;
            for (const std::string& lv : node.loop_vars) {
              if (!lv.empty()) {
                scope.insert(lv);
              }
            }
            local_scopes_.push_back(std::move(scope));
            VisitStmt(node.body.get(), gen_ctx, kind, proc_id, loc);
            local_scopes_.pop_back();
          } else if constexpr (std::is_same_v<T, syntax::WhileStmt>) {
            ScanExprSideEffects(node.cond.get(), gen_ctx, kind, proc_id, loc);
            VisitStmt(node.body.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::RepeatStmt>) {
            ScanExprSideEffects(node.count.get(), gen_ctx, kind, proc_id, loc);
            VisitStmt(node.body.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::ForeverStmt>) {
            VisitStmt(node.body.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::DelayStmt>) {
            VisitStmt(node.body.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::EventCtrlStmt>) {
            VisitStmt(node.body.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::WaitStmt>) {
            ScanExprSideEffects(node.cond.get(), gen_ctx, kind, proc_id, loc);
            VisitStmt(node.body.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::WaitOrderStmt>) {
            for (const syntax::ExprPtr& ev : node.events) {
              ScanExprSideEffects(ev.get(), gen_ctx, kind, proc_id, loc);
            }
            VisitStmt(node.pass_stmt.get(), gen_ctx, kind, proc_id, loc);
            VisitStmt(node.fail_stmt.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::TriggerStmt>) {
            ScanExprSideEffects(node.delay.get(), gen_ctx, kind, proc_id, loc);
            ScanExprSideEffects(node.event_expr.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::CycleDelayStmt>) {
            VisitStmt(node.body.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::ReturnStmt>) {
            ScanExprSideEffects(node.value.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::ImmediateAssertStmt>) {
            ScanExprSideEffects(node.cond.get(), gen_ctx, kind, proc_id, loc);
            VisitStmt(node.pass_stmt.get(), gen_ctx, kind, proc_id, loc);
            VisitStmt(node.fail_stmt.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::ExpectStmt>) {
            VisitStmt(node.pass_stmt.get(), gen_ctx, kind, proc_id, loc);
            VisitStmt(node.fail_stmt.get(), gen_ctx, kind, proc_id, loc);
          } else if constexpr (std::is_same_v<T, syntax::CheckerInstStmt>) {
            for (const auto& [_, pe] : node.port_conns) {
              ScanExprSideEffects(pe.get(), gen_ctx, kind, proc_id, loc);
            }
          } else {
            // EmptyStmt, ForceReleaseStmt, DisableStmt, TriggerStmt, BreakStmt, ContinueStmt.
          }
        },
        stmt->node);
  }

  void CollectContinuousAssigns() {
    for (size_t i = 0u; i < inst_.assigns.size(); ++i) {
      if (IsCancelled()) {
        return;
      }
      const syntax::ContinuousAssignDecl* ca = inst_.assigns[i];
      if (ca == nullptr || ca->lhs == nullptr) {
        continue;
      }
      const sema::GenerateContext* gen_ctx =
          (i < inst_.assign_gen_ctxs.size()) ? inst_.assign_gen_ctxs[i].get() : nullptr;
      const uint32_t proc_id = AllocDriverId();
      ExtractLhs(ca->lhs.get(), gen_ctx, DriverKind::kContinuousAssign, proc_id, ca->loc);
    }
  }

  void CollectProcesses() {
    for (size_t i = 0u; i < inst_.processes.size(); ++i) {
      if (IsCancelled()) {
        return;
      }
      const syntax::ProcessDecl* proc = inst_.processes[i];
      if (proc == nullptr || proc->body == nullptr) {
        continue;
      }
      const std::optional<DriverKind> kind = ProcessKindToDriverKind(proc->kind);
      if (!kind.has_value()) {
        continue;
      }
      const sema::GenerateContext* gen_ctx =
          (i < inst_.process_gen_ctxs.size()) ? inst_.process_gen_ctxs[i].get() : nullptr;
      const uint32_t proc_id = AllocDriverId();
      VisitStmt(proc->body.get(), gen_ctx, *kind, proc_id, proc->loc);
    }
  }

  void RecordImplicitPortConnection(std::string_view port_name, const sema::ElaboratedSignal& port,
                                    const sema::ElaboratedInstance& child, SourceLoc loc) {
    const sema::ElaboratedSignal* parent_sig = ResolveModuleSignal(port_name, child.gen_ctx.get());
    if (parent_sig == nullptr) {
      return;
    }
    StaticPrefix prefix;
    prefix.root_signal = parent_sig->name;
    prefix.bit_range = BitRange{.lo = 0, .hi = 0, .is_full = true};
    if (child.array_elem_index.has_value() && child.array_total_elems > 1u) {
      const int64_t elem_i = *child.array_elem_index;
      if (!parent_sig->unpacked_dims.empty()) {
        prefix.array_index = elem_i;
      } else if (port.type.width > 0u && static_cast<uint64_t>(parent_sig->type.width) >=
                                             static_cast<uint64_t>(port.type.width) *
                                                 static_cast<uint64_t>(child.array_total_elems)) {
        const auto w = static_cast<int64_t>(port.type.width);
        const int64_t lo = SafeAdd(static_cast<int64_t>(parent_sig->type.lsb), SafeMul(elem_i, w));
        prefix.bit_range = BitRange{.lo = lo, .hi = SafeAdd(lo, w - 1), .is_full = false};
      }
    }
    RecordPrefix(std::move(prefix), DriverKind::kChildPortOutput, AllocDriverId(), loc);
  }

  void CollectChildPortOutputs() {
    for (const sema::ElaboratedInstance& child : inst_.children) {
      if (IsCancelled()) {
        return;
      }
      if (child.inst_ast == nullptr || child.ports.empty()) {
        continue;
      }
      std::unordered_map<std::string_view, const sema::ElaboratedSignal*> child_port_by_name;
      child_port_by_name.reserve(child.ports.size());
      for (const sema::ElaboratedSignal& p : child.ports) {
        child_port_by_name.insert_or_assign(p.name, &p);
      }

      std::unordered_set<std::string_view> connected_ports;
      bool has_wildcard = false;
      const SourceLoc inst_loc = child.inst_ast->loc.IsKnown() ? child.inst_ast->loc : child.loc;

      for (size_t ci = 0u; ci < child.inst_ast->port_conns.size(); ++ci) {
        const syntax::NamedConn& nc = child.inst_ast->port_conns[ci];
        if (nc.is_wildcard) {
          has_wildcard = true;
          continue;
        }
        const sema::ElaboratedSignal* child_port = nullptr;
        if (!nc.port_name.empty()) {
          connected_ports.insert(nc.port_name);
          if (const auto pit = child_port_by_name.find(nc.port_name);
              pit != child_port_by_name.end()) {
            child_port = pit->second;
          }
        } else if (ci < child.ports.size()) {
          child_port = &child.ports[ci];
          connected_ports.insert(child_port->name);
        }

        if (nc.is_unconnected || child_port == nullptr) {
          continue;
        }
        if (child_port->port_dir != syntax::PortDir::kOutput &&
            child_port->port_dir != syntax::PortDir::kInout) {
          continue;
        }

        if (nc.expr != nullptr) {
          const uint32_t proc_id = AllocDriverId();
          ExtractLhs(nc.expr.get(), child.gen_ctx.get(), DriverKind::kChildPortOutput, proc_id,
                     inst_loc, child.array_elem_index, child.array_total_elems,
                     child_port->type.width);
        } else if (!nc.port_name.empty()) {
          // IEEE 1800-2023 §23.3.2.3 implicit `.name` port connection.
          RecordImplicitPortConnection(nc.port_name, *child_port, child, inst_loc);
        }
      }

      if (has_wildcard) {
        // IEEE 1800-2023 §23.3.2.4 wildcard `.*` port connections.
        for (const sema::ElaboratedSignal& p : child.ports) {
          if (connected_ports.contains(p.name)) {
            continue;
          }
          if (p.port_dir != syntax::PortDir::kOutput && p.port_dir != syntax::PortDir::kInout) {
            continue;
          }
          RecordImplicitPortConnection(p.name, p, child, inst_loc);
        }
      }
    }
  }

  const sema::ElaboratedInstance& inst_;
  const AnalysisOptions& opts_;
  std::vector<DriverRecord>& drivers_;
  std::unordered_map<std::string_view, const sema::ElaboratedSignal*> signals_;
  std::unordered_map<std::string_view, const syntax::SubprogramDecl*> subprograms_;
  std::vector<std::unordered_set<std::string_view>> local_scopes_;
  std::unordered_set<const syntax::SubprogramDecl*> active_subprograms_;
  uint32_t next_driver_id_ = 0u;
};

/// Disjoint Bit-Interval Map for a single `(array_index, field_path)` partition.
/// Maintains sorted non-overlapping `[lo, hi]` intervals for O(log D) overlap queries.
struct BitIntervalMap {
  struct Slot {
    int64_t hi = 0;
    const DriverRecord* owner = nullptr;
  };

  std::map<int64_t, Slot> ranges;
  std::vector<const DriverRecord*> full_drivers;

  template <typename ReportFn>
  void QueryAndInsert(const DriverRecord* rec, ReportFn&& on_conflict) {
    if (rec->prefix.bit_range.is_full) {
      bool already_full = false;
      for (const DriverRecord* existing : full_drivers) {
        if (existing->process_id == rec->process_id) {
          already_full = true;
        } else {
          on_conflict(existing, rec);
        }
      }
      for (const auto& [lo_key, slot] : ranges) {
        (void)lo_key;
        if (slot.owner->process_id != rec->process_id) {
          on_conflict(slot.owner, rec);
        }
      }
      if (!already_full) {
        full_drivers.push_back(rec);
      }
      return;
    }

    const int64_t lo = std::min(rec->prefix.bit_range.lo, rec->prefix.bit_range.hi);
    const int64_t hi = std::max(rec->prefix.bit_range.lo, rec->prefix.bit_range.hi);

    for (const DriverRecord* existing : full_drivers) {
      if (existing->process_id != rec->process_id) {
        on_conflict(existing, rec);
      }
    }

    auto it = ranges.lower_bound(lo);
    if (it != ranges.begin()) {
      auto prev = std::prev(it);
      if (prev->second.hi >= lo) {
        it = prev;
      }
    }

    std::vector<std::pair<int64_t, int64_t>> uncovered;
    int64_t cursor = lo;
    bool covered_end = false;

    for (; it != ranges.end() && it->first <= hi; ++it) {
      if (it->second.owner->process_id != rec->process_id) {
        on_conflict(it->second.owner, rec);
      }
      if (!covered_end && cursor < it->first) {
        uncovered.emplace_back(cursor, it->first - 1);
      }
      if (it->second.hi >= hi) {
        covered_end = true;
      } else if (!covered_end && it->second.hi >= cursor) {
        cursor = it->second.hi + 1;
      }
    }
    if (!covered_end && cursor <= hi) {
      uncovered.emplace_back(cursor, hi);
    }

    for (const auto& [seg_lo, seg_hi] : uncovered) {
      ranges.emplace(seg_lo, Slot{.hi = seg_hi, .owner = rec});
    }
  }

  template <typename ReportFn>
  void QueryAgainstAll(const DriverRecord* rec, ReportFn&& on_conflict) const {
    for (const DriverRecord* existing : full_drivers) {
      if (existing->process_id != rec->process_id) {
        on_conflict(existing, rec);
      }
    }
    for (const auto& [lo_key, slot] : ranges) {
      (void)lo_key;
      if (slot.owner->process_id != rec->process_id) {
        on_conflict(slot.owner, rec);
      }
    }
  }
};

struct PartitionKey {
  std::optional<int64_t> array_index;
  std::string field_path;

  [[nodiscard]] bool operator==(const PartitionKey&) const noexcept = default;
};

struct PartitionKeyHash {
  [[nodiscard]] size_t operator()(const PartitionKey& k) const noexcept {
    size_t h = std::hash<std::string>{}(k.field_path);
    if (k.array_index.has_value()) {
      h ^= std::hash<int64_t>{}(*k.array_index) + 0x9e3779b97f4a7c15ULL + (h << 6u) + (h >> 2u);
    }
    return h;
  }
};

struct ProcPair {
  uint32_t a = 0u;
  uint32_t b = 0u;

  [[nodiscard]] bool operator==(const ProcPair&) const noexcept = default;
};

struct ProcPairHash {
  [[nodiscard]] size_t operator()(const ProcPair& p) const noexcept {
    return (static_cast<size_t>(p.a) << 32u) ^ static_cast<size_t>(p.b);
  }
};

[[nodiscard]] ProcPair MakeOrderedPair(uint32_t x, uint32_t y) noexcept {
  return x <= y ? ProcPair{.a = x, .b = y} : ProcPair{.a = y, .b = x};
}

}  // namespace

bool StaticPrefix::Overlaps(const StaticPrefix& other) const noexcept {
  if (root_signal != other.root_signal) {
    return false;
  }
  if (array_index.has_value() && other.array_index.has_value() &&
      *array_index != *other.array_index) {
    return false;
  }
  if (!FieldPathOverlaps(field_path, other.field_path)) {
    return false;
  }
  if (field_path == other.field_path) {
    return bit_range.Overlaps(other.bit_range);
  }
  return true;
}

std::string StaticPrefix::Format() const {
  std::string out = root_signal;
  if (array_index.has_value()) {
    out.push_back('[');
    out.append(std::to_string(*array_index));
    out.push_back(']');
  }
  if (!field_path.empty()) {
    if (field_path[0] != '[') {
      out.push_back('.');
    }
    out.append(field_path);
  }
  if (!bit_range.is_full) {
    const int64_t lo = std::min(bit_range.lo, bit_range.hi);
    const int64_t hi = std::max(bit_range.lo, bit_range.hi);
    out.push_back('[');
    if (lo == hi) {
      out.append(std::to_string(lo));
    } else {
      out.append(std::to_string(hi));
      out.push_back(':');
      out.append(std::to_string(lo));
    }
    out.push_back(']');
  }
  return out;
}

std::string_view DriverKindName(DriverKind kind) noexcept {
  switch (kind) {
    case DriverKind::kContinuousAssign:
      return "continuous assign";
    case DriverKind::kAlwaysComb:
      return "always_comb";
    case DriverKind::kAlwaysFf:
      return "always_ff";
    case DriverKind::kAlwaysLatch:
      return "always_latch";
    case DriverKind::kAlwaysLegacy:
      return "always";
    case DriverKind::kInitial:
      return "initial";
    case DriverKind::kChildPortOutput:
      return "child port output";
  }
  return "driver";
}

InstanceDriverSummary AnalyzeInstanceDrivers(const sema::ElaboratedInstance& inst,
                                             const AnalysisOptions& opts,
                                             std::vector<AnalysisFinding>& findings) {
  InstanceDriverSummary summary;
  summary.instance_path = inst.full_path.empty() ? inst.inst_name : inst.full_path;

  if (opts.cancel != nullptr && opts.cancel->IsCancelled()) {
    return summary;
  }

  DriverCollector collector(inst, opts, summary.drivers);
  collector.CollectAll();

  if (opts.cancel != nullptr && opts.cancel->IsCancelled()) {
    return summary;
  }

  // Group driver records by root signal in deterministic first-seen order.
  std::vector<std::string_view> signal_order;
  std::unordered_map<std::string_view, std::vector<const DriverRecord*>> by_signal;
  for (const DriverRecord& rec : summary.drivers) {
    auto [it, inserted] = by_signal.try_emplace(rec.prefix.root_signal);
    if (inserted) {
      signal_order.push_back(it->first);
    }
    it->second.push_back(&rec);
  }

  const bool allow_initial_overlay = opts.Has(kAllowInitialOverlay);

  for (const std::string_view sig_name : signal_order) {
    if (opts.cancel != nullptr && opts.cancel->IsCancelled()) {
      break;
    }
    const sema::ElaboratedSignal* sig = collector.FindSignalExact(sig_name);
    if (sig == nullptr) {
      continue;
    }

    const std::vector<const DriverRecord*>& recs = by_signal.at(sig_name);
    const syntax::NetKind nk = sig->type.net_kind;
    const bool is_net = (nk != syntax::NetKind::kNone);
    const bool is_uwire = (nk == syntax::NetKind::kUwire);
    const bool is_resolved_net = is_net && !is_uwire;

    // 1. IEEE 1800-2023 §6.5: procedural assignments cannot drive nets.
    if (is_net) {
      std::unordered_set<uint32_t> reported_net_procs;
      for (const DriverRecord* rec : recs) {
        if (!IsProcedural(rec->kind)) {
          continue;
        }
        if (!reported_net_procs.insert(rec->process_id).second) {
          continue;
        }
        findings.push_back(AnalysisFinding{
            .code = "ANL-DRV-002",
            .severity = DiagnosticSeverity::kError,
            .clause = "IEEE 1800-2023 §6.5",
            .instance_path = summary.instance_path,
            .symbol_name = rec->prefix.root_signal,
            .message = "procedural " + std::string(DriverKindName(rec->kind)) +
                       " cannot drive net '" + rec->prefix.Format() + "'",
            .loc = rec->loc,
        });
        ++summary.conflict_count;
      }
    }

    // 2. Resolved multi-driver nets (`wire`, `tri`, etc.) legally permit multiple continuous
    //    drivers per IEEE 1800-2023 §6.6.
    if (is_resolved_net) {
      continue;
    }

    // 3. Disjoint Bit-Interval Map multi-driver check for variables (`NetKind::kNone`) and
    //    unresolved single-driver nets (`NetKind::kUwire`).
    std::unordered_map<PartitionKey, BitIntervalMap, PartitionKeyHash> partitions;
    std::vector<const DriverRecord*> initial_overlays;
    std::unordered_set<ProcPair, ProcPairHash> reported_pairs;
    bool has_wildcard_array = false;
    bool has_non_empty_field = false;

    const std::string conflict_clause =
        is_uwire ? "IEEE 1800-2023 §6.6.2" : "IEEE 1800-2023 §9.2.2";

    auto report_conflict = [&](const DriverRecord* first, const DriverRecord* second) {
      if (first->process_id == second->process_id) {
        return;
      }
      if (!reported_pairs.insert(MakeOrderedPair(first->process_id, second->process_id)).second) {
        return;
      }
      findings.push_back(AnalysisFinding{
          .code = "ANL-DRV-001",
          .severity = DiagnosticSeverity::kError,
          .clause = conflict_clause,
          .instance_path = summary.instance_path,
          .symbol_name = second->prefix.root_signal,
          .message = "multiple conflicting drivers on '" + second->prefix.Format() + "' (" +
                     std::string(DriverKindName(first->kind)) + " and " +
                     std::string(DriverKindName(second->kind)) + ")",
          .loc = second->loc.IsKnown() ? second->loc : first->loc,
      });
      ++summary.conflict_count;
    };

    for (const DriverRecord* rec : recs) {
      // Procedural writes to `uwire` are already reported as ANL-DRV-002 above.
      if (is_uwire && IsProcedural(rec->kind)) {
        continue;
      }

      // With `kAllowInitialOverlay`, `initial` does not conflict with procedural blocks,
      // but still conflicts with continuous drivers (§6.5).
      if (!is_uwire && allow_initial_overlay && rec->kind == DriverKind::kInitial) {
        for (const auto& [pkey, bmap] : partitions) {
          if (rec->prefix.array_index.has_value() && pkey.array_index.has_value() &&
              *rec->prefix.array_index != *pkey.array_index) {
            continue;
          }
          if (!FieldPathOverlaps(rec->prefix.field_path, pkey.field_path)) {
            continue;
          }
          bmap.QueryAgainstAll(rec, [&](const DriverRecord* existing, const DriverRecord* cur) {
            if (!IsProcedural(existing->kind) && existing->prefix.Overlaps(cur->prefix)) {
              report_conflict(existing, cur);
            }
          });
        }
        initial_overlays.push_back(rec);
        continue;
      }

      if (!is_uwire && allow_initial_overlay && !IsProcedural(rec->kind)) {
        for (const DriverRecord* init_rec : initial_overlays) {
          if (init_rec->prefix.Overlaps(rec->prefix)) {
            report_conflict(init_rec, rec);
          }
        }
      }

      const PartitionKey key{
          .array_index = rec->prefix.array_index,
          .field_path = rec->prefix.field_path,
      };

      // Cross-partition checks are only needed when wildcard array indices or hierarchical
      // struct field paths are present on this signal.
      const bool needs_cross_check = !key.array_index.has_value() || has_wildcard_array ||
                                     !key.field_path.empty() || has_non_empty_field;
      if (needs_cross_check) {
        for (const auto& [other_key, other_map] : partitions) {
          if (other_key == key) {
            continue;
          }
          if (key.array_index.has_value() && other_key.array_index.has_value() &&
              *key.array_index != *other_key.array_index) {
            continue;
          }
          if (!FieldPathOverlaps(key.field_path, other_key.field_path)) {
            continue;
          }
          const bool same_field = (key.field_path == other_key.field_path);
          const bool strict_hierarchy = IsStrictFieldPrefix(key.field_path, other_key.field_path) ||
                                        IsStrictFieldPrefix(other_key.field_path, key.field_path);
          other_map.QueryAgainstAll(
              rec, [&](const DriverRecord* existing, const DriverRecord* cur) {
                if (strict_hierarchy ||
                    (same_field && existing->prefix.bit_range.Overlaps(cur->prefix.bit_range))) {
                  report_conflict(existing, cur);
                }
              });
        }
      }

      partitions[key].QueryAndInsert(rec, report_conflict);

      if (!key.array_index.has_value()) {
        has_wildcard_array = true;
      }
      if (!key.field_path.empty()) {
        has_non_empty_field = true;
      }
    }
  }

  return summary;
}

}  // namespace sv::analysis
