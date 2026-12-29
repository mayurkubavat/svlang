/// @file
/// @brief Multi-file compilation-unit workspace driver coordinating preprocessing and parsing.
///
/// Invariant: supports incremental VFS overlays and deterministic file ordering.

#include "sv/syntax/workspace_driver.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "sv/base/format.hpp"
#include "sv/base/work_pool.hpp"
#include "sv/syntax/source.hpp"

namespace sv::syntax {
namespace {

[[nodiscard]] std::string NormalizePath(std::string_view raw) {
  if (raw.empty()) {
    return {};
  }
  std::string s =
      sv::NormalizeVfsPath(std::filesystem::path(raw).lexically_normal().generic_string());
  while (s.size() > 2 && s.ends_with("/.")) {
    s.erase(s.size() - 2);
  }
  if (s.size() > 1 && s.back() == '/') {
    s.pop_back();
  }
  return s;
}

[[nodiscard]] Result<std::string> ReadDiskFile(std::string_view path) {
  std::ifstream in{std::filesystem::path(path), std::ios::binary};
  if (!in.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("failed to open SystemVerilog file '{}'", path)));
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

[[nodiscard]] uint64_t HashCombineStr(uint64_t seed, std::string_view s) noexcept {
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(s.size()));
  return sv::query::HashCombine(seed, sv::Fnv1a64(s));
}

[[nodiscard]] uint64_t HashExprSignature(uint64_t seed, const Expr* expr) noexcept;
[[nodiscard]] uint64_t HashDataTypeSignature(uint64_t seed, const DataType& dt) noexcept;

[[nodiscard]] uint64_t HashRangeDimSignature(uint64_t seed, const RangeDim& d) noexcept {
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(d.kind));
  seed = HashExprSignature(seed, d.msb.get());
  seed = HashExprSignature(seed, d.lsb.get());
  seed = HashCombineStr(seed, d.assoc_key_type);
  return seed;
}

[[nodiscard]] uint64_t HashClassParamArgsSignature(
    uint64_t seed, const std::vector<ClassParamArg>& args) noexcept {
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(args.size()));
  for (const ClassParamArg& arg : args) {
    seed = HashCombineStr(seed, arg.param_name);
    seed = sv::query::HashCombine(seed, arg.is_type ? 1ULL : 0ULL);
    if (arg.type_val != nullptr) {
      seed = HashDataTypeSignature(seed, *arg.type_val);
    }
    seed = HashExprSignature(seed, arg.expr_val.get());
  }
  return seed;
}

[[nodiscard]] uint64_t HashScopeChainSignature(uint64_t seed,
                                               const std::vector<ScopeSegment>& chain) noexcept {
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(chain.size()));
  for (const ScopeSegment& seg : chain) {
    seed = HashCombineStr(seed, seg.name);
    seed = HashClassParamArgsSignature(seed, seg.param_args);
  }
  return seed;
}

[[nodiscard]] uint64_t HashExprSignature(uint64_t seed, const Expr* expr) noexcept {
  if (expr == nullptr) {
    return sv::query::HashCombine(seed, 0ULL);
  }
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(expr->node.index()) + 1ULL);
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IntLiteralExpr> || std::is_same_v<T, TimeLiteralExpr>) {
          seed = HashCombineStr(seed, node.raw);
        } else if constexpr (std::is_same_v<T, RealLiteralExpr>) {
          uint64_t bits = 0;
          std::memcpy(&bits, &node.value, sizeof(bits));
          seed = sv::query::HashCombine(seed, bits);
        } else if constexpr (std::is_same_v<T, StringLiteralExpr>) {
          seed = HashCombineStr(seed, node.value);
        } else if constexpr (std::is_same_v<T, IdentExpr>) {
          seed = HashCombineStr(seed, node.package_scope);
          seed = HashScopeChainSignature(seed, node.scope_chain);
          seed = HashCombineStr(seed, node.name);
        } else if constexpr (std::is_same_v<T, MemberExpr>) {
          seed = HashExprSignature(seed, node.base.get());
          seed = HashCombineStr(seed, node.member);
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          seed = HashExprSignature(seed, node.base.get());
          seed = HashExprSignature(seed, node.index.get());
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          seed = sv::query::HashCombine(seed, static_cast<uint64_t>(node.kind));
          seed = HashExprSignature(seed, node.base.get());
          seed = HashExprSignature(seed, node.lhs.get());
          seed = HashExprSignature(seed, node.rhs.get());
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          seed = sv::query::HashCombine(seed, static_cast<uint64_t>(node.elements.size()));
          for (const ExprPtr& el : node.elements) {
            seed = HashExprSignature(seed, el.get());
          }
        } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
          seed = HashExprSignature(seed, node.count.get());
          for (const ExprPtr& el : node.elements) {
            seed = HashExprSignature(seed, el.get());
          }
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          seed = sv::query::HashCombine(seed, static_cast<uint64_t>(node.op));
          seed = HashExprSignature(seed, node.operand.get());
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          seed = sv::query::HashCombine(seed, static_cast<uint64_t>(node.op));
          seed = HashExprSignature(seed, node.lhs.get());
          seed = HashExprSignature(seed, node.rhs.get());
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          seed = HashExprSignature(seed, node.cond.get());
          seed = HashExprSignature(seed, node.then_expr.get());
          seed = HashExprSignature(seed, node.else_expr.get());
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          seed = HashExprSignature(seed, node.callee.get());
          for (const ExprPtr& arg : node.args) {
            seed = HashExprSignature(seed, arg.get());
          }
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          seed = HashCombineStr(seed, node.target_type);
          seed = HashCombineStr(seed, node.package_scope);
          if (node.target_data_type != nullptr) {
            seed = HashDataTypeSignature(seed, *node.target_data_type);
          }
          seed = HashExprSignature(seed, node.width_expr.get());
          seed = HashExprSignature(seed, node.operand.get());
        } else if constexpr (std::is_same_v<T, TypeArgExpr>) {
          if (node.type != nullptr) {
            seed = HashDataTypeSignature(seed, *node.type);
          }
        } else if constexpr (std::is_same_v<T, TypeOpExpr>) {
          if (node.data_type != nullptr) {
            seed = HashDataTypeSignature(seed, *node.data_type);
          }
          seed = HashExprSignature(seed, node.expr.get());
        }
      },
      expr->node);
  return seed;
}

[[nodiscard]] uint64_t HashDataTypeSignature(uint64_t seed, const DataType& dt) noexcept {
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(dt.kind));
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(dt.net_kind));
  const uint64_t flags = (dt.is_packed ? 1ULL : 0ULL) | (dt.is_signed ? 2ULL : 0ULL) |
                         (dt.explicit_unsigned ? 4ULL : 0ULL) | (dt.is_shortreal ? 8ULL : 0ULL) |
                         (dt.is_type_op ? 16ULL : 0ULL);
  seed = sv::query::HashCombine(seed, flags);
  seed = HashCombineStr(seed, dt.package_name);
  seed = HashScopeChainSignature(seed, dt.scope_segments);
  seed = HashCombineStr(seed, dt.type_name);
  seed = HashCombineStr(seed, dt.modport_name);
  seed = HashClassParamArgsSignature(seed, dt.class_param_args);
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(dt.packed_dims.size()));
  for (const RangeDim& d : dt.packed_dims) {
    seed = HashRangeDimSignature(seed, d);
  }
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(dt.struct_fields.size()));
  for (const StructFieldDecl& f : dt.struct_fields) {
    seed = HashCombineStr(seed, f.name);
    if (f.type != nullptr) {
      seed = HashDataTypeSignature(seed, *f.type);
    }
    for (const RangeDim& ud : f.unpacked_dims) {
      seed = HashRangeDimSignature(seed, ud);
    }
  }
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(dt.enum_members.size()));
  for (const EnumMemberDecl& em : dt.enum_members) {
    seed = HashCombineStr(seed, em.name);
    seed = HashExprSignature(seed, em.value.get());
  }
  if (dt.enum_base != nullptr) {
    seed = HashDataTypeSignature(seed, *dt.enum_base);
  }
  if (dt.type_op_expr != nullptr) {
    seed = HashExprSignature(seed, dt.type_op_expr.get());
  }
  return seed;
}

[[nodiscard]] uint64_t HashParamSignature(uint64_t seed, const ParamDecl& p) noexcept {
  seed = sv::query::HashCombine(seed, p.is_localparam ? 1ULL : 0ULL);
  seed = sv::query::HashCombine(seed, p.is_type_param ? 2ULL : 0ULL);
  seed = HashDataTypeSignature(seed, p.type);
  seed = HashCombineStr(seed, p.name);
  for (const RangeDim& ud : p.unpacked_dims) {
    seed = HashRangeDimSignature(seed, ud);
  }
  seed = HashExprSignature(seed, p.default_value.get());
  return seed;
}

