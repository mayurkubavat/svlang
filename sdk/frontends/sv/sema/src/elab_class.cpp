/// @file
/// @brief Parameterized class specialization discovery and method/property elaboration helpers.
///
/// Invariant: canonicalizes class parameter argument keys to deduplicate identical specializations.

#include "elab_class.hpp"

#include <algorithm>
#include <deque>
#include <limits>
#include <unordered_set>
#include <vector>

#include "elab_clocking_bind.hpp"
#include "sv/base/format.hpp"
#include "sv/base/range_span.hpp"

namespace sv::sema {

using namespace sv::syntax;
using sv::syntax::NetKind;

std::string FormatClassSpecMangledName(std::string_view base_name,
                                       const std::vector<ClassSpecArg>& args) {
  std::string mangled(base_name);
  mangled += "#(";
  for (size_t i = 0; i < args.size(); ++i) {
    const ClassSpecArg& a = args[i];
    if (i > 0u) {
      mangled += ',';
    }
    if (!a.param_name.empty()) {
      mangled += "." + a.param_name + "=";
    }
    if (a.is_type) {
      mangled += sv::Format("T{}_{}_{}_{}", static_cast<int>(a.type_val.kind), a.type_val.width,
                            a.type_val.is_signed ? "s" : "u", a.type_val.type_name);
    } else if (a.is_string) {
      mangled += sv::Format("S\"{}\"", a.string_val);
    } else {
      const auto v = static_cast<int64_t>(a.value_val.Resize(64, true).ToU64().value_or(0));
      mangled += std::to_string(v);
    }
  }
  mangled += ')';
  return mangled;
}

namespace detail {

namespace {

struct SubstEnv {
  std::unordered_map<std::string, ResolvedType> type_params;
  std::unordered_map<std::string, Logic4> val_params;
  std::unordered_map<std::string, std::string> str_params;
  std::vector<const ElabScopeEnv*> imported_pkgs;
};

class SpecDiscoverer {
 public:
  SpecDiscoverer(const CompilationUnit& unit,
                 const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                 const ElabScopeEnv& unit_scope,
                 std::unordered_map<std::string, ClassSpecialization>& specs)
      : unit_(unit), pkg_envs_(pkg_envs), unit_scope_(unit_scope), specs_(specs) {}

  void Run() {
    // 1. Index every ModuleDecl/InterfaceDecl and ClassDecl (+ out-of-block methods) across
    //    packages, $unit, and modules.
    for (const ModuleDecl& mod : unit_.modules) {
      modules_.emplace(mod.name, &mod);
    }
    for (const PackageDecl& pkg : unit_.packages) {
      const ElabScopeEnv* penv = nullptr;
      if (const auto pit = pkg_envs_.find(pkg.name); pit != pkg_envs_.end()) {
        penv = &pit->second;
      }
      IndexClassesAndOobMethods(pkg.items, penv, /*is_module_scope=*/false);
    }
    IndexClassesAndOobMethods(unit_.unit_items, nullptr, /*is_module_scope=*/false);
    for (const ModuleDecl& mod : unit_.modules) {
      IndexClassesAndOobMethods(mod.items, nullptr, /*is_module_scope=*/true);
    }

    // Seed worklist with any specializations already recorded during module elaboration.
    for (const auto& [mangled, _] : specs_) {
      Enqueue(mangled);
    }

    // 2. Scan all non-parameterized classes in packages/$unit and all module/package/unit items.
    //    (Module-local classes are scanned inside `ScanModuleItems` with module params in scope.)
    const SubstEnv empty_env;
    for (const auto& [cname, cls] : classes_) {
      (void)cname;
      if (cls->params.empty() && !module_local_classes_.contains(cls)) {
        ScanClassBody(*cls, empty_env);
      }
    }
    for (const PackageDecl& pkg : unit_.packages) {
      const ElabScopeEnv* prev_pkg = active_pkg_env_;
      if (const auto pit = pkg_envs_.find(pkg.name); pit != pkg_envs_.end()) {
        active_pkg_env_ = &pit->second;
      }
      ScanModuleItems(pkg.items, empty_env);
      active_pkg_env_ = prev_pkg;
    }
    ScanModuleItems(unit_.unit_items, empty_env);
    for (const ModuleDecl& mod : unit_.modules) {
      SubstEnv mod_env = empty_env;
      for (const ParamDecl& p : mod.params) {
        if (p.is_type_param) {
          mod_env.type_params.insert_or_assign(p.name, ResolveSimpleType(p.type, mod_env));
        } else if (p.default_value != nullptr) {
          if (const auto* sl = std::get_if<StringLiteralExpr>(&p.default_value->node);
              sl != nullptr) {
            mod_env.str_params.insert_or_assign(p.name, sl->value);
          } else if (auto iv = EvalConstI64(*p.default_value, mod_env); iv.has_value()) {
            mod_env.val_params.insert_or_assign(p.name, Logic4::FromI64(32, *iv, true));
          }
        }
      }
      ScanModuleItems(mod.items, mod_env);
    }

    // 3. Fixed-point expansion of discovered specializations (large budget for UVM 1800.2-2020
    //    registries + user classes; true nesting depth is bounded in `Enqueue` to stop cycles).
    size_t expanded = 0;
    while (!worklist_.empty() && expanded < 32768u) {
      const std::string mangled = std::move(worklist_.front());
      worklist_.pop_front();
      const auto sit = specs_.find(mangled);
      if (sit == specs_.end()) {
        continue;
      }
      const auto cit = classes_.find(sit->second.base_class_name);
      if (cit == classes_.end()) {
        continue;
      }
      ++expanded;
      const ClassDecl& cls = *cit->second;
      const ElabScopeEnv* prev_pkg = active_pkg_env_;
      if (const auto pit = class_pkg_envs_.find(&cls); pit != class_pkg_envs_.end()) {
        active_pkg_env_ = pit->second;
      }
      const SubstEnv senv = BuildSubstEnv(cls, sit->second);
      ScanClassBody(cls, senv);
      active_pkg_env_ = prev_pkg;
    }
  }

