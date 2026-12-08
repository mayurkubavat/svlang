#include "sv/syntax/workspace_driver.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_set>
#include <utility>

#include "sv/base/format.hpp"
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
                            std::unordered_set<std::string>& seen) {
  AddUniqueName(imported_pkgs, seen, dt.package_name);
  for (const ClassParamArg& arg : dt.class_param_args) {
    if (arg.type_val != nullptr) {
      CollectDataTypePkgRefs(*arg.type_val, imported_pkgs, seen);
    }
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
  return h;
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

  auto parse_fresh = [&](const sv::query::AnalysisSnapshot& s) -> Result<ParsedUnitArtifact> {
    SourceManager sm;
    sm.SetVfsSnapshot(s.VfsPtr());
    for (const std::string& inc_dir : filelist_.include_dirs) {
      sm.AddIncludeDir(inc_dir);
    }

    SV_ASSIGN_OR_RETURN(uint32_t root_fid, sm.LoadFile(norm_path));

    DiagnosticBag bag;
    PreprocessOptions pp = pp_opts_;
    for (const auto& [k, v] : filelist_.defines) {
      pp.initial_defines.try_emplace(k, v);
    }
    pp.vfs = s.VfsPtr();
    pp.diagnostics = &bag;

    Preprocessor preproc(sm, std::move(pp));
    auto pp_res = preproc.PreprocessFiles({root_fid});

    ParsedUnitArtifact art;
    art.path = norm_path;

    if (!pp_res.has_value()) {
      bag.Emit(Diagnostic::FromError(pp_res.error()));
      art.had_errors = true;
    } else {
      RecoveringParseResult parsed = ParseTokensRecovering(*pp_res, features_, &sm, bag);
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
  return artifact;
}

Result<std::vector<std::shared_ptr<const ParsedUnitArtifact>>> WorkspaceDriver::ParseAll() {
  std::vector<std::string> order;
  std::unordered_set<std::string> seen;

  if (graph_.UnitCount() > 0) {
    for (const std::string& p : graph_.PackageTopologicalOrder()) {
      if (seen.insert(p).second) {
        order.push_back(p);
      }
    }
  }
  for (const std::string& f : filelist_.files) {
    const std::string norm = NormalizePath(f);
    if (!norm.empty() && seen.insert(norm).second) {
      order.push_back(norm);
    }
  }

  std::vector<std::shared_ptr<const ParsedUnitArtifact>> results;
  results.reserve(order.size());
  std::unordered_map<std::string, size_t> pos_in_results;
  for (const std::string& unit_path : order) {
    const uint64_t prev_hash = [&]() -> uint64_t {
      const auto* prev = graph_.GetUnit(unit_path);
      return prev != nullptr ? prev->interface_hash : 0ULL;
    }();
    SV_ASSIGN_OR_RETURN(auto art, ParseUnit(unit_path));
    pos_in_results[unit_path] = results.size();
    results.push_back(art);
    if (art->interface_hash != prev_hash) {
      const auto* sum = graph_.GetUnit(unit_path);
      if (sum != nullptr && !sum->defined_packages.empty()) {
        for (const std::string& dep_path :
             graph_.AffectedUnits(std::array<std::string_view, 1>{unit_path})) {
          if (dep_path != unit_path) {
            if (const auto pit = pos_in_results.find(dep_path); pit != pos_in_results.end()) {
              SV_ASSIGN_OR_RETURN(auto refreshed, ParseUnit(dep_path));
              results[pit->second] = std::move(refreshed);
            }
          }
        }
      }
    }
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
  std::erase(affected, norm_path);
  return affected;
}

}  // namespace sv::syntax