[[nodiscard]] uint64_t HashSubprogramSignature(uint64_t seed, const SubprogramDecl& sub) noexcept {
  const uint64_t flags = (sub.is_task ? 1ULL : 0ULL) | (sub.is_automatic ? 2ULL : 0ULL) |
                         (sub.is_virtual ? 4ULL : 0ULL) | (sub.is_static ? 8ULL : 0ULL) |
                         (sub.is_extern ? 16ULL : 0ULL) | (sub.is_pure ? 32ULL : 0ULL) |
                         (sub.is_local ? 64ULL : 0ULL) | (sub.is_protected ? 128ULL : 0ULL);
  seed = sv::query::HashCombine(seed, flags);
  seed = HashDataTypeSignature(seed, sub.return_type);
  seed = HashCombineStr(seed, sub.name);
  seed = sv::query::HashCombine(seed, static_cast<uint64_t>(sub.args.size()));
  for (const SubprogramArg& arg : sub.args) {
    seed = sv::query::HashCombine(seed, static_cast<uint64_t>(arg.dir));
    seed = sv::query::HashCombine(seed, arg.is_const ? 1ULL : 0ULL);
    seed = HashDataTypeSignature(seed, arg.type);
    seed = HashCombineStr(seed, arg.name);
    for (const RangeDim& ud : arg.unpacked_dims) {
      seed = HashRangeDimSignature(seed, ud);
    }
    seed = HashExprSignature(seed, arg.default_value.get());
  }
  return seed;
}

[[nodiscard]] uint64_t HashClassInterface(uint64_t seed, const ClassDecl& cls) noexcept {
  seed = HashCombineStr(seed, cls.name);
  seed = HashCombineStr(seed, cls.base_name);
  seed = HashClassParamArgsSignature(seed, cls.base_param_args);
  seed = sv::query::HashCombine(
      seed, (cls.is_virtual ? 1ULL : 0ULL) | (cls.is_interface_class ? 2ULL : 0ULL));
  for (const ParamDecl& p : cls.params) {
    seed = HashParamSignature(seed, p);
  }
  for (const ParamDecl& lp : cls.local_params) {
    seed = HashParamSignature(seed, lp);
  }
  for (const TypedefDecl& td : cls.typedefs) {
    seed = HashCombineStr(seed, td.name);
    seed = HashDataTypeSignature(seed, td.type);
  }
  for (const VarDecl& f : cls.fields) {
    seed = HashCombineStr(seed, f.name);
    seed = HashDataTypeSignature(seed, f.type);
    for (const RangeDim& ud : f.unpacked_dims) {
      seed = HashRangeDimSignature(seed, ud);
    }
  }
  for (const SubprogramDecl& m : cls.methods) {
    seed = HashSubprogramSignature(seed, m);
  }
  for (const ClassDecl& nested : cls.nested_classes) {
    seed = HashClassInterface(seed, nested);
  }
  return seed;
}

[[nodiscard]] uint64_t HashInterfaceItem(uint64_t seed, const ModuleItem& mi,
                                         bool include_vars) noexcept {
  return std::visit(
      [&](const auto& node) -> uint64_t {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ParamDecl>) {
          return HashParamSignature(sv::query::HashCombine(seed, 1ULL), node);
        } else if constexpr (std::is_same_v<T, TypedefDecl>) {
          uint64_t s = sv::query::HashCombine(seed, 2ULL);
          s = HashCombineStr(s, node.name);
          s = HashDataTypeSignature(s, node.type);
          s = sv::query::HashCombine(s, node.is_nettype ? 1ULL : 0ULL);
          s = HashCombineStr(s, node.nettype_resolve_pkg);
          s = HashCombineStr(s, node.nettype_resolve_fn);
          for (const RangeDim& ud : node.unpacked_dims) {
            s = HashRangeDimSignature(s, ud);
          }
          return s;
        } else if constexpr (std::is_same_v<T, ImportDecl>) {
          uint64_t s = sv::query::HashCombine(seed, 3ULL);
          s = HashCombineStr(s, node.package_name);
          return HashCombineStr(s, node.symbol_name);
        } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
          return HashSubprogramSignature(sv::query::HashCombine(seed, 4ULL), node);
        } else if constexpr (std::is_same_v<T, ClassDecl>) {
          return HashClassInterface(sv::query::HashCombine(seed, 5ULL), node);
        } else if constexpr (std::is_same_v<T, DpiImportDecl>) {
          uint64_t s = sv::query::HashCombine(seed, 6ULL);
          s = HashCombineStr(s, node.c_name);
          s = HashCombineStr(s, node.sv_name);
          s = HashDataTypeSignature(s, node.return_type);
          for (const SubprogramArg& arg : node.args) {
            s = HashCombineStr(s, arg.name);
            s = HashDataTypeSignature(s, arg.type);
          }
          return s;
        } else if constexpr (std::is_same_v<T, VarDecl>) {
          if (!include_vars) {
            return seed;
          }
          uint64_t s = sv::query::HashCombine(seed, 7ULL);
          s = HashCombineStr(s, node.name);
          s = HashDataTypeSignature(s, node.type);
          for (const RangeDim& ud : node.unpacked_dims) {
            s = HashRangeDimSignature(s, ud);
          }
          return s;
        } else if constexpr (std::is_same_v<T, ModportDecl>) {
          uint64_t s = sv::query::HashCombine(seed, 8ULL);
          s = HashCombineStr(s, node.name);
          for (const ModportPort& mp : node.ports) {
            s = sv::query::HashCombine(s, static_cast<uint64_t>(mp.dir));
            s = HashCombineStr(s, mp.name);
          }
          return s;
        } else {
          return seed;
        }
      },
      mi.node);
}

[[nodiscard]] uint64_t ComputeInterfaceHash(const CompilationUnit& cu, bool had_errors) noexcept {
  uint64_t h = 14695981039346656037ULL;
  h = sv::query::HashCombine(h, had_errors ? 1ULL : 0ULL);

  for (const PackageDecl& pkg : cu.packages) {
    h = HashCombineStr(h, pkg.name);
    h = sv::query::HashCombine(h, static_cast<uint64_t>(pkg.items.size()));
    for (const ModuleItem& item : pkg.items) {
      h = HashInterfaceItem(h, item, /*include_vars=*/true);
    }
  }

  for (const ModuleDecl& mod : cu.modules) {
    h = HashCombineStr(h, mod.name);
    const uint64_t flags = (mod.is_interface ? 1ULL : 0ULL) | (mod.is_program ? 2ULL : 0ULL) |
                           (mod.is_checker ? 4ULL : 0ULL) | (mod.is_nested ? 8ULL : 0ULL);
    h = sv::query::HashCombine(h, flags);
    for (const ParamDecl& p : mod.params) {
      h = HashParamSignature(h, p);
    }
    for (const PortDecl& port : mod.ports) {
      h = sv::query::HashCombine(h, static_cast<uint64_t>(port.dir));
      h = HashDataTypeSignature(h, port.type);
      h = HashCombineStr(h, port.name);
      for (const RangeDim& ud : port.unpacked_dims) {
        h = HashRangeDimSignature(h, ud);
      }
    }
    for (const ModuleItem& item : mod.items) {
      if (std::holds_alternative<ModportDecl>(item.node) ||
          std::holds_alternative<ParamDecl>(item.node)) {
        h = HashInterfaceItem(h, item, /*include_vars=*/false);
      }
    }
  }

  for (const ModuleItem& item : cu.unit_items) {
    h = HashInterfaceItem(h, item, /*include_vars=*/true);
  }
  return h;
}

void AddUniqueName(std::vector<std::string>& out, std::unordered_set<std::string>& seen,
                   std::string_view name) {
  if (!name.empty() && seen.emplace(name).second) {
    out.emplace_back(name);
  }
}

void CollectDataTypePkgRefs(const DataType& dt, std::vector<std::string>& imported_pkgs,
                            std::unordered_set<std::string>& seen);

void CollectExprPkgRefs(const Expr* expr, std::vector<std::string>& imported_pkgs,
                        std::unordered_set<std::string>& seen) {
  if (expr == nullptr) {
    return;
  }
  auto collect_scope_chain = [&](const std::vector<ScopeSegment>& chain) {
    if (!chain.empty() && chain.front().param_args.empty()) {
      AddUniqueName(imported_pkgs, seen, chain.front().name);
    }
    for (const ScopeSegment& seg : chain) {
      for (const ClassParamArg& arg : seg.param_args) {
        if (arg.type_val != nullptr) {
          CollectDataTypePkgRefs(*arg.type_val, imported_pkgs, seen);
        }
        CollectExprPkgRefs(arg.expr_val.get(), imported_pkgs, seen);
      }
    }
  };
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IdentExpr>) {
          AddUniqueName(imported_pkgs, seen, node.package_scope);
          collect_scope_chain(node.scope_chain);
        } else if constexpr (std::is_same_v<T, MemberExpr>) {
          CollectExprPkgRefs(node.base.get(), imported_pkgs, seen);
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          CollectExprPkgRefs(node.base.get(), imported_pkgs, seen);
          CollectExprPkgRefs(node.index.get(), imported_pkgs, seen);
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          CollectExprPkgRefs(node.base.get(), imported_pkgs, seen);
          CollectExprPkgRefs(node.lhs.get(), imported_pkgs, seen);
          CollectExprPkgRefs(node.rhs.get(), imported_pkgs, seen);
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          for (const ExprPtr& el : node.elements) {
            CollectExprPkgRefs(el.get(), imported_pkgs, seen);
          }
        } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
          CollectExprPkgRefs(node.count.get(), imported_pkgs, seen);
          for (const ExprPtr& el : node.elements) {
            CollectExprPkgRefs(el.get(), imported_pkgs, seen);
          }
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          CollectExprPkgRefs(node.operand.get(), imported_pkgs, seen);
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          CollectExprPkgRefs(node.lhs.get(), imported_pkgs, seen);
          CollectExprPkgRefs(node.rhs.get(), imported_pkgs, seen);
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          CollectExprPkgRefs(node.cond.get(), imported_pkgs, seen);
          CollectExprPkgRefs(node.then_expr.get(), imported_pkgs, seen);
          CollectExprPkgRefs(node.else_expr.get(), imported_pkgs, seen);
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          CollectExprPkgRefs(node.callee.get(), imported_pkgs, seen);
          for (const ExprPtr& a : node.args) {
            CollectExprPkgRefs(a.get(), imported_pkgs, seen);
          }
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          AddUniqueName(imported_pkgs, seen, node.package_scope);
          collect_scope_chain(node.scope_chain);
          if (node.target_data_type != nullptr) {
            CollectDataTypePkgRefs(*node.target_data_type, imported_pkgs, seen);
          }
          CollectExprPkgRefs(node.width_expr.get(), imported_pkgs, seen);
          CollectExprPkgRefs(node.operand.get(), imported_pkgs, seen);
        } else if constexpr (std::is_same_v<T, AssignPatternExpr>) {
          AddUniqueName(imported_pkgs, seen, node.package_scope);
          collect_scope_chain(node.scope_chain);
          if (node.target_data_type != nullptr) {
            CollectDataTypePkgRefs(*node.target_data_type, imported_pkgs, seen);
          }
          CollectExprPkgRefs(node.size_expr.get(), imported_pkgs, seen);
          for (const PatternItem& it : node.items) {
            CollectExprPkgRefs(it.key_expr.get(), imported_pkgs, seen);
            CollectExprPkgRefs(it.value.get(), imported_pkgs, seen);
          }
        } else if constexpr (std::is_same_v<T, TypeArgExpr>) {
          if (node.type != nullptr) {
            CollectDataTypePkgRefs(*node.type, imported_pkgs, seen);
          }
        } else if constexpr (std::is_same_v<T, TypeOpExpr>) {
          if (node.data_type != nullptr) {
            CollectDataTypePkgRefs(*node.data_type, imported_pkgs, seen);
          }
          CollectExprPkgRefs(node.expr.get(), imported_pkgs, seen);
        }
      },
      expr->node);
}