 private:
  void IndexClassesAndOobMethods(const std::vector<ModuleItem>& items,
                                 const ElabScopeEnv* owner_pkg_env, bool is_module_scope) {
    std::unordered_map<std::string_view, const ClassDecl*> local_classes;
    for (const ModuleItem& item : items) {
      if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
        classes_.emplace(cls->name, cls);
        local_classes.emplace(cls->name, cls);
        if (owner_pkg_env != nullptr) {
          class_pkg_envs_.emplace(cls, owner_pkg_env);
        }
        if (is_module_scope) {
          module_local_classes_.insert(cls);
        }
      }
    }
    for (const ModuleItem& item : items) {
      if (const auto* sub = std::get_if<SubprogramDecl>(&item.node); sub != nullptr) {
        const size_t sep = sub->name.find("::");
        if (sep != std::string::npos) {
          const std::string_view cls_name(sub->name.data(), sep);
          if (const auto it = local_classes.find(cls_name); it != local_classes.end()) {
            out_of_block_methods_[it->second].push_back(sub);
            if (!it->second->params.empty()) {
              param_class_oob_methods_.insert(sub);
            }
          }
        }
      } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
        IndexClassesAndOobMethods(gif->then_items, owner_pkg_env, is_module_scope);
        IndexClassesAndOobMethods(gif->else_items, owner_pkg_env, is_module_scope);
      } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
        IndexClassesAndOobMethods(gfor->body_items, owner_pkg_env, is_module_scope);
      }
    }
  }

  static ElabScopeEnv MakeEvalEnv(const SubstEnv& senv, const ElabScopeEnv* parent) {
    ElabScopeEnv env;
    env.parent = parent;
    for (const auto& [k, v] : senv.val_params) {
      env.params.insert_or_assign(k, v);
    }
    for (const auto& [k, v] : senv.str_params) {
      env.params.insert_or_assign(k, v);
    }
    for (const auto& [k, v] : senv.type_params) {
      env.typedefs.insert_or_assign(k, v);
    }
    return env;
  }

  ElabScopeEnv MakeFullEvalEnv(const SubstEnv& senv) const {
    ElabScopeEnv env;
    env.parent = &unit_scope_;
    auto merge_scope = [&](const ElabScopeEnv* scope) {
      if (scope == nullptr) {
        return;
      }
      for (const auto& [k, v] : scope->params) {
        env.params.insert_or_assign(k, v);
      }
      for (const auto& [k, v] : scope->typedefs) {
        env.typedefs.insert_or_assign(k, v);
      }
      for (const auto& [k, v] : scope->enums) {
        env.enums.insert_or_assign(k, v);
      }
    };
    for (const ElabScopeEnv* imp : senv.imported_pkgs) {
      merge_scope(imp);
    }
    merge_scope(active_pkg_env_);
    for (const auto& [k, v] : senv.val_params) {
      env.params.insert_or_assign(k, v);
    }
    for (const auto& [k, v] : senv.str_params) {
      env.params.insert_or_assign(k, v);
    }
    for (const auto& [k, v] : senv.type_params) {
      env.typedefs.insert_or_assign(k, v);
    }
    return env;
  }

  Result<int64_t> EvalConstI64(const Expr& e, const SubstEnv& senv) const {
    auto try_with_parent = [&](const ElabScopeEnv* parent) -> Result<int64_t> {
      if (senv.val_params.empty() && senv.str_params.empty() && senv.type_params.empty()) {
        return EvalElabConstI64(e, *parent, pkg_envs_);
      }
      const ElabScopeEnv env = MakeEvalEnv(senv, parent);
      return EvalElabConstI64(e, env, pkg_envs_);
    };
    if (active_pkg_env_ != nullptr) {
      if (auto r = try_with_parent(active_pkg_env_); r.has_value()) {
        return r;
      }
    }
    if (auto r = try_with_parent(&unit_scope_); r.has_value()) {
      return r;
    }
    for (auto it = senv.imported_pkgs.rbegin(); it != senv.imported_pkgs.rend(); ++it) {
      if (*it != nullptr) {
        if (auto r = try_with_parent(*it); r.has_value()) {
          return r;
        }
      }
    }
    if (!senv.imported_pkgs.empty() || active_pkg_env_ != nullptr) {
      const ElabScopeEnv full_env = MakeFullEvalEnv(senv);
      return EvalElabConstI64(e, full_env, pkg_envs_);
    }
    return std::unexpected(Error::Make(ErrorCode::kElaboration, "unresolved constant expression"));
  }

