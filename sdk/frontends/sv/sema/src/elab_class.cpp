/// @file
/// @brief Parameterized class specialization discovery and method/property elaboration helpers.
///
/// Invariant: canonicalizes class parameter argument keys to deduplicate identical specializations.

#include "elab_class.hpp"

#include <algorithm>
#include <deque>
#include <unordered_set>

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
};

class SpecDiscoverer {
 public:
  SpecDiscoverer(const CompilationUnit& unit,
                 const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                 const ElabScopeEnv& unit_scope,
                 std::unordered_map<std::string, ClassSpecialization>& specs)
      : unit_(unit), pkg_envs_(pkg_envs), unit_scope_(unit_scope), specs_(specs) {}

  void Run() {
    // 1. Index every ClassDecl in packages, $unit, and modules.
    for (const PackageDecl& pkg : unit_.packages) {
      for (const ModuleItem& item : pkg.items) {
        if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
          classes_.emplace(cls->name, cls);
        }
      }
    }
    for (const ModuleItem& item : unit_.unit_items) {
      if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
        classes_.emplace(cls->name, cls);
      }
    }
    for (const ModuleDecl& mod : unit_.modules) {
      for (const ModuleItem& item : mod.items) {
        if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
          classes_.emplace(cls->name, cls);
        }
      }
    }

    // Seed worklist with any specializations already recorded during module elaboration.
    for (const auto& [mangled, _] : specs_) {
      Enqueue(mangled);
    }

    // 2. Scan all non-parameterized classes in packages/$unit and all module/package/unit items.
    //    (Module-local classes are scanned inside `ScanModuleItems` with module params in scope.)
    std::unordered_set<const ClassDecl*> module_local_classes;
    for (const ModuleDecl& mod : unit_.modules) {
      for (const ModuleItem& item : mod.items) {
        if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
          module_local_classes.insert(cls);
        }
      }
    }
    const SubstEnv empty_env;
    for (const auto& [cname, cls] : classes_) {
      (void)cname;
      if (cls->params.empty() && !module_local_classes.contains(cls)) {
        ScanClassBody(*cls, empty_env);
      }
    }
    for (const PackageDecl& pkg : unit_.packages) {
      ScanModuleItems(pkg.items, empty_env);
    }
    ScanModuleItems(unit_.unit_items, empty_env);
    for (const ModuleDecl& mod : unit_.modules) {
      SubstEnv mod_env = empty_env;
      for (const ParamDecl& p : mod.params) {
        if (!p.is_type_param && p.default_value != nullptr) {
          if (const auto* sl = std::get_if<StringLiteralExpr>(&p.default_value->node);
              sl != nullptr) {
            mod_env.str_params.insert_or_assign(p.name, sl->value);
          } else if (auto iv = EvalElabConstI64(*p.default_value, unit_scope_, pkg_envs_);
                     iv.has_value()) {
            mod_env.val_params.insert_or_assign(p.name, Logic4::FromI64(32, *iv, true));
          }
        }
      }
      ScanModuleItems(mod.items, mod_env);
    }

    // 3. Fixed-point expansion of discovered specializations (large budget for UVM 1800.2-2020
    //    registries + user classes; true nesting depth is bounded in `Enqueue` to stop cycles).
    size_t expanded = 0;
    while (!worklist_.empty() && expanded < 4096u) {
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
      const SubstEnv senv = BuildSubstEnv(cls, sit->second);
      ScanClassBody(cls, senv);
    }
  }

 private:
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

  ResolvedType ResolveSimpleType(const DataType& dt, const SubstEnv& senv) {
    if (dt.kind == BaseTypeKind::kNamed && dt.class_param_args.empty()) {
      if (const auto tit = senv.type_params.find(dt.type_name); tit != senv.type_params.end()) {
        return tit->second;
      }
      if (!dt.package_name.empty()) {
        if (const auto pit = pkg_envs_.find(dt.package_name); pit != pkg_envs_.end()) {
          if (const auto t = pit->second.typedefs.find(dt.type_name);
              t != pit->second.typedefs.end()) {
            return t->second;
          }
        }
      }
      if (const auto uit = unit_scope_.typedefs.find(dt.type_name);
          uit != unit_scope_.typedefs.end()) {
        return uit->second;
      }
      for (const auto& [pname, penv] : pkg_envs_) {
        (void)pname;
        if (const auto pit = penv.typedefs.find(dt.type_name); pit != penv.typedefs.end()) {
          return pit->second;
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
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kInteger:
        rt.width = 32;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = true;
        break;
      case BaseTypeKind::kShortint:
        rt.width = 16;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kLongint:
        rt.width = 64;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kByte:
        rt.width = 8;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kTime:
        rt.width = 64;
        rt.four_state = true;
        break;
      case BaseTypeKind::kBit:
        rt.width = 1;
        rt.four_state = false;
        break;
      case BaseTypeKind::kReal:
        rt.width = 64;
        rt.is_signed = true;
        rt.four_state = false;
        rt.is_shortreal = dt.is_shortreal;
        break;
      case BaseTypeKind::kString:
      case BaseTypeKind::kEvent:
      case BaseTypeKind::kChandle:
      case BaseTypeKind::kVirtualInterface:
      case BaseTypeKind::kNamed:
        rt.width = 64;
        rt.four_state = false;
        break;
      default:
        rt.width = 1;
        rt.four_state = true;
        break;
    }

    if (!dt.packed_dims.empty() && dt.packed_dims[0].msb != nullptr &&
        dt.packed_dims[0].lsb != nullptr) {
      const auto hi = EvalElabConstI64(*dt.packed_dims[0].msb, unit_scope_, pkg_envs_);
      const auto lo = EvalElabConstI64(*dt.packed_dims[0].lsb, unit_scope_, pkg_envs_);
      if (hi.has_value() && lo.has_value()) {
        rt.width = sv::base::ClampedRangeSpan(*hi, *lo);
        rt.msb = static_cast<int32_t>(*hi);
        rt.lsb = static_cast<int32_t>(*lo);
      }
    }

    if (dt.kind == BaseTypeKind::kNamed && !dt.class_param_args.empty()) {
      rt.type_name = RegisterSpec(dt.type_name, dt.class_param_args, senv);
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
          } else if (auto iv = EvalElabConstI64(*arg.expr_val, unit_scope_, pkg_envs_);
                     iv.has_value()) {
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
        } else if (auto iv = EvalElabConstI64(*arg.expr_val, unit_scope_, pkg_envs_);
                   iv.has_value()) {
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
    // Defaults first (evaluated in order so `type RSP = REQ` works!).
    for (const ParamDecl& p : cls.params) {
      if (p.is_type_param) {
        senv.type_params.insert_or_assign(p.name, ResolveSimpleType(p.type, senv));
      } else if (p.default_value != nullptr) {
        if (const auto* sl = std::get_if<StringLiteralExpr>(&p.default_value->node);
            sl != nullptr) {
          senv.str_params.insert_or_assign(p.name, sl->value);
        } else if (auto iv = EvalElabConstI64(*p.default_value, unit_scope_, pkg_envs_);
                   iv.has_value()) {
          senv.val_params.insert_or_assign(p.name, Logic4::FromI64(32, *iv, true));
        }
      }
    }
    // Apply specialization overrides.
    for (size_t i = 0; i < spec.args.size(); ++i) {
      const ClassSpecArg& a = spec.args[i];
      const ParamDecl* target = nullptr;
      if (!a.param_name.empty()) {
        for (const ParamDecl& p : cls.params) {
          if (p.name == a.param_name) {
            target = &p;
            break;
          }
        }
      } else if (i < cls.params.size()) {
        target = &cls.params[i];
      }
      if (target == nullptr) {
        continue;
      }
      if (target->is_type_param || a.is_type) {
        senv.type_params.insert_or_assign(target->name, a.type_val);
      } else if (a.is_string) {
        senv.str_params.insert_or_assign(target->name, a.string_val);
      } else {
        senv.val_params.insert_or_assign(target->name, a.value_val);
      }
    }
    // Re-resolve any defaulted type param that referenced an earlier param (e.g. `type RSP = REQ`).
    for (size_t i = spec.args.size(); i < cls.params.size(); ++i) {
      const ParamDecl& p = cls.params[i];
      if (p.is_type_param && p.type.kind == BaseTypeKind::kNamed) {
        if (const auto tit = senv.type_params.find(p.type.type_name);
            tit != senv.type_params.end()) {
          senv.type_params.insert_or_assign(p.name, tit->second);
        }
      }
    }
    return senv;
  }

  void ScanDataType(const DataType& dt, const SubstEnv& senv) {
    if (dt.kind == BaseTypeKind::kNamed && !dt.class_param_args.empty()) {
      (void)RegisterSpec(dt.type_name, dt.class_param_args, senv);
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
    SubstEnv local_env = senv;
    if (!cls.base_name.empty() && !cls.base_param_args.empty()) {
      (void)RegisterSpec(cls.base_name, cls.base_param_args, local_env);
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
  }

  void ScanModuleItems(const std::vector<ModuleItem>& items, const SubstEnv& senv) {
    SubstEnv local_env = senv;
    ElabScopeEnv eval_env;
    eval_env.parent = &unit_scope_;
    for (const auto& [k, v] : local_env.val_params) {
      eval_env.params.insert_or_assign(k, v);
    }
    for (const auto& [k, v] : local_env.str_params) {
      eval_env.params.insert_or_assign(k, v);
    }
    for (const ModuleItem& item : items) {
      if (const auto* pd = std::get_if<ParamDecl>(&item.node); pd != nullptr) {
        if (pd->is_type_param) {
          ResolvedType trt = ResolveSimpleType(pd->type, local_env);
          local_env.type_params.insert_or_assign(pd->name, trt);
          eval_env.typedefs.insert_or_assign(pd->name, std::move(trt));
        } else if (pd->default_value != nullptr) {
          if (const auto* sl = std::get_if<StringLiteralExpr>(&pd->default_value->node);
              sl != nullptr) {
            local_env.str_params.insert_or_assign(pd->name, sl->value);
            eval_env.params.insert_or_assign(pd->name, sl->value);
          } else if (auto iv = EvalElabConstI64(*pd->default_value, eval_env, pkg_envs_);
                     iv.has_value()) {
            const Logic4 lv = Logic4::FromI64(32, *iv, true);
            local_env.val_params.insert_or_assign(pd->name, lv);
            eval_env.params.insert_or_assign(pd->name, lv);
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
        ScanSubprogram(*sub, local_env);
      } else if (const auto* cls = std::get_if<ClassDecl>(&item.node);
                 cls != nullptr && cls->params.empty()) {
        ScanClassBody(*cls, local_env);
      }
    }
  }

  const CompilationUnit& unit_;
  const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs_;
  const ElabScopeEnv& unit_scope_;
  std::unordered_map<std::string, ClassSpecialization>& specs_;
  std::unordered_map<std::string, const ClassDecl*> classes_;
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