void CollectDataTypePkgRefs(const DataType& dt, std::vector<std::string>& imported_pkgs,
                            std::unordered_set<std::string>& seen) {
  AddUniqueName(imported_pkgs, seen, dt.package_name);
  for (const ScopeSegment& seg : dt.scope_segments) {
    for (const ClassParamArg& arg : seg.param_args) {
      if (arg.type_val != nullptr) {
        CollectDataTypePkgRefs(*arg.type_val, imported_pkgs, seen);
      }
      CollectExprPkgRefs(arg.expr_val.get(), imported_pkgs, seen);
    }
  }
  for (const ClassParamArg& arg : dt.class_param_args) {
    if (arg.type_val != nullptr) {
      CollectDataTypePkgRefs(*arg.type_val, imported_pkgs, seen);
    }
    CollectExprPkgRefs(arg.expr_val.get(), imported_pkgs, seen);
  }
  for (const StructFieldDecl& f : dt.struct_fields) {
    if (f.type != nullptr) {
      CollectDataTypePkgRefs(*f.type, imported_pkgs, seen);
    }
  }
  if (dt.enum_base != nullptr) {
    CollectDataTypePkgRefs(*dt.enum_base, imported_pkgs, seen);
  }
}

void CollectItemPkgRefs(const ModuleItem& mi, std::vector<std::string>& imported_pkgs,
                        std::unordered_set<std::string>& seen) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ImportDecl>) {
          AddUniqueName(imported_pkgs, seen, node.package_name);
        } else if constexpr (std::is_same_v<T, ParamDecl>) {
          CollectDataTypePkgRefs(node.type, imported_pkgs, seen);
        } else if constexpr (std::is_same_v<T, VarDecl>) {
          CollectDataTypePkgRefs(node.type, imported_pkgs, seen);
        } else if constexpr (std::is_same_v<T, TypedefDecl>) {
          CollectDataTypePkgRefs(node.type, imported_pkgs, seen);
        } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
          CollectDataTypePkgRefs(node.return_type, imported_pkgs, seen);
          for (const SubprogramArg& arg : node.args) {
            CollectDataTypePkgRefs(arg.type, imported_pkgs, seen);
          }
        } else if constexpr (std::is_same_v<T, ClassDecl>) {
          for (const ImportDecl& imp : node.imports) {
            AddUniqueName(imported_pkgs, seen, imp.package_name);
          }
          for (const TypedefDecl& td : node.typedefs) {
            CollectDataTypePkgRefs(td.type, imported_pkgs, seen);
          }
          for (const VarDecl& f : node.fields) {
            CollectDataTypePkgRefs(f.type, imported_pkgs, seen);
          }
          for (const SubprogramDecl& m : node.methods) {
            CollectDataTypePkgRefs(m.return_type, imported_pkgs, seen);
            for (const SubprogramArg& arg : m.args) {
              CollectDataTypePkgRefs(arg.type, imported_pkgs, seen);
            }
          }
        } else if constexpr (std::is_same_v<T, GenerateIfDecl>) {
          for (const ModuleItem& sub : node.then_items) {
            CollectItemPkgRefs(sub, imported_pkgs, seen);
          }
          for (const ModuleItem& sub : node.else_items) {
            CollectItemPkgRefs(sub, imported_pkgs, seen);
          }
        } else if constexpr (std::is_same_v<T, GenerateForDecl>) {
          for (const ModuleItem& sub : node.body_items) {
            CollectItemPkgRefs(sub, imported_pkgs, seen);
          }
        }
      },
      mi.node);
}

[[nodiscard]] sv::query::UnitDepSummary BuildDepSummary(const ParsedUnitArtifact& art) {
  sv::query::UnitDepSummary summary;
  summary.path = art.path;
  summary.included_files = art.included_files;
  summary.interface_hash = art.interface_hash;

  std::unordered_set<std::string> seen_pkgs;
  std::unordered_set<std::string> seen_imports;
  std::unordered_set<std::string> seen_units;

  for (const ModuleItem& item : art.unit.unit_items) {
    CollectItemPkgRefs(item, summary.imported_packages, seen_imports);
  }
  for (const PackageDecl& pkg : art.unit.packages) {
    AddUniqueName(summary.defined_packages, seen_pkgs, pkg.name);
    AddUniqueName(summary.defined_units, seen_units, pkg.name);
    for (const ModuleItem& item : pkg.items) {
      CollectItemPkgRefs(item, summary.imported_packages, seen_imports);
    }
  }
  for (const ModuleDecl& mod : art.unit.modules) {
    AddUniqueName(summary.defined_units, seen_units, mod.name);
    for (const PortDecl& port : mod.ports) {
      CollectDataTypePkgRefs(port.type, summary.imported_packages, seen_imports);
    }
    for (const ParamDecl& p : mod.params) {
      CollectDataTypePkgRefs(p.type, summary.imported_packages, seen_imports);
    }
    for (const ModuleItem& item : mod.items) {
      CollectItemPkgRefs(item, summary.imported_packages, seen_imports);
    }
  }
  return summary;
}

[[nodiscard]] uint64_t ComputeUnitInputHash(
    std::string_view norm_path, const VfsFileEntry& file_entry, const FeatureFlags& features,
    const PreprocessOptions& pp_opts, const sv::query::FilelistResult& filelist,
    const sv::query::CompilationGraph& graph, const sv::VfsSnapshot& vfs,
    Durability& out_durability) {
  out_durability = file_entry.durability;
  uint64_t h = HashCombineStr(14695981039346656037ULL, norm_path);
  h = sv::query::HashCombine(h, file_entry.content_hash);
  h = sv::query::HashCombine(
      h, (features.enable_crv ? 1ULL : 0ULL) | (features.enable_coverage ? 2ULL : 0ULL));
  h = sv::query::HashCombine(h, static_cast<uint64_t>(features.edition));
  h = sv::query::HashCombine(
      h, (pp_opts.vcs_compat_ops ? 1ULL : 0ULL) | (pp_opts.record_metadata ? 2ULL : 0ULL));
  h = sv::query::HashCombine(h, static_cast<uint64_t>(pp_opts.max_include_depth));
  h = sv::query::HashCombine(h, static_cast<uint64_t>(pp_opts.max_macro_depth));

  std::vector<std::string> sorted_defs;
  sorted_defs.reserve(pp_opts.initial_defines.size() + filelist.defines.size());
  auto push_def = [&](const std::string& k, const std::string& v) {
    std::string entry;
    entry.reserve(k.size() + 1u + v.size());
    entry.append(k);
    entry.push_back('=');
    entry.append(v);
    sorted_defs.push_back(std::move(entry));
  };
  for (const auto& [k, v] : filelist.defines) {
    push_def(k, v);
  }
  for (const auto& [k, v] : pp_opts.initial_defines) {
    push_def(k, v);
  }
  std::ranges::sort(sorted_defs);
  for (const std::string& d : sorted_defs) {
    h = HashCombineStr(h, d);
  }
  for (const std::string& inc_dir : filelist.include_dirs) {
    h = HashCombineStr(h, inc_dir);
  }

  if (const auto* prev = graph.GetUnit(norm_path); prev != nullptr) {
    for (const std::string& inc : prev->included_files) {
      h = HashCombineStr(h, inc);
      if (const auto inc_entry = vfs.GetEntry(inc); inc_entry.has_value()) {
        h = sv::query::HashCombine(h, inc_entry->content_hash);
        if (static_cast<uint8_t>(inc_entry->durability) < static_cast<uint8_t>(out_durability)) {
          out_durability = inc_entry->durability;
        }
      } else if (auto disk = ReadDiskFile(inc); disk.has_value()) {
        h = sv::query::HashCombine(h, sv::Fnv1a64(*disk));
      } else {
        h = sv::query::HashCombine(h, 0ULL);
      }
    }

    // Mix imported package interface hashes across units in the graph.
    for (const std::string& imp_pkg : prev->imported_packages) {
      h = HashCombineStr(h, imp_pkg);
      h = sv::query::HashCombine(h, graph.PackageInterfaceHash(imp_pkg));
    }
  }
  return h;
}