  void ApplyPackedDims(ResolvedType& rt, const DataType& dt, const SubstEnv& senv) const {
    if (dt.packed_dims.empty()) {
      return;
    }
    const uint32_t base_w =
        (dt.kind == BaseTypeKind::kLogic || dt.kind == BaseTypeKind::kBit) ? 1u : rt.width;
    uint64_t packed_mult = base_w;
    int32_t first_msb = 0;
    int32_t first_lsb = 0;
    uint32_t first_span = 1u;
    std::vector<std::pair<int32_t, int32_t>> new_packed_dims;
    new_packed_dims.reserve(dt.packed_dims.size() + rt.packed_dims.size());
    for (size_t i = 0; i < dt.packed_dims.size(); ++i) {
      const RangeDim& d = dt.packed_dims[i];
      if (d.kind == RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
        const auto hi = EvalConstI64(*d.msb, senv);
        const auto lo = EvalConstI64(*d.lsb, senv);
        if (hi.has_value() && lo.has_value()) {
          const uint32_t span = sv::base::ClampedRangeSpan(*hi, *lo);
          packed_mult =
              std::min<uint64_t>(packed_mult * span, std::numeric_limits<uint32_t>::max());
          new_packed_dims.emplace_back(static_cast<int32_t>(*hi), static_cast<int32_t>(*lo));
          if (new_packed_dims.size() == 1u) {
            first_msb = static_cast<int32_t>(*hi);
            first_lsb = static_cast<int32_t>(*lo);
            first_span = span;
          }
        }
      } else if (d.kind == RangeDim::Kind::kSize && d.msb != nullptr) {
        if (const auto sz = EvalConstI64(*d.msb, senv); sz.has_value()) {
          const auto span = static_cast<uint32_t>(
              std::clamp<int64_t>(*sz, 1, std::numeric_limits<uint32_t>::max()));
          packed_mult =
              std::min<uint64_t>(packed_mult * span, std::numeric_limits<uint32_t>::max());
          new_packed_dims.emplace_back(static_cast<int32_t>(span - 1u), 0);
          if (new_packed_dims.size() == 1u) {
            first_msb = static_cast<int32_t>(span - 1u);
            first_lsb = 0;
            first_span = span;
          }
        }
      }
    }
    if (new_packed_dims.empty()) {
      return;
    }
    if (rt.packed_dims.empty() &&
        (rt.kind == BaseTypeKind::kLogic || rt.kind == BaseTypeKind::kBit) &&
        (rt.width > 1u || rt.msb != 0 || rt.lsb != 0)) {
      new_packed_dims.emplace_back(rt.msb, rt.lsb);
    } else {
      for (const auto& existing : rt.packed_dims) {
        new_packed_dims.push_back(existing);
      }
    }
    rt.packed_dims = std::move(new_packed_dims);
    rt.width = static_cast<uint32_t>(std::max<uint64_t>(1u, packed_mult));
    const bool multi_packed = (rt.packed_dims.size() >= 2u) || (base_w > 1u);
    rt.msb = multi_packed ? static_cast<int32_t>(rt.width - 1u) : first_msb;
    rt.lsb = multi_packed ? 0 : first_lsb;
    if (multi_packed && first_span > 0u) {
      rt.packed_elem_width = rt.width / first_span;
    }
  }
  static size_t SpecNestingDepth(std::string_view s) {
    size_t cur = 0;
    size_t max_d = 0;
    bool in_str = false;
    for (size_t i = 0; i < s.size(); ++i) {
      const char c = s[i];
      if (c == '"' && (i == 0u || s[i - 1u] != '\\')) {
        in_str = !in_str;
        continue;
      }
      if (in_str) {
        continue;
      }
      if (c == '(') {
        ++cur;
        if (cur > max_d) {
          max_d = cur;
        }
      } else if (c == ')' && cur > 0u) {
        --cur;
      }
    }
    return max_d;
  }

  void Enqueue(const std::string& mangled) {
    if (SpecNestingDepth(mangled) > 8u) {
      return;
    }
    if (queued_.insert(mangled).second) {
      worklist_.push_back(mangled);
    }
  }

  [[nodiscard]] bool IsClassOrTypeParam(std::string_view name, const SubstEnv& senv) const {
    if (senv.type_params.contains(std::string(name))) {
      return true;
    }
    if (classes_.contains(std::string(name))) {
      return true;
    }
    if (unit_scope_.typedefs.contains(std::string(name))) {
      return true;
    }
    for (const auto& [pname, penv] : pkg_envs_) {
      (void)pname;
      if (penv.typedefs.contains(std::string(name))) {
        return true;
      }
    }
    return false;
  }

