/// @file
/// @brief IEEE 1800-2023 §18.5 class constraint semantic validation (out-of-block parity,
/// pure/static rules).
///
/// Invariant: runs after `DesignIndex` links out-of-block constraint bodies and base classes.

// IEEE 1800-2023 §18.5 class constraint declarations and randc restrictions.
#include <algorithm>
#include <string>
#include <unordered_set>
#include <variant>
#include <vector>

#include "elab_conformance.hpp"
#include "sv/base/format.hpp"
#include "sv/sema/design_index.hpp"

namespace sv::sema::detail {
namespace {
using namespace sv::syntax;

using Names = std::unordered_set<std::string>;

class ConstraintChecks {
 public:
  ConstraintChecks(const DesignIndex& index, const ClassSymbol& cls,
                   const EmitConformanceErrorFn& emit_error)
      : index_(index), cls_(cls), emit_error_(emit_error) {}

  Status Validate() const {
    for (const auto* c : cls_.constraints) {
      // DesignIndex has linked all out-of-block definitions in their owning scopes.
      // An implicit prototype may omit its body. An explicit extern may not.
      if (c->has_extern_keyword && !std::ranges::any_of(cls_.constraints, [&](const auto* body) {
            return !body->class_scope.empty() && body->name == c->name && !body->is_extern;
          })) {
        SV_RETURN_IF_ERROR(emit_error_(
            sv::Format("extern constraint '{}' has no body (IEEE 1800 §18.5.1)", c->name), c->loc));
      }
      SV_RETURN_IF_ERROR(CheckItems(c->items, {}));
    }

    if (!cls_.is_virtual) {
      // Closest declaration wins. A virtual intermediate base can discharge an
      // obligation, or defer it to the first concrete class.
      Names seen;
      auto check = [&](const ClassSymbol& owner) -> Status {
        for (const auto* c : owner.constraints) {
          if (c->class_scope.empty() && seen.insert(c->name).second && c->is_pure) {
            SV_RETURN_IF_ERROR(emit_error_(
                sv::Format("class '{}' does not implement pure constraint '{}' (IEEE 1800 §18.5.2)",
                           cls_.name, c->name),
                cls_.decl->loc));
          }
        }
        return OkStatus();
      };
      SV_RETURN_IF_ERROR(check(cls_));
      for (const auto id : index_.BaseClasses(cls_.id)) {
        if (const auto* base = index_.GetClass(id)) {
          SV_RETURN_IF_ERROR(check(*base));
        }
      }
    }
    return OkStatus();
  }

 private:
  const DesignIndex& index_;
  const ClassSymbol& cls_;
  const EmitConformanceErrorFn& emit_error_;

  bool IsRandc(uint32_t id, std::string_view name) const {
    if (id == kInvalidSymbolId) {
      return false;
    }
    const auto member = index_.FindMember(id, name);
    return member.field != nullptr && member.field->decl != nullptr &&
           member.field->decl->rand_qual == AstRandQual::kRandc;
  }

  bool IsSolveRandc(std::string_view name, const Names& local) const {
    const auto field = name.substr(0, name.find('['));
    if (field.starts_with("this.")) {
      return IsRandc(cls_.id, field.substr(5));
    }
    if (field.starts_with("super.")) {
      return IsRandc(cls_.base_class_id, field.substr(6));
    }
    return !local.contains(std::string(field)) && IsRandc(cls_.id, field);
  }