[[nodiscard]] uint64_t ComputeSemanticHash(const ParsedUnitArtifact& art) noexcept {
  uint64_t h = art.interface_hash;
  h = sv::query::HashCombine(h, art.had_errors ? 1ULL : 0ULL);
  h = sv::query::HashCombine(h, static_cast<uint64_t>(art.diagnostics.size()));
  for (const std::string& inc : art.included_files) {
    h = HashCombineStr(h, inc);
  }
  h = sv::query::HashCombine(h, static_cast<uint64_t>(art.macro_defs.size()));
  h = sv::query::HashCombine(h, static_cast<uint64_t>(art.macro_refs.size()));
  h = sv::query::HashCombine(h, static_cast<uint64_t>(art.inactive_ranges.size()));
  h = sv::query::HashCombine(h, static_cast<uint64_t>(art.unit.modules.size()));
  h = sv::query::HashCombine(h, static_cast<uint64_t>(art.unit.packages.size()));
  h = sv::query::HashCombine(h, static_cast<uint64_t>(art.unit.unit_items.size()));
  h = sv::query::HashCombine(h, static_cast<uint64_t>(art.unit.configs.size()));
  return h;
}

/// Immutable read-only parse context shared safely across parallel workers.
struct ImmutableParseContext {
  std::shared_ptr<const sv::VfsSnapshot> vfs;
  std::vector<std::string> include_dirs;
  PreprocessOptions base_pp_opts;
  FeatureFlags features{};
};

[[nodiscard]] Status CheckCancelled(const CancellationToken* user_cancel,
                                    const sv::query::AnalysisSnapshot& snap,
                                    std::string_view operation) {
  if (user_cancel != nullptr && user_cancel->IsCancelled()) {
    return user_cancel->Check(operation);
  }
  return snap.CheckCancelled(operation);
}

[[nodiscard]] ImmutableParseContext BuildParseContext(
    const std::shared_ptr<const sv::VfsSnapshot>& vfs, const sv::query::FilelistResult& filelist,
    const PreprocessOptions& pp_opts, const FeatureFlags& features) {
  ImmutableParseContext ctx;
  ctx.vfs = vfs;
  ctx.include_dirs = filelist.include_dirs;
  ctx.base_pp_opts = pp_opts;
  for (const auto& [k, v] : filelist.defines) {
    ctx.base_pp_opts.initial_defines.try_emplace(k, v);
  }
  ctx.base_pp_opts.vfs.reset();
  ctx.base_pp_opts.diagnostics = nullptr;
  ctx.features = features;
  return ctx;
}

/// Preprocesses and parses a single compilation unit lock-free using worker-local
/// `SourceManager`, `DiagnosticBag`, and `Preprocessor` over immutable `ctx`.
[[nodiscard]] Result<ParsedUnitArtifact> ParseUnitLockFree(const std::string& norm_path,
                                                           const ImmutableParseContext& ctx,
                                                           const CancellationToken* user_cancel,
                                                           const CancellationToken* snap_cancel) {
  if (user_cancel != nullptr && user_cancel->IsCancelled()) {
    return std::unexpected(user_cancel->Check("sv.parse_unit").error());
  }
  if (snap_cancel != nullptr && snap_cancel->IsCancelled()) {
    return std::unexpected(snap_cancel->Check("sv.parse_unit").error());
  }

  SourceManager sm;
  sm.SetVfsSnapshot(ctx.vfs);
  for (const std::string& inc_dir : ctx.include_dirs) {
    sm.AddIncludeDir(inc_dir);
  }

  SV_ASSIGN_OR_RETURN(uint32_t root_fid, sm.LoadFile(norm_path));

  DiagnosticBag bag;
  PreprocessOptions pp = ctx.base_pp_opts;
  pp.vfs = ctx.vfs;
  pp.diagnostics = &bag;

  Preprocessor preproc(sm, std::move(pp));
  auto pp_res = preproc.PreprocessFiles({root_fid});

  ParsedUnitArtifact art;
  art.path = norm_path;

  if (!pp_res.has_value()) {
    bag.Emit(Diagnostic::FromError(pp_res.error()));
    art.had_errors = true;
  } else {
    RecoveringParseResult parsed = ParseTokensRecovering(*pp_res, ctx.features, &sm, bag);
    art.unit = std::move(parsed.unit);
    art.had_errors = parsed.had_errors || bag.HasErrors();
    art.macro_defs = std::move(pp_res->macro_defs);
    art.macro_refs = std::move(pp_res->macro_refs);
    art.inactive_ranges = std::move(pp_res->inactive_ranges);
  }

  art.diagnostics = bag.Diagnostics();
  for (const SourceFile& sf : sm.Files()) {
    std::string inc_norm = NormalizePath(sf.path);
    if (!inc_norm.empty() && inc_norm != norm_path &&
        std::ranges::find(art.included_files, inc_norm) == art.included_files.end()) {
      art.included_files.push_back(std::move(inc_norm));
    }
  }
  art.interface_hash = ComputeInterfaceHash(art.unit, art.had_errors);
  return art;
}

/// Partitions normalized unit paths into deterministic package-dependency strata
/// using Kahn level-by-level decomposition over `graph`.
///
/// Units within each stratum have zero unresolved package dependencies on each
/// other and are ordered lexicographically for deterministic execution and commit.
[[nodiscard]] std::vector<std::vector<std::string>> BuildDependencyStrata(
    const std::vector<std::string>& unit_paths, const sv::query::CompilationGraph& graph) {
  std::vector<std::string> sorted_units = unit_paths;
  std::ranges::sort(sorted_units);
  const auto unique_tail = std::ranges::unique(sorted_units);
  sorted_units.erase(unique_tail.begin(), unique_tail.end());

  const size_t n = sorted_units.size();
  if (n == 0u) {
    return {};
  }

  std::unordered_map<std::string_view, std::vector<size_t>> pkg_to_definers;
  for (size_t i = 0u; i < n; ++i) {
    const auto* summary = graph.GetUnit(sorted_units[i]);
    if (summary == nullptr) {
      continue;
    }
    for (const std::string& pkg : summary->defined_packages) {
      if (!pkg.empty()) {
        pkg_to_definers[pkg].push_back(i);
      }
    }
  }

  std::vector<std::vector<size_t>> adj(n);
  std::vector<size_t> in_degree(n, 0u);
  for (size_t u = 0u; u < n; ++u) {
    const auto* summary = graph.GetUnit(sorted_units[u]);
    if (summary == nullptr) {
      continue;
    }
    std::unordered_set<size_t> preds;
    for (const std::string& pkg : summary->imported_packages) {
      const auto dit = pkg_to_definers.find(pkg);
      if (dit == pkg_to_definers.end()) {
        continue;
      }
      for (const size_t def_idx : dit->second) {
        if (def_idx != u && preds.insert(def_idx).second) {
          adj[def_idx].push_back(u);
          ++in_degree[u];
        }
      }
    }
  }

  std::vector<size_t> current;
  current.reserve(n);
  for (size_t i = 0u; i < n; ++i) {
    if (in_degree[i] == 0u) {
      current.push_back(i);
    }
  }

  std::vector<bool> emitted(n, false);
  std::vector<std::vector<std::string>> strata;
  while (!current.empty()) {
    std::ranges::sort(current);
    std::vector<std::string> level;
    level.reserve(current.size());
    std::vector<size_t> next;
    for (const size_t idx : current) {
      if (emitted[idx]) {
        continue;
      }
      emitted[idx] = true;
      level.push_back(sorted_units[idx]);
      for (const size_t succ : adj[idx]) {
        if (in_degree[succ] > 0u) {
          --in_degree[succ];
          if (in_degree[succ] == 0u) {
            next.push_back(succ);
          }
        }
      }
    }
    if (!level.empty()) {
      strata.push_back(std::move(level));
    }
    current = std::move(next);
  }

  // Deterministic fallback for cyclic package imports.
  std::vector<std::string> cycle_stratum;
  for (size_t i = 0u; i < n; ++i) {
    if (!emitted[i]) {
      cycle_stratum.push_back(sorted_units[i]);
    }
  }
  if (!cycle_stratum.empty()) {
    strata.push_back(std::move(cycle_stratum));
  }

  return strata;
}

}  // namespace

WorkspaceDriver::WorkspaceDriver(sv::query::AnalysisHost& host, FeatureFlags features,
                                 PreprocessOptions pp_opts)
    : host_(host), features_(features), pp_opts_(std::move(pp_opts)) {}

Status WorkspaceDriver::LoadFromFilelist(sv::query::FilelistResult filelist) {
  filelist_ = std::move(filelist);
  for (std::string& f : filelist_.files) {
    f = NormalizePath(f);
  }
  for (std::string& inc : filelist_.include_dirs) {
    inc = NormalizePath(inc);
  }
  for (const auto& [k, v] : filelist_.defines) {
    pp_opts_.initial_defines.try_emplace(k, v);
  }

  const auto snap = host_.Snapshot();
  std::vector<sv::query::FileDelta> deltas;
  for (const std::string& f : filelist_.files) {
    if (f.empty() || snap.Vfs().Exists(f)) {
      continue;
    }
    if (auto disk = ReadDiskFile(f); disk.has_value()) {
      deltas.push_back(sv::query::FileDelta{
          .path = f,
          .content = std::move(*disk),
          .durability = Durability::kLow,
      });
    }
  }
  if (!deltas.empty()) {
    host_.ApplyChange(deltas);
  }

  graph_ = sv::query::CompilationGraph{};
  parsed_units_.clear();
  last_input_hashes_.clear();
  for (const std::string& f : filelist_.files) {
    if (!f.empty()) {
      graph_.UpsertUnit(sv::query::UnitDepSummary{.path = f});
    }
  }
  return OkStatus();
}