  ResolvedType ResolveSimpleType(const DataType& dt, const SubstEnv& senv, uint32_t depth = 0) {
    if (depth > 32u) {
      return ResolvedType{};
    }

    if (dt.kind == BaseTypeKind::kStructPacked || dt.kind == BaseTypeKind::kUnionPacked ||
        dt.kind == BaseTypeKind::kUnionTagged) {
      auto res = ResolveStructOrUnionElab(dt, [&](const DataType& fdt) -> Result<ResolvedType> {
        return ResolveSimpleType(fdt, senv, depth + 1u);
      });
      if (res.has_value()) {
        ResolvedType rt = std::move(*res);
        ApplyPackedDims(rt, dt, senv);
        return rt;
      }
    }

    if (dt.kind == BaseTypeKind::kNamed && dt.class_param_args.empty()) {
      auto finalize_named = [&](ResolvedType resolved) -> ResolvedType {
        if (dt.is_signed) {
          resolved.is_signed = true;
        } else if (dt.explicit_unsigned) {
          resolved.is_signed = false;
        }
        ApplyPackedDims(resolved, dt, senv);
        return resolved;
      };
      if (!dt.package_name.empty()) {
        if (const auto pit = pkg_envs_.find(dt.package_name); pit != pkg_envs_.end()) {
          if (const auto t = pit->second.typedefs.find(dt.type_name);
              t != pit->second.typedefs.end()) {
            return finalize_named(t->second);
          }
        }
      } else {
        if (const auto tit = senv.type_params.find(dt.type_name); tit != senv.type_params.end()) {
          return finalize_named(tit->second);
        }
        if (active_pkg_env_ != nullptr) {
          if (const auto t = active_pkg_env_->typedefs.find(dt.type_name);
              t != active_pkg_env_->typedefs.end()) {
            return finalize_named(t->second);
          }
        }
        if (const auto uit = unit_scope_.typedefs.find(dt.type_name);
            uit != unit_scope_.typedefs.end()) {
          return finalize_named(uit->second);
        }
        for (auto it = senv.imported_pkgs.rbegin(); it != senv.imported_pkgs.rend(); ++it) {
          if (*it != nullptr) {
            if (const auto t = (*it)->typedefs.find(dt.type_name); t != (*it)->typedefs.end()) {
              return finalize_named(t->second);
            }
          }
        }
        for (const auto& [pname, penv] : pkg_envs_) {
          (void)pname;
          if (const auto pit = penv.typedefs.find(dt.type_name); pit != penv.typedefs.end()) {
            return finalize_named(pit->second);
          }
        }
      }
    }

    ResolvedType rt;
    rt.kind = dt.kind;
    rt.is_signed = dt.is_signed;
    rt.type_name = dt.type_name;
    rt.modport_name = dt.modport_name;

    switch (dt.kind) {
      case BaseTypeKind::kInt:
        rt.width = 32;
        rt.msb = 31;
        rt.lsb = 0;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kInteger:
        rt.width = 32;
        rt.msb = 31;
        rt.lsb = 0;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = true;
        break;
      case BaseTypeKind::kShortint:
        rt.width = 16;
        rt.msb = 15;
        rt.lsb = 0;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kLongint:
        rt.width = 64;
        rt.msb = 63;
        rt.lsb = 0;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kByte:
        rt.width = 8;
        rt.msb = 7;
        rt.lsb = 0;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kTime:
        rt.width = 64;
        rt.msb = 63;
        rt.lsb = 0;
        rt.four_state = true;
        break;
      case BaseTypeKind::kBit:
        rt.width = 1;
        rt.four_state = false;
        break;
      case BaseTypeKind::kReal:
        rt.width = 64;
        rt.is_signed = true;
        rt.is_packed = false;
        rt.four_state = false;
        rt.is_shortreal = dt.is_shortreal;
        break;
      case BaseTypeKind::kString:
      case BaseTypeKind::kEvent:
      case BaseTypeKind::kChandle:
      case BaseTypeKind::kVoid:
      case BaseTypeKind::kVirtualInterface:
      case BaseTypeKind::kNamed:
        rt.width = 64;
        rt.is_packed = false;
        rt.four_state = false;
        break;
      case BaseTypeKind::kEnum:
        rt.width = 32;
        rt.msb = 31;
        rt.lsb = 0;
        rt.is_signed = true;
        rt.four_state = false;
        if (dt.enum_base != nullptr) {
          const ResolvedType brt = ResolveSimpleType(*dt.enum_base, senv, depth + 1u);
          rt.width = brt.width;
          rt.is_signed = brt.is_signed;
          rt.four_state = brt.four_state;
          rt.msb = brt.msb;
          rt.lsb = brt.lsb;
          rt.packed_dims = brt.packed_dims;
        }
        break;
      default:
        rt.width = 1;
        rt.four_state = true;
        break;
    }

    ApplyPackedDims(rt, dt, senv);

    if (dt.kind == BaseTypeKind::kNamed && !dt.class_param_args.empty()) {
      rt.type_name = RegisterSpec(dt.type_name, dt.class_param_args, senv);
    } else if (dt.kind == BaseTypeKind::kVirtualInterface && !dt.class_param_args.empty()) {
      const ElabScopeEnv eval_env = MakeFullEvalEnv(senv);
      rt.type_name = FormatVirtualInterfaceTypeName(dt.type_name, dt.class_param_args, modules_,
                                                    eval_env, pkg_envs_);
    }
    return rt;
  }