  // Resolve class fields by symbol identity. A package variable, iteration
  // variable, or another object's member can have the same spelling.
  bool UsesRandc(const ExprPtr& expr, const Names& local) const {
    if (!expr) {
      return false;
    }
    auto uses = [&](const ExprPtr& child) { return UsesRandc(child, local); };
    return std::visit(
        [&](const auto& node) -> bool {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, IdentExpr>) {
            return node.package_scope.empty() && node.scope_chain.empty() &&
                   !local.contains(node.name) && IsRandc(cls_.id, node.name);
          } else if constexpr (std::is_same_v<T, MemberExpr>) {
            if (node.base && std::holds_alternative<ThisExpr>(node.base->node)) {
              return IsRandc(cls_.id, node.member);
            }
            if (node.base && std::holds_alternative<SuperExpr>(node.base->node)) {
              return IsRandc(cls_.base_class_id, node.member);
            }
            return uses(node.base);
          } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            return uses(node.lhs) || uses(node.rhs);
          } else if constexpr (std::is_same_v<T, UnaryExpr> || std::is_same_v<T, CastExpr>) {
            return uses(node.operand);
          } else if constexpr (std::is_same_v<T, TernaryExpr>) {
            return uses(node.cond) || uses(node.then_expr) || uses(node.else_expr);
          } else if constexpr (std::is_same_v<T, IndexExpr> || std::is_same_v<T, SliceExpr>) {
            return uses(node.base);
          } else if constexpr (std::is_same_v<T, InsideExpr>) {
            return uses(node.value) || std::ranges::any_of(node.ranges, [&](const auto& r) {
                     return uses(r.low) || uses(r.high);
                   });
          } else if constexpr (std::is_same_v<T, ConcatExpr> || std::is_same_v<T, ReplicateExpr> ||
                               std::is_same_v<T, StreamExpr>) {
            return std::ranges::any_of(node.elements, uses);
          } else if constexpr (std::is_same_v<T, CallExpr>) {
            return std::ranges::any_of(node.args, uses);
          }
          return false;
        },
        expr->node);
  }

  Status CheckItems(const std::vector<AstConstraintItem>& items, const Names& local) const {
    for (const auto& item : items) {
      if (const auto* order = std::get_if<AstSolveOrder>(&item.node)) {
        auto banned = [&](const auto& name) { return IsSolveRandc(name, local); };
        if (std::ranges::any_of(order->before, banned) ||
            std::ranges::any_of(order->after, banned)) {
          SV_RETURN_IF_ERROR(emit_error_(
              "randc variable cannot appear in solve ... before (IEEE 1800 §18.5.10)", item.loc));
        }
      } else if (const auto* dist = std::get_if<AstDistConstraint>(&item.node)) {
        if (UsesRandc(dist->target, local)) {
          SV_RETURN_IF_ERROR(emit_error_(
              "randc variable cannot have a distribution (IEEE 1800 §18.5.4)", item.loc));
        }
      } else if (const auto* expr = std::get_if<AstConstraintExpr>(&item.node)) {
        if (expr->is_soft && UsesRandc(expr->expr, local)) {
          SV_RETURN_IF_ERROR(emit_error_(
              "randc variable cannot appear in a soft constraint (IEEE 1800 §18.5.14)", item.loc));
        }
      } else if (const auto* branch = std::get_if<AstIfElseConstraint>(&item.node)) {
        SV_RETURN_IF_ERROR(CheckItems(branch->then_body, local));
        SV_RETURN_IF_ERROR(CheckItems(branch->else_body, local));
      } else if (const auto* impl = std::get_if<AstImplicationConstraint>(&item.node)) {
        SV_RETURN_IF_ERROR(CheckItems(impl->body, local));
      } else if (const auto* loop = std::get_if<AstForeachConstraint>(&item.node)) {
        Names nested = local;
        nested.insert(loop->iter_vars.begin(), loop->iter_vars.end());
        SV_RETURN_IF_ERROR(CheckItems(loop->body, nested));
      }
    }
    return OkStatus();
  }
};
}  // namespace

Status ValidateClassConstraints(const DesignIndex& index,
                                const EmitConformanceErrorFn& emit_error) {
  for (const auto& cls : index.Classes()) {
    if (cls.decl && !cls.is_interface_class) {
      SV_RETURN_IF_ERROR(ConstraintChecks(index, cls, emit_error).Validate());
    }
  }
  return OkStatus();
}

}  // namespace sv::sema::detail