Result<std::shared_ptr<const ParsedUnitArtifact>> WorkspaceDriver::ParseUnit(
    std::string_view path) {
  const std::string norm_path = NormalizePath(path);
  if (norm_path.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "empty unit path"));
  }

  auto snap = host_.Snapshot();
  auto file_entry = snap.Vfs().GetEntry(norm_path);
  if (!file_entry.has_value()) {
    SV_ASSIGN_OR_RETURN(std::string disk, ReadDiskFile(norm_path));
    host_.SetFile(norm_path, std::move(disk), Durability::kLow);
    snap = host_.Snapshot();
    file_entry = snap.Vfs().GetEntry(norm_path);
    if (!file_entry.has_value()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, sv::Format("unit '{}' missing from VFS", norm_path)));
    }
  }

  const ImmutableParseContext parse_ctx =
      BuildParseContext(snap.VfsPtr(), filelist_, pp_opts_, features_);
  auto parse_fresh = [&](const sv::query::AnalysisSnapshot& s) -> Result<ParsedUnitArtifact> {
    return ParseUnitLockFree(norm_path, parse_ctx, nullptr, &s.CancelToken());
  };

  if (!parsed_units_.contains(norm_path)) {
    SV_RETURN_IF_ERROR(snap.CheckCancelled("sv.parse_unit"));
    SV_ASSIGN_OR_RETURN(ParsedUnitArtifact initial_art, parse_fresh(snap));
    graph_.UpsertUnit(BuildDepSummary(initial_art));
    Durability dep_durability = file_entry->durability;
    const uint64_t full_input_hash = ComputeUnitInputHash(
        norm_path, *file_entry, features_, pp_opts_, filelist_, graph_, snap.Vfs(), dep_durability);
    auto semantic_hash_fn = [&](const ParsedUnitArtifact& art) -> uint64_t {
      return sv::query::HashCombine(full_input_hash, ComputeSemanticHash(art));
    };
    SV_ASSIGN_OR_RETURN(auto artifact,
                        snap.Memoize<ParsedUnitArtifact>(
                            "sv.parse_unit", norm_path, dep_durability, full_input_hash,
                            [&](const sv::query::AnalysisSnapshot&) -> Result<ParsedUnitArtifact> {
                              return std::move(initial_art);
                            },
                            semantic_hash_fn));
    parsed_units_.insert(norm_path);
    last_input_hashes_[norm_path] = full_input_hash;
    return artifact;
  }

  Durability dep_durability = file_entry->durability;
  const uint64_t input_hash = ComputeUnitInputHash(norm_path, *file_entry, features_, pp_opts_,
                                                   filelist_, graph_, snap.Vfs(), dep_durability);

  auto semantic_hash_fn = [&](const ParsedUnitArtifact& art) -> uint64_t {
    return sv::query::HashCombine(input_hash, ComputeSemanticHash(art));
  };

  SV_ASSIGN_OR_RETURN(auto artifact,
                      snap.Memoize<ParsedUnitArtifact>("sv.parse_unit", norm_path, dep_durability,
                                                       input_hash, parse_fresh, semantic_hash_fn));

  graph_.UpsertUnit(BuildDepSummary(*artifact));
  last_input_hashes_[norm_path] = input_hash;
  return artifact;
}

Result<std::vector<std::shared_ptr<const ParsedUnitArtifact>>> WorkspaceDriver::ParseAll() {
  return ParseAll(WorkspaceParseOptions{});
}