  std::string RegisterSpec(const std::string& base_name, const std::vector<ClassParamArg>& ast_args,
                           const SubstEnv& senv) {
    if (!classes_.contains(base_name)) {
      return base_name;
    }
    const ClassDecl& cls = *classes_[base_name];
    std::vector<ClassSpecArg> resolved_args;
    resolved_args.reserve(ast_args.size());

    for (size_t i = 0; i < ast_args.size(); ++i) {
      const ClassParamArg& arg = ast_args[i];
      ClassSpecArg sa;
      sa.param_name = arg.param_name;

      // Look up target param declaration to know if it's a type or string param.
      const ParamDecl* pdecl = nullptr;
      if (!arg.param_name.empty()) {
        for (const ParamDecl& p : cls.params) {
          if (p.name == arg.param_name) {
            pdecl = &p;
            break;
          }
        }
      } else if (i < cls.params.size()) {
        pdecl = &cls.params[i];
      }

      if (arg.is_type && arg.type_val != nullptr) {
        sa.is_type = true;
        sa.type_val = ResolveSimpleType(*arg.type_val, senv);
      } else if (arg.expr_val != nullptr) {
        if (const auto* sl = std::get_if<StringLiteralExpr>(&arg.expr_val->node); sl != nullptr) {
          sa.is_string = true;
          sa.string_val = sl->value;
        } else if (const auto* id = std::get_if<IdentExpr>(&arg.expr_val->node); id != nullptr) {
          if (const auto sit = senv.str_params.find(id->name); sit != senv.str_params.end()) {
            sa.is_string = true;
            sa.string_val = sit->second;
          } else if (const auto vit = senv.val_params.find(id->name);
                     vit != senv.val_params.end()) {
            sa.value_val = vit->second;
          } else if ((pdecl != nullptr && pdecl->is_type_param) ||
                     IsClassOrTypeParam(id->name, senv)) {
            DataType ndt;
            ndt.kind = BaseTypeKind::kNamed;
            ndt.type_name = id->name;
            ndt.package_name = id->package_scope;
            sa.is_type = true;
            sa.type_val = ResolveSimpleType(ndt, senv);
          } else if (auto iv = EvalConstI64(*arg.expr_val, senv); iv.has_value()) {
            sa.value_val = Logic4::FromI64(32, *iv, true);
          } else if (pdecl != nullptr && !pdecl->is_type_param) {
            // Unresolved value parameter (e.g. module-instance override): defer to instance pass.
            return base_name;
          } else {
            DataType ndt;
            ndt.kind = BaseTypeKind::kNamed;
            ndt.type_name = id->name;
            sa.is_type = true;
            sa.type_val = ResolveSimpleType(ndt, senv);
          }
        } else if (auto iv = EvalConstI64(*arg.expr_val, senv); iv.has_value()) {
          sa.value_val = Logic4::FromI64(32, *iv, true);
        }
      }
      resolved_args.push_back(std::move(sa));
    }

    const std::string mangled = FormatClassSpecMangledName(base_name, resolved_args);
    if (!specs_.contains(mangled)) {
      specs_.emplace(mangled, ClassSpecialization{
                                  .mangled_name = mangled,
                                  .base_class_name = base_name,
                                  .args = std::move(resolved_args),
                              });
      Enqueue(mangled);
    }
    return mangled;
  }

  SubstEnv BuildSubstEnv(const ClassDecl& cls, const ClassSpecialization& spec) {
    SubstEnv senv;
    std::vector<const ClassSpecArg*> override_by_idx(cls.params.size(), nullptr);
    for (size_t i = 0; i < spec.args.size(); ++i) {
      const ClassSpecArg& a = spec.args[i];
      if (!a.param_name.empty()) {
        for (size_t j = 0; j < cls.params.size(); ++j) {
          if (cls.params[j].name == a.param_name) {
            override_by_idx[j] = &a;
            break;
          }
        }
      } else if (i < cls.params.size()) {
        override_by_idx[i] = &a;
      }
    }
    // Bind parameters in declaration order so dependent defaults (`type RSP = REQ`,
    // `type T = logic [W-1:0]`, `int B = A * 2`) see overridden earlier parameters.
    for (size_t i = 0; i < cls.params.size(); ++i) {
      const ParamDecl& p = cls.params[i];
      if (const ClassSpecArg* a = override_by_idx[i]; a != nullptr) {
        if (p.is_type_param || a->is_type) {
          senv.type_params.insert_or_assign(p.name, a->type_val);
        } else if (a->is_string) {
          senv.str_params.insert_or_assign(p.name, a->string_val);
        } else {
          senv.val_params.insert_or_assign(p.name, a->value_val);
        }
      } else if (p.is_type_param) {
        senv.type_params.insert_or_assign(p.name, ResolveSimpleType(p.type, senv));
      } else if (p.default_value != nullptr) {
        if (const auto* sl = std::get_if<StringLiteralExpr>(&p.default_value->node);
            sl != nullptr) {
          senv.str_params.insert_or_assign(p.name, sl->value);
        } else if (auto iv = EvalConstI64(*p.default_value, senv); iv.has_value()) {
          senv.val_params.insert_or_assign(p.name, Logic4::FromI64(32, *iv, true));
        }
      }
    }
    return senv;
  }