Result<std::vector<std::shared_ptr<const ParsedUnitArtifact>>> WorkspaceDriver::ParseAll(
    const WorkspaceParseOptions& opts) {
  if (opts.cancel != nullptr && opts.cancel->IsCancelled()) {
    return std::unexpected(opts.cancel->Check("sv.parse_all").error());
  }

  // 1. Collect all unique normalized unit paths from graph and filelist.
  std::vector<std::string> all_units;
  std::unordered_set<std::string> seen;
  if (graph_.UnitCount() > 0u) {
    for (const std::string& p : graph_.PackageTopologicalOrder()) {
      if (!p.empty() && seen.insert(p).second) {
        all_units.push_back(p);
      }
    }
  }
  for (const std::string& f : filelist_.files) {
    const std::string norm = NormalizePath(f);
    if (!norm.empty() && seen.insert(norm).second) {
      all_units.push_back(norm);
    }
  }

  if (all_units.empty()) {
    return std::vector<std::shared_ptr<const ParsedUnitArtifact>>{};
  }

  // 2. Partition into deterministic package-dependency strata.
  const std::vector<std::vector<std::string>> strata = BuildDependencyStrata(all_units, graph_);

  // 3. Ingest any missing on-disk units into host VFS on the main thread before
  //    capturing a single immutable snapshot for lock-free worker execution.
  {
    const auto pre_snap = host_.Snapshot();
    SV_RETURN_IF_ERROR(CheckCancelled(opts.cancel, pre_snap, "sv.parse_all"));
    std::vector<sv::query::FileDelta> disk_deltas;
    for (const auto& stratum : strata) {
      for (const std::string& norm_path : stratum) {
        SV_RETURN_IF_ERROR(CheckCancelled(opts.cancel, pre_snap, "sv.parse_all"));
        if (!pre_snap.Vfs().Exists(norm_path)) {
          SV_ASSIGN_OR_RETURN(std::string disk, ReadDiskFile(norm_path));
          disk_deltas.push_back(sv::query::FileDelta{
              .path = norm_path,
              .content = std::move(disk),
              .durability = Durability::kLow,
          });
        }
      }
    }
    if (!disk_deltas.empty()) {
      host_.ApplyChange(disk_deltas);
    }
  }

  const auto snap = host_.Snapshot();
  SV_RETURN_IF_ERROR(CheckCancelled(opts.cancel, snap, "sv.parse_all"));

  const ImmutableParseContext parse_ctx =
      BuildParseContext(snap.VfsPtr(), filelist_, pp_opts_, features_);

  std::optional<sv::WorkPool> pool;
  auto ensure_pool = [&]() -> sv::WorkPool& {
    if (!pool.has_value()) {
      pool.emplace(opts.worker_count);
    }
    return *pool;
  };

  std::unordered_map<std::string, std::shared_ptr<const ParsedUnitArtifact>> committed_artifacts;
  committed_artifacts.reserve(all_units.size());
  std::unordered_set<std::string> committed_paths;
  committed_paths.reserve(all_units.size());
  std::unordered_set<std::string> refresh_needed;

  // Deterministic Stratum-Parallel Fork-Join Pipeline:
  //   (a) Resolve memoized cache hits sequentially on main thread.
  //   (b) Preprocess & parse all cache misses in parallel on `WorkPool` over
  //       immutable read-only inputs with worker-local `SourceManager`.
  //   (c) Commit `CompilationGraph` summaries and `AnalysisHost` memo entries
  //       sequentially on the main thread in deterministic index order.
  auto execute_stratum = [&](const std::vector<std::string>& stratum) -> Status {
    SV_RETURN_IF_ERROR(CheckCancelled(opts.cancel, snap, "sv.parse_all"));

    struct StratumEntry {
      std::string path;
      VfsFileEntry file_entry;
      uint64_t prev_interface_hash = 0;
      std::shared_ptr<const ParsedUnitArtifact> artifact;
    };

    std::vector<StratumEntry> entries;
    entries.reserve(stratum.size());
    std::vector<size_t> miss_indices;

    // (a) Main-thread cache-hit fast path.
    for (const std::string& norm_path : stratum) {
      SV_RETURN_IF_ERROR(CheckCancelled(opts.cancel, snap, "sv.parse_all"));

      auto file_entry = snap.Vfs().GetEntry(norm_path);
      if (!file_entry.has_value()) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, sv::Format("unit '{}' missing from VFS", norm_path)));
      }

      const uint64_t prev_hash = [&]() -> uint64_t {
        const auto* prev = graph_.GetUnit(norm_path);
        return prev != nullptr ? prev->interface_hash : 0ULL;
      }();

      StratumEntry entry;
      entry.path = norm_path;
      entry.file_entry = std::move(*file_entry);
      entry.prev_interface_hash = prev_hash;

      if (parsed_units_.contains(norm_path)) {
        Durability dep_durability = entry.file_entry.durability;
        const uint64_t input_hash =
            ComputeUnitInputHash(norm_path, entry.file_entry, features_, pp_opts_, filelist_,
                                 graph_, snap.Vfs(), dep_durability);
        const auto hit_it = last_input_hashes_.find(norm_path);
        if (hit_it != last_input_hashes_.end() && hit_it->second == input_hash &&
            snap.LastChangedAt("sv.parse_unit", norm_path).has_value()) {
          bool recomputed_on_hit_path = false;
          auto semantic_hash_fn = [&](const ParsedUnitArtifact& art) -> uint64_t {
            return sv::query::HashCombine(input_hash, ComputeSemanticHash(art));
          };
          auto memo_res = snap.Memoize<ParsedUnitArtifact>(
              "sv.parse_unit", norm_path, dep_durability, input_hash,
              [&](const sv::query::AnalysisSnapshot&) -> Result<ParsedUnitArtifact> {
                recomputed_on_hit_path = true;
                return ParseUnitLockFree(norm_path, parse_ctx, opts.cancel, &snap.CancelToken());
              },
              semantic_hash_fn);
          if (!memo_res.has_value()) {
            return std::unexpected(std::move(memo_res.error()));
          }
          entry.artifact = std::move(*memo_res);
          if (recomputed_on_hit_path) {
            graph_.UpsertUnit(BuildDepSummary(*entry.artifact));
          }
        }
      }

      const size_t idx = entries.size();
      if (entry.artifact == nullptr) {
        miss_indices.push_back(idx);
      }
      entries.push_back(std::move(entry));
    }

    // (b) Fork-join parallel lex/preprocess/parse of all cache misses in this stratum.
    if (!miss_indices.empty()) {
      SV_RETURN_IF_ERROR(CheckCancelled(opts.cancel, snap, "sv.parse_all"));
      const CancellationToken* pool_cancel =
          (opts.cancel != nullptr) ? opts.cancel : &snap.CancelToken();
      const CancellationToken* snap_cancel_ptr = &snap.CancelToken();

      std::vector<ParsedUnitArtifact> parsed_misses;
      if (miss_indices.size() >= 2u && opts.worker_count != 1u) {
        auto mapped = ensure_pool().ParallelMap<ParsedUnitArtifact>(
            miss_indices.size(), pool_cancel, [&](size_t work_idx) -> Result<ParsedUnitArtifact> {
              const std::string& unit_path = entries[miss_indices[work_idx]].path;
              return ParseUnitLockFree(unit_path, parse_ctx, opts.cancel, snap_cancel_ptr);
            });
        if (!mapped.has_value()) {
          return std::unexpected(std::move(mapped.error()));
        }
        parsed_misses = std::move(*mapped);
      } else {
        parsed_misses.reserve(miss_indices.size());
        for (const size_t idx : miss_indices) {
          SV_RETURN_IF_ERROR(CheckCancelled(opts.cancel, snap, "sv.parse_all"));
          SV_ASSIGN_OR_RETURN(
              ParsedUnitArtifact art,
              ParseUnitLockFree(entries[idx].path, parse_ctx, opts.cancel, snap_cancel_ptr));
          parsed_misses.push_back(std::move(art));
        }
      }

      // (c1) Sequential main-thread commit: upsert all dependency summaries in
      //      deterministic stratum order so newly discovered intra-stratum package
      //      interface hashes settle before memo commit.
      for (size_t m = 0u; m < miss_indices.size(); ++m) {
        graph_.UpsertUnit(BuildDepSummary(parsed_misses[m]));
      }

      // (c2) Sequential main-thread commit: store memoized artifacts into AnalysisHost.
      for (size_t m = 0u; m < miss_indices.size(); ++m) {
        SV_RETURN_IF_ERROR(CheckCancelled(opts.cancel, snap, "sv.parse_all"));
        StratumEntry& entry = entries[miss_indices[m]];
        ParsedUnitArtifact& raw_art = parsed_misses[m];

        Durability dep_durability = entry.file_entry.durability;
        const uint64_t commit_input_hash =
            ComputeUnitInputHash(entry.path, entry.file_entry, features_, pp_opts_, filelist_,
                                 graph_, snap.Vfs(), dep_durability);
        auto semantic_hash_fn = [&](const ParsedUnitArtifact& art) -> uint64_t {
          return sv::query::HashCombine(commit_input_hash, ComputeSemanticHash(art));
        };
        SV_ASSIGN_OR_RETURN(
            auto memoized,
            snap.Memoize<ParsedUnitArtifact>(
                "sv.parse_unit", entry.path, dep_durability, commit_input_hash,
                [&](const sv::query::AnalysisSnapshot&) -> Result<ParsedUnitArtifact> {
                  return std::move(raw_art);
                },
                semantic_hash_fn));
        parsed_units_.insert(entry.path);
        last_input_hashes_[entry.path] = commit_input_hash;
        entry.artifact = std::move(memoized);
      }
    }

    // (d) Record committed artifacts and detect any earlier-stratum importers whose
    //     settled package input hash changed due to a newly discovered or modified package.
    for (StratumEntry& entry : entries) {
      committed_artifacts[entry.path] = entry.artifact;
      committed_paths.insert(entry.path);
      if (entry.artifact->interface_hash != entry.prev_interface_hash) {
        const auto* sum = graph_.GetUnit(entry.path);
        if (sum != nullptr && !sum->defined_packages.empty()) {
          for (const std::string& dep_path :
               graph_.AffectedUnits(std::array<std::string_view, 1>{entry.path})) {
            if (dep_path != entry.path && committed_paths.contains(dep_path)) {
              const auto file_it = snap.Vfs().GetEntry(dep_path);
              if (file_it.has_value()) {
                Durability dep_dur = file_it->durability;
                const uint64_t latest_hash =
                    ComputeUnitInputHash(dep_path, *file_it, features_, pp_opts_, filelist_, graph_,
                                         snap.Vfs(), dep_dur);
                const auto hit_it = last_input_hashes_.find(dep_path);
                if (hit_it == last_input_hashes_.end() || hit_it->second != latest_hash) {
                  refresh_needed.insert(dep_path);
                }
              }
            }
          }
        }
      }
    }

    return OkStatus();
  };

  for (const auto& stratum : strata) {
    SV_RETURN_IF_ERROR(execute_stratum(stratum));
  }

  // 4. Re-synchronize any earlier-stratum importers invalidated by newly introduced
  //    cross-stratum package edges.
  if (!refresh_needed.empty()) {
    std::vector<std::string> to_refresh(refresh_needed.begin(), refresh_needed.end());
    refresh_needed.clear();
    const auto refresh_strata = BuildDependencyStrata(to_refresh, graph_);
    for (const auto& rstratum : refresh_strata) {
      SV_RETURN_IF_ERROR(execute_stratum(rstratum));
    }
  }

  // 5. Return artifacts in deterministic package-topological order.
  std::vector<std::string> final_order;
  std::unordered_set<std::string> emitted;
  final_order.reserve(all_units.size());
  emitted.reserve(all_units.size());
  for (const std::string& p : graph_.PackageTopologicalOrder()) {
    if (committed_artifacts.contains(p) && emitted.insert(p).second) {
      final_order.push_back(p);
    }
  }
  for (const std::string& p : all_units) {
    if (committed_artifacts.contains(p) && emitted.insert(p).second) {
      final_order.push_back(p);
    }
  }

  std::vector<std::shared_ptr<const ParsedUnitArtifact>> results;
  results.reserve(final_order.size());
  for (const std::string& p : final_order) {
    results.push_back(committed_artifacts.at(p));
  }
  return results;
}

std::vector<std::string> WorkspaceDriver::ApplyFileEdit(std::string_view path,
                                                        std::optional<std::string> content,
                                                        Durability durability) {
  const std::string norm_path = NormalizePath(path);
  if (norm_path.empty()) {
    return {};
  }

  if (content.has_value()) {
    host_.SetFile(norm_path, std::move(*content), durability);
    return graph_.AffectedUnits(std::array<std::string_view, 1>{norm_path});
  }

  std::vector<std::string> affected =
      graph_.AffectedUnits(std::array<std::string_view, 1>{norm_path});
  host_.RemoveFile(norm_path);
  graph_.RemoveUnit(norm_path);
  parsed_units_.erase(norm_path);
  last_input_hashes_.erase(norm_path);
  std::erase(affected, norm_path);
  return affected;
}

namespace {

std::string StripLibMapComments(std::string_view src) {
  std::string out;
  out.reserve(src.size());
  size_t i = 0;
  while (i < src.size()) {
    const bool prev_delim = (i == 0) || src[i - 1] == ' ' || src[i - 1] == '\t' ||
                            src[i - 1] == '\r' || src[i - 1] == '\n' || src[i - 1] == ';' ||
                            src[i - 1] == ',';
    if (prev_delim && i + 1 < src.size() && src[i] == '/' && src[i + 1] == '/') {
      i += 2;
      while (i < src.size() && src[i] != '\n') {
        ++i;
      }
    } else if (prev_delim && i + 1 < src.size() && src[i] == '/' && src[i + 1] == '*') {
      i += 2;
      while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/')) {
        ++i;
      }
      if (i + 1 < src.size()) {
        i += 2;
      }
    } else {
      out.push_back(src[i]);
      ++i;
    }
  }
  return out;
}

std::vector<std::string> TokenizeLibMap(std::string_view src) {
  const std::string clean = StripLibMapComments(src);
  std::vector<std::string> toks;
  std::string cur;
  for (size_t i = 0; i < clean.size(); ++i) {
    const char c = clean[i];
    if (c == ';' || c == ',') {
      if (!cur.empty()) {
        toks.push_back(std::move(cur));
        cur.clear();
      }
      toks.emplace_back(1, c);
    } else if (c == '"') {
      if (!cur.empty()) {
        toks.push_back(std::move(cur));
        cur.clear();
      }
      std::string q;
      ++i;
      while (i < clean.size() && clean[i] != '"') {
        q.push_back(clean[i]);
        ++i;
      }
      toks.push_back(std::move(q));
    } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      if (!cur.empty()) {
        toks.push_back(std::move(cur));
        cur.clear();
      }
    } else {
      cur.push_back(c);
    }
  }
  if (!cur.empty()) {
    toks.push_back(std::move(cur));
  }
  return toks;
}

bool GlobMatchLibSpec(std::string_view pattern, std::string_view text) {
  std::string norm;
  norm.reserve(pattern.size());
  for (size_t i = 0; i < pattern.size();) {
    if (i + 2 < pattern.size() && pattern[i] == '.' && pattern[i + 1] == '.' &&
        pattern[i + 2] == '.') {
      norm.push_back('*');
      i += 3;
    } else {
      norm.push_back(pattern[i]);
      ++i;
    }
  }
  size_t pi = 0;
  size_t ti = 0;
  size_t star_p = std::string::npos;
  size_t star_t = 0;
  while (ti < text.size()) {
    if (pi < norm.size() && (norm[pi] == '?' || norm[pi] == text[ti])) {
      ++pi;
      ++ti;
    } else if (pi < norm.size() && norm[pi] == '*') {
      star_p = pi++;
      star_t = ti;
    } else if (star_p != std::string::npos) {
      ti = ++star_t;
      pi = star_p + 1;
    } else {
      return false;
    }
  }
  while (pi < norm.size() && norm[pi] == '*') {
    ++pi;
  }
  return pi == norm.size();
}

std::string ResolveLibSpecPath(std::string_view spec, std::string_view base_dir) {
  std::filesystem::path p(spec);
  if (p.is_absolute()) {
    return p.lexically_normal().string();
  }
  return (std::filesystem::path(base_dir) / p).lexically_normal().string();
}

std::string CanonicalOrLexical(const std::filesystem::path& p) {
  std::error_code ec;
  auto c = std::filesystem::weakly_canonical(p, ec);
  if (!ec) {
    return c.string();
  }
  return p.lexically_normal().string();
}

std::vector<std::string> ExpandLibSpecFiles(std::string_view spec) {
  std::vector<std::string> out;
  const bool has_wc = (spec.find('*') != std::string_view::npos) ||
                      (spec.find('?') != std::string_view::npos) ||
                      (spec.find("...") != std::string_view::npos);
  if (!has_wc) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(std::filesystem::path(spec), ec)) {
      out.emplace_back(spec);
    }
    return out;
  }
  size_t first_wc = spec.size();
  for (const std::string_view pat : {"*", "?", "..."}) {
    if (const size_t pos = spec.find(pat); pos != std::string_view::npos && pos < first_wc) {
      first_wc = pos;
    }
  }
  const std::string_view prefix = spec.substr(0, first_wc);
  const size_t slash = prefix.find_last_of("/\\");
  std::filesystem::path root = (slash == std::string_view::npos)
                                   ? std::filesystem::path(".")
                                   : (slash == 0 ? std::filesystem::path("/")
                                                 : std::filesystem::path(prefix.substr(0, slash)));
  std::error_code ec;
  if (!std::filesystem::exists(root, ec)) {
    return out;
  }
  const bool recursive = (spec.find("...") != std::string_view::npos);
  if (recursive) {
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root, ec)) {
      if (entry.is_regular_file(ec)) {
        const std::string ps = entry.path().lexically_normal().string();
        if (GlobMatchLibSpec(spec, ps)) {
          out.push_back(ps);
        }
      }
    }
  } else {
    for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
      if (entry.is_regular_file(ec)) {
        const std::string ps = entry.path().lexically_normal().string();
        if (GlobMatchLibSpec(spec, ps)) {
          out.push_back(ps);
        }
      }
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}

void ParseLibMapInner(std::string_view src, std::string_view base_dir, LibMap& out,
                      std::unordered_set<std::string>& visited) {
  const std::vector<std::string> toks = TokenizeLibMap(src);
  size_t i = 0;
  while (i < toks.size()) {
    if (toks[i] == "library") {
      ++i;
      if (i >= toks.size()) {
        break;
      }
      LibMapDecl decl;
      decl.name = toks[i++];
      bool in_incdir = false;
      while (i < toks.size() && toks[i] != ";") {
        if (toks[i] == ",") {
          ++i;
          continue;
        }
        if (toks[i] == "-incdir") {
          in_incdir = true;
          ++i;
          continue;
        }
        const std::string resolved = ResolveLibSpecPath(toks[i++], base_dir);
        if (in_incdir) {
          decl.incdirs.push_back(resolved);
        } else {
          decl.file_specs.push_back(resolved);
        }
      }
      if (i < toks.size() && toks[i] == ";") {
        ++i;
      }
      out.decls.push_back(std::move(decl));
    } else if (toks[i] == "include") {
      ++i;
      std::vector<std::string> inc_specs;
      while (i < toks.size() && toks[i] != ";") {
        if (toks[i] != ",") {
          inc_specs.push_back(ResolveLibSpecPath(toks[i], base_dir));
        }
        ++i;
      }
      if (i < toks.size() && toks[i] == ";") {
        ++i;
      }
      for (const std::string& spec : inc_specs) {
        for (const std::string& p : ExpandLibSpecFiles(spec)) {
          const std::string key = CanonicalOrLexical(p);
          if (!visited.insert(key).second) {
            continue;
          }
          std::ifstream ifs(p, std::ios::binary);
          if (!ifs) {
            continue;
          }
          ifs.seekg(0, std::ios::end);
          const std::streampos inc_end = ifs.tellg();
          std::string inc_src;
          if (inc_end > 0) {
            ifs.seekg(0, std::ios::beg);
            inc_src.resize(static_cast<size_t>(inc_end));
            ifs.read(inc_src.data(), static_cast<std::streamsize>(inc_src.size()));
            inc_src.resize(static_cast<size_t>(ifs.gcount()));
          }
          const std::string inc_base = std::filesystem::path(p).parent_path().string();
          ParseLibMapInner(inc_src, inc_base.empty() ? "." : inc_base, out, visited);
        }
      }
    } else {
      ++i;
    }
  }
}

void CollectInstantiatedModules(const std::vector<ModuleItem>& items,
                                std::unordered_set<std::string>& out) {
  for (const ModuleItem& item : items) {
    if (const auto* inst = std::get_if<ModuleInstDecl>(&item.node); inst != nullptr) {
      if (!inst->module_type.empty()) {
        out.insert(inst->module_type);
      }
    } else if (const auto* bd = std::get_if<BindDecl>(&item.node); bd != nullptr) {
      if (!bd->inst.module_type.empty()) {
        out.insert(bd->inst.module_type);
      }
    } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
      CollectInstantiatedModules(gif->then_items, out);
      CollectInstantiatedModules(gif->else_items, out);
    } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
      CollectInstantiatedModules(gfor->body_items, out);
    }
  }
}

void MergeCompilationUnit(CompilationUnit& dst, CompilationUnit&& src, const std::string& lib_name,
                          uint32_t isolated_unit_id = 0) {
  for (PackageDecl& p : src.packages) {
    dst.packages.push_back(std::move(p));
  }
  for (ModuleDecl& m : src.modules) {
    if (!lib_name.empty()) {
      m.library_name = lib_name;
    }
    if (isolated_unit_id != 0) {
      m.compilation_unit_id = isolated_unit_id;
    }
    dst.modules.push_back(std::move(m));
  }
  if (isolated_unit_id != 0) {
    if (dst.isolated_unit_items.size() < isolated_unit_id) {
      dst.isolated_unit_items.resize(isolated_unit_id);
    }
    for (ModuleItem& it : src.unit_items) {
      dst.isolated_unit_items[isolated_unit_id - 1u].push_back(std::move(it));
    }
  } else {
    for (ModuleItem& it : src.unit_items) {
      dst.unit_items.push_back(std::move(it));
    }
  }
  for (ConfigDecl& c : src.configs) {
    dst.configs.push_back(std::move(c));
  }
}

Result<CompilationUnit> ParseDiskFileUnit(SourceManager& sources, const std::string& path,
                                          const PreprocessOptions& pp_opts, FeatureFlags features,
                                          DiagnosticBag* diags) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("cannot open source file '{}'", path)));
  }
  ifs.seekg(0, std::ios::end);
  const std::streampos end_pos = ifs.tellg();
  std::string content;
  if (end_pos > 0) {
    ifs.seekg(0, std::ios::beg);
    content.resize(static_cast<size_t>(end_pos));
    ifs.read(content.data(), static_cast<std::streamsize>(content.size()));
    content.resize(static_cast<size_t>(ifs.gcount()));
  }
  return ParseSourceString(sources, path, std::move(content), pp_opts, features, diags);
}

}  // namespace

LibMap ParseLibMap(std::string_view src, std::string_view base_dir) {
  LibMap map;
  std::unordered_set<std::string> visited;
  ParseLibMapInner(src, base_dir, map, visited);
  return map;
}

Result<LibMap> ParseLibMapFile(std::string_view path) {
  std::ifstream ifs{std::string(path), std::ios::binary};
  if (!ifs) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("cannot open library map '{}'", path)));
  }
  ifs.seekg(0, std::ios::end);
  const std::streampos end_pos = ifs.tellg();
  std::string src;
  if (end_pos > 0) {
    ifs.seekg(0, std::ios::beg);
    src.resize(static_cast<size_t>(end_pos));
    ifs.read(src.data(), static_cast<std::streamsize>(src.size()));
    src.resize(static_cast<size_t>(ifs.gcount()));
  }
  const std::filesystem::path p(path);
  const std::string base = p.parent_path().empty() ? "." : p.parent_path().string();
  LibMap map;
  std::unordered_set<std::string> visited;
  visited.insert(CanonicalOrLexical(p));
  ParseLibMapInner(src, base, map, visited);
  return map;
}