  void ScanDataType(const DataType& dt, const SubstEnv& senv) {
    if (dt.kind == BaseTypeKind::kNamed && !dt.class_param_args.empty()) {
      (void)RegisterSpec(dt.type_name, dt.class_param_args, senv);
    }
    for (const StructFieldDecl& sf : dt.struct_fields) {
      if (sf.type != nullptr) {
        ScanDataType(*sf.type, senv);
      }
    }
  }

  void ScanExpr(const Expr* e, const SubstEnv& senv) {
    if (e == nullptr) {
      return;
    }
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, IdentExpr>) {
            for (const ScopeSegment& seg : node.scope_chain) {
              if (!seg.param_args.empty()) {
                (void)RegisterSpec(seg.name, seg.param_args, senv);
              }
            }
          } else if constexpr (std::is_same_v<T, MemberExpr>) {
            ScanExpr(node.base.get(), senv);
          } else if constexpr (std::is_same_v<T, IndexExpr>) {
            ScanExpr(node.base.get(), senv);
            ScanExpr(node.index.get(), senv);
          } else if constexpr (std::is_same_v<T, SliceExpr>) {
            ScanExpr(node.base.get(), senv);
            ScanExpr(node.lhs.get(), senv);
            ScanExpr(node.rhs.get(), senv);
          } else if constexpr (std::is_same_v<T, UnaryExpr>) {
            ScanExpr(node.operand.get(), senv);
          } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            ScanExpr(node.lhs.get(), senv);
            ScanExpr(node.rhs.get(), senv);
          } else if constexpr (std::is_same_v<T, TernaryExpr>) {
            ScanExpr(node.cond.get(), senv);
            ScanExpr(node.then_expr.get(), senv);
            ScanExpr(node.else_expr.get(), senv);
          } else if constexpr (std::is_same_v<T, CallExpr>) {
            ScanExpr(node.callee.get(), senv);
            for (const ExprPtr& a : node.args) {
              ScanExpr(a.get(), senv);
            }
          } else if constexpr (std::is_same_v<T, CastExpr>) {
            if (node.target_data_type != nullptr) {
              ScanDataType(*node.target_data_type, senv);
            }
            ScanExpr(node.width_expr.get(), senv);
            ScanExpr(node.operand.get(), senv);
          } else if constexpr (std::is_same_v<T, AssignPatternExpr>) {
            if (node.target_data_type != nullptr) {
              ScanDataType(*node.target_data_type, senv);
            }
            ScanExpr(node.size_expr.get(), senv);
            for (const PatternItem& it : node.items) {
              ScanExpr(it.value.get(), senv);
            }
          } else if constexpr (std::is_same_v<T, AssignExpr>) {
            ScanExpr(node.lhs.get(), senv);
            ScanExpr(node.rhs.get(), senv);
          } else if constexpr (std::is_same_v<T, NewExpr>) {
            for (const ScopeSegment& seg : node.scope_chain) {
              if (!seg.param_args.empty()) {
                (void)RegisterSpec(seg.name, seg.param_args, senv);
              }
            }
            ScanExpr(node.array_size.get(), senv);
            for (const ExprPtr& a : node.args) {
              ScanExpr(a.get(), senv);
            }
          } else if constexpr (std::is_same_v<T, ConcatExpr> || std::is_same_v<T, ReplicateExpr>) {
            for (const ExprPtr& el : node.elements) {
              ScanExpr(el.get(), senv);
            }
          }
        },
        e->node);
  }

  void ScanStmt(const Stmt* s, const SubstEnv& senv) {
    if (s == nullptr) {
      return;
    }
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, BlockStmt>) {
            SubstEnv local_env = senv;
            for (const std::unique_ptr<TypedefDecl>& td : node.local_typedefs) {
              if (td != nullptr) {
                ResolvedType trt = ResolveSimpleType(td->type, local_env);
                local_env.type_params.insert_or_assign(td->name, std::move(trt));
              }
            }
            for (const VarDecl& lv : node.local_vars) {
              ScanDataType(lv.type, local_env);
              ScanExpr(lv.init.get(), local_env);
            }
            for (const StmtPtr& st : node.stmts) {
              ScanStmt(st.get(), local_env);
            }
          } else if constexpr (std::is_same_v<T, ForkStmt>) {
            for (const StmtPtr& br : node.branches) {
              ScanStmt(br.get(), senv);
            }
          } else if constexpr (std::is_same_v<T, AssignStmt>) {
            ScanExpr(node.lhs.get(), senv);
            ScanExpr(node.rhs.get(), senv);
          } else if constexpr (std::is_same_v<T, ExprStmt>) {
            ScanExpr(node.expr.get(), senv);
          } else if constexpr (std::is_same_v<T, IfStmt>) {
            ScanExpr(node.cond.get(), senv);
            ScanStmt(node.then_branch.get(), senv);
            ScanStmt(node.else_branch.get(), senv);
          } else if constexpr (std::is_same_v<T, CaseStmt>) {
            ScanExpr(node.selector.get(), senv);
            for (const CaseItem& ci : node.items) {
              ScanStmt(ci.body.get(), senv);
            }
          } else if constexpr (std::is_same_v<T, ForStmt>) {
            for (const VarDecl& iv : node.init_vars) {
              ScanDataType(iv.type, senv);
              ScanExpr(iv.init.get(), senv);
            }
            for (const StmtPtr& st : node.init_stmts) {
              ScanStmt(st.get(), senv);
            }
            ScanExpr(node.cond.get(), senv);
            for (const StmtPtr& st : node.step_stmts) {
              ScanStmt(st.get(), senv);
            }
            ScanStmt(node.body.get(), senv);
          } else if constexpr (std::is_same_v<T, ForeachStmt>) {
            ScanExpr(node.array_expr.get(), senv);
            ScanStmt(node.body.get(), senv);
          } else if constexpr (std::is_same_v<T, WhileStmt> || std::is_same_v<T, RepeatStmt> ||
                               std::is_same_v<T, ForeverStmt> || std::is_same_v<T, DelayStmt> ||
                               std::is_same_v<T, EventCtrlStmt> ||
                               std::is_same_v<T, CycleDelayStmt>) {
            ScanStmt(node.body.get(), senv);
          } else if constexpr (std::is_same_v<T, WaitStmt>) {
            ScanExpr(node.cond.get(), senv);
            ScanStmt(node.body.get(), senv);
          } else if constexpr (std::is_same_v<T, WaitOrderStmt>) {
            for (const ExprPtr& ev : node.events) {
              ScanExpr(ev.get(), senv);
            }
            ScanStmt(node.pass_stmt.get(), senv);
            ScanStmt(node.fail_stmt.get(), senv);
          } else if constexpr (std::is_same_v<T, TriggerStmt>) {
            ScanExpr(node.delay.get(), senv);
            ScanExpr(node.event_expr.get(), senv);
          } else if constexpr (std::is_same_v<T, ReturnStmt>) {
            ScanExpr(node.value.get(), senv);
          } else if constexpr (std::is_same_v<T, ImmediateAssertStmt>) {
            ScanExpr(node.cond.get(), senv);
            ScanStmt(node.pass_stmt.get(), senv);
            ScanStmt(node.fail_stmt.get(), senv);
          } else if constexpr (std::is_same_v<T, ExpectStmt>) {
            ScanStmt(node.pass_stmt.get(), senv);
            ScanStmt(node.fail_stmt.get(), senv);
          } else if constexpr (std::is_same_v<T, CheckerInstStmt>) {
            for (const auto& [_, pe] : node.port_conns) {
              ScanExpr(pe.get(), senv);
            }
          }
        },
        s->node);
  }

  void ScanSubprogram(const SubprogramDecl& sub, const SubstEnv& senv) {
    SubstEnv local_env = senv;
    ScanDataType(sub.return_type, local_env);
    for (const SubprogramArg& a : sub.args) {
      ScanDataType(a.type, local_env);
      ScanExpr(a.default_value.get(), local_env);
    }
    for (const TypedefDecl& td : sub.local_typedefs) {
      ResolvedType trt = ResolveSimpleType(td.type, local_env);
      local_env.type_params.insert_or_assign(td.name, std::move(trt));
    }
    for (const VarDecl& lv : sub.local_vars) {
      ScanDataType(lv.type, local_env);
      ScanExpr(lv.init.get(), local_env);
    }
    for (const StmtPtr& st : sub.body) {
      ScanStmt(st.get(), local_env);
    }
  }

  void ScanClassBody(const ClassDecl& cls, const SubstEnv& senv) {
    const ElabScopeEnv* prev_pkg = active_pkg_env_;
    if (const auto pit = class_pkg_envs_.find(&cls); pit != class_pkg_envs_.end()) {
      active_pkg_env_ = pit->second;
    }
    SubstEnv local_env = senv;
    for (const ImportDecl& imp : cls.imports) {
      if (const auto pit = pkg_envs_.find(imp.package_name); pit != pkg_envs_.end()) {
        local_env.imported_pkgs.push_back(&pit->second);
      }
    }
    if (!cls.base_name.empty() && !cls.base_param_args.empty()) {
      (void)RegisterSpec(cls.base_name, cls.base_param_args, local_env);
    }
    for (const ParamDecl& lp : cls.local_params) {
      if (lp.is_type_param) {
        ResolvedType trt = ResolveSimpleType(lp.type, local_env);
        local_env.type_params.insert_or_assign(lp.name, std::move(trt));
      } else if (lp.default_value != nullptr) {
        if (const auto* sl = std::get_if<StringLiteralExpr>(&lp.default_value->node);
            sl != nullptr) {
          local_env.str_params.insert_or_assign(lp.name, sl->value);
        } else if (auto iv = EvalConstI64(*lp.default_value, local_env); iv.has_value()) {
          local_env.val_params.insert_or_assign(lp.name, Logic4::FromI64(32, *iv, true));
        }
      }
    }
    for (const TypedefDecl& td : cls.typedefs) {
      ResolvedType trt = ResolveSimpleType(td.type, local_env);
      local_env.type_params.insert_or_assign(td.name, std::move(trt));
    }
    for (const VarDecl& f : cls.fields) {
      ScanDataType(f.type, local_env);
      ScanExpr(f.init.get(), local_env);
    }
    for (const SubprogramDecl& m : cls.methods) {
      ScanSubprogram(m, local_env);
    }
    if (const auto oob_it = out_of_block_methods_.find(&cls);
        oob_it != out_of_block_methods_.end()) {
      for (const SubprogramDecl* oob : oob_it->second) {
        ScanSubprogram(*oob, local_env);
      }
    }
    active_pkg_env_ = prev_pkg;
  }

  void ScanModuleItems(const std::vector<ModuleItem>& items, const SubstEnv& senv) {
    SubstEnv local_env = senv;
    for (const ModuleItem& item : items) {
      if (const auto* imp = std::get_if<ImportDecl>(&item.node); imp != nullptr) {
        if (const auto pit = pkg_envs_.find(imp->package_name); pit != pkg_envs_.end()) {
          local_env.imported_pkgs.push_back(&pit->second);
        }
      } else if (const auto* pd = std::get_if<ParamDecl>(&item.node); pd != nullptr) {
        if (pd->is_type_param) {
          ResolvedType trt = ResolveSimpleType(pd->type, local_env);
          local_env.type_params.insert_or_assign(pd->name, std::move(trt));
        } else if (pd->default_value != nullptr) {
          if (const auto* sl = std::get_if<StringLiteralExpr>(&pd->default_value->node);
              sl != nullptr) {
            local_env.str_params.insert_or_assign(pd->name, sl->value);
          } else if (auto iv = EvalConstI64(*pd->default_value, local_env); iv.has_value()) {
            local_env.val_params.insert_or_assign(pd->name, Logic4::FromI64(32, *iv, true));
          }
        }
      } else if (const auto* vd = std::get_if<VarDecl>(&item.node); vd != nullptr) {
        ScanDataType(vd->type, local_env);
        ScanExpr(vd->init.get(), local_env);
      } else if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr) {
        ResolvedType trt = ResolveSimpleType(td->type, local_env);
        local_env.type_params.insert_or_assign(td->name, std::move(trt));
      } else if (const auto* proc = std::get_if<ProcessDecl>(&item.node); proc != nullptr) {
        ScanStmt(proc->body.get(), local_env);
      } else if (const auto* sub = std::get_if<SubprogramDecl>(&item.node); sub != nullptr) {
        if (!param_class_oob_methods_.contains(sub)) {
          ScanSubprogram(*sub, local_env);
        }
      } else if (const auto* cls = std::get_if<ClassDecl>(&item.node);
                 cls != nullptr && cls->params.empty()) {
        ScanClassBody(*cls, local_env);
      } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
        ScanModuleItems(gif->then_items, local_env);
        ScanModuleItems(gif->else_items, local_env);
      } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
        ScanModuleItems(gfor->body_items, local_env);
      }
    }
  }

  const CompilationUnit& unit_;
  const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs_;
  const ElabScopeEnv& unit_scope_;
  std::unordered_map<std::string, ClassSpecialization>& specs_;
  std::unordered_map<std::string, const ModuleDecl*> modules_;
  std::unordered_map<std::string, const ClassDecl*> classes_;
  std::unordered_set<const ClassDecl*> module_local_classes_;
  std::unordered_map<const ClassDecl*, const ElabScopeEnv*> class_pkg_envs_;
  std::unordered_map<const ClassDecl*, std::vector<const SubprogramDecl*>> out_of_block_methods_;
  std::unordered_set<const SubprogramDecl*> param_class_oob_methods_;
  const ElabScopeEnv* active_pkg_env_ = nullptr;
  std::deque<std::string> worklist_;
  std::unordered_set<std::string> queued_;
};

}  // namespace

void DiscoverAllClassSpecializations(const CompilationUnit& unit,
                                     const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                                     const ElabScopeEnv& unit_scope,
                                     std::unordered_map<std::string, ClassSpecialization>& specs) {
  SpecDiscoverer disc(unit, pkg_envs, unit_scope, specs);
  disc.Run();
}

}  // namespace detail

}  // namespace sv::sema