std::optional<std::string> LibMap::MatchLibrary(std::string_view path) const {
  const std::filesystem::path p(path);
  const std::string p_str = p.lexically_normal().string();
  const std::string c_str = CanonicalOrLexical(p);
  const std::string fname = p.filename().string();
  std::optional<std::string> matched;
  for (const LibMapDecl& d : decls) {
    for (const std::string& spec : d.file_specs) {
      const std::string c_spec = CanonicalOrLexical(spec);
      const bool bare_spec =
          (spec.find('/') == std::string::npos && spec.find('\\') == std::string::npos);
      if (GlobMatchLibSpec(spec, p_str) || GlobMatchLibSpec(spec, c_str) ||
          GlobMatchLibSpec(c_spec, c_str) || (bare_spec && GlobMatchLibSpec(spec, fname))) {
        matched = d.name;
      }
    }
  }
  return matched;
}

std::vector<LibMap::ExpandedFile> LibMap::ExpandFiles() const {
  std::vector<ExpandedFile> out;
  for (const LibMapDecl& d : decls) {
    for (const std::string& spec : d.file_specs) {
      for (const std::string& p : ExpandLibSpecFiles(spec)) {
        out.push_back(ExpandedFile{.library = d.name, .path = p, .incdirs = d.incdirs});
      }
    }
  }
  return out;
}

Result<CompilationUnit> LoadCompilationUnitFromFilelist(const sv::query::FilelistResult& filelist,
                                                        SourceManager& sources,
                                                        PreprocessOptions pp_opts,
                                                        FeatureFlags features,
                                                        DiagnosticBag* diags) {
  for (const std::string& inc : filelist.include_dirs) {
    sources.AddIncludeDir(inc);
  }
  for (const auto& [k, v] : filelist.defines) {
    pp_opts.initial_defines.insert_or_assign(k, v);
  }

  LibMap combined_map;
  for (const std::string& lm_path : filelist.lib_maps) {
    SV_ASSIGN_OR_RETURN(LibMap m, ParseLibMapFile(lm_path));
    for (LibMapDecl& d : m.decls) {
      combined_map.decls.push_back(std::move(d));
    }
  }

  CompilationUnit merged;
  std::unordered_set<std::string> loaded_lib_files;
  std::unordered_set<std::string> have_work_defs;
  std::unordered_set<std::string> wanted_defs;

  auto record_unit = [&](const CompilationUnit& u, const std::string& lib_name) {
    const bool is_work = lib_name.empty() || lib_name == "work";
    for (const ModuleDecl& m : u.modules) {
      if (is_work) {
        have_work_defs.insert(m.name);
      }
      CollectInstantiatedModules(m.items, wanted_defs);
    }
    CollectInstantiatedModules(u.unit_items, wanted_defs);
  };

  // 1. Parse primary source files (honoring `-mfcu` shared compilation unit vs `-sfcu` isolated
  // per-file compilation units, IEEE 1800-2023 §3.12.1, and `-libmap` library tagging).
  if (filelist.compilation_unit_mode == sv::query::CompilationUnitMode::kMultiFile &&
      !filelist.files.empty()) {
    std::vector<uint32_t> fids;
    fids.reserve(filelist.files.size());
    for (const std::string& f : filelist.files) {
      std::ifstream ifs(f, std::ios::binary);
      if (!ifs) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, sv::Format("cannot open source file '{}'", f)));
      }
      ifs.seekg(0, std::ios::end);
      const std::streampos end_pos = ifs.tellg();
      std::string content;
      if (end_pos > 0) {
        ifs.seekg(0, std::ios::beg);
        content.resize(static_cast<size_t>(end_pos));
        ifs.read(content.data(), static_cast<std::streamsize>(content.size()));
        content.resize(static_cast<size_t>(ifs.gcount()));
      }
      fids.push_back(sources.AddBuffer(f, std::move(content)));
    }
    PreprocessOptions mfcu_pp = pp_opts;
    if (diags != nullptr && mfcu_pp.diagnostics == nullptr) {
      mfcu_pp.diagnostics = diags;
    }
    Preprocessor pp(sources, std::move(mfcu_pp));
    SV_ASSIGN_OR_RETURN(PreprocessOutput out, pp.PreprocessFiles(fids));
    SV_ASSIGN_OR_RETURN(CompilationUnit cu, ParseTokens(out, features, &sources, diags));
    if (diags != nullptr && diags->HasErrors()) {
      return std::unexpected(diags->FirstError());
    }
    for (const std::string& f : filelist.files) {
      const std::string lib = combined_map.MatchLibrary(f).value_or("");
      loaded_lib_files.insert((lib.empty() ? "work" : lib) + ":" + CanonicalOrLexical(f));
    }
    record_unit(cu, "");
    merged.timescale = cu.timescale;
    merged.default_nettype = cu.default_nettype;
    merged.unit_timeunit_exp = cu.unit_timeunit_exp;
    merged.unit_timeprecision_exp = cu.unit_timeprecision_exp;
    MergeCompilationUnit(merged, std::move(cu), "", 0u);
  } else {
    const bool is_sfcu =
        (filelist.compilation_unit_mode == sv::query::CompilationUnitMode::kSingleFile);
    uint32_t next_unit_id = 1u;
    for (const std::string& f : filelist.files) {
      SV_ASSIGN_OR_RETURN(CompilationUnit cu,
                          ParseDiskFileUnit(sources, f, pp_opts, features, diags));
      const std::string lib = combined_map.MatchLibrary(f).value_or("");
      loaded_lib_files.insert((lib.empty() ? "work" : lib) + ":" + CanonicalOrLexical(f));
      record_unit(cu, lib);
      MergeCompilationUnit(merged, std::move(cu), lib, is_sfcu ? next_unit_id++ : 0u);
    }
  }

  // 2. Parse additional files declared by `-libmap` into their logical libraries.
  for (const LibMap::ExpandedFile& ef : combined_map.ExpandFiles()) {
    const std::string key = ef.library + ":" + CanonicalOrLexical(ef.path);
    if (!loaded_lib_files.insert(key).second) {
      continue;
    }
    for (const std::string& inc : ef.incdirs) {
      sources.AddIncludeDir(inc);
    }
    SV_ASSIGN_OR_RETURN(CompilationUnit cu,
                        ParseDiskFileUnit(sources, ef.path, pp_opts, features, diags));
    record_unit(cu, ef.library);
    MergeCompilationUnit(merged, std::move(cu), ef.library);
  }

  // 3. Iteratively resolve missing default ("work") instances via `-v` files and `-y` dirs +
  // `+libext+`.
  if (!filelist.lib_files.empty() || !filelist.lib_dirs.empty()) {
    std::unordered_set<std::string> read_lib_paths;
    std::vector<std::pair<std::string, std::optional<CompilationUnit>>> pending_v;
    pending_v.reserve(filelist.lib_files.size());
    for (const std::string& lf : filelist.lib_files) {
      pending_v.emplace_back(lf, std::nullopt);
    }
    const std::vector<std::string> exts =
        filelist.lib_exts.empty() ? std::vector<std::string>{""} : filelist.lib_exts;

    for (;;) {
      std::vector<std::string> missing;
      for (const std::string& w : wanted_defs) {
        if (!have_work_defs.contains(w)) {
          missing.push_back(w);
        }
      }
      if (missing.empty()) {
        break;
      }
      std::sort(missing.begin(), missing.end());
      bool added_any = false;

      // 3a. Search `-v` library files first.
      for (auto& [lf_path, cached_cu] : pending_v) {
        const std::string cpath = CanonicalOrLexical(lf_path);
        if (read_lib_paths.contains(cpath)) {
          continue;
        }
        std::error_code ec;
        if (!std::filesystem::is_regular_file(lf_path, ec)) {
          continue;
        }
        if (!cached_cu.has_value()) {
          SV_ASSIGN_OR_RETURN(CompilationUnit cu,
                              ParseDiskFileUnit(sources, lf_path, pp_opts, features, diags));
          cached_cu = std::move(cu);
        }
        bool defines_missing = false;
        for (const ModuleDecl& m : cached_cu->modules) {
          if (std::find(missing.begin(), missing.end(), m.name) != missing.end()) {
            defines_missing = true;
            break;
          }
        }
        if (defines_missing) {
          read_lib_paths.insert(cpath);
          record_unit(*cached_cu, "");
          MergeCompilationUnit(merged, std::move(*cached_cu), "");
          cached_cu.reset();
          added_any = true;
        }
      }

      // 3b. Search `-y` library directories with `+libext+` extensions.
      for (const std::string& name : missing) {
        if (have_work_defs.contains(name)) {
          continue;
        }
        for (const std::string& dir : filelist.lib_dirs) {
          bool found_file = false;
          for (const std::string& ext : exts) {
            const std::filesystem::path cand = std::filesystem::path(dir) / (name + ext);
            std::error_code ec;
            if (!std::filesystem::is_regular_file(cand, ec)) {
              continue;
            }
            const std::string cpath = CanonicalOrLexical(cand);
            if (!read_lib_paths.insert(cpath).second) {
              found_file = true;
              break;
            }
            SV_ASSIGN_OR_RETURN(CompilationUnit cu, ParseDiskFileUnit(sources, cand.string(),
                                                                      pp_opts, features, diags));
            record_unit(cu, "");
            MergeCompilationUnit(merged, std::move(cu), "");
            added_any = true;
            found_file = true;
            break;
          }
          if (found_file) {
            break;
          }
        }
      }

      if (!added_any) {
        break;
      }
    }
  }

  return merged;
}

}  // namespace sv::syntax
