#include "sv/sema/elab.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>
#include <utility>

#include "elab_class.hpp"
#include "elab_clocking_bind.hpp"
#include "elab_conformance.hpp"
#include "elab_eval.hpp"
#include "elab_program_checker.hpp"
#include "sv/base/format.hpp"

namespace sv::sema {

using namespace sv::syntax;
using sv::syntax::NetKind;

namespace {

using ScopeEnv = detail::ElabScopeEnv;

class Elaborator {
 public:
  Elaborator(const CompilationUnit& unit, const ElaborateOptions& opts)
      : unit_(unit), opts_(opts) {}

  Result<ElaboratedDesign> Run() {
    ElaboratedDesign design;
    design.timescale = unit_.timescale;
    const size_t errs_before =
        (opts_.diagnostics != nullptr) ? opts_.diagnostics->ErrorCount() : 0u;

    // 1. Index packages, modules, interfaces, and $unit declarations.
    for (const PackageDecl& pkg : unit_.packages) {
      packages_.emplace(pkg.name, &pkg);
      design.packages.emplace(pkg.name, &pkg);
      if (auto st = CollectPackageSymbols(pkg); !st.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(st).error());
        }
        RecordElabError(DiagnosticCode::kElabGeneral, st.error());
      } else if (const auto pit = pkg_envs_.find(pkg.name); pit != pkg_envs_.end()) {
        design.package_params.insert_or_assign(pkg.name, pit->second.params);
        design.package_enums.insert_or_assign(pkg.name, pit->second.enums);
        design.package_typedefs.insert_or_assign(pkg.name, pit->second.typedefs);
      }
    }

    for (const ModuleItem& item : unit_.unit_items) {
      if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr) {
        auto rt = ResolveType(td->type, unit_scope_);
        if (!rt.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(rt).error());
          }
          RecordElabError(DiagnosticCode::kElabGeneral, rt.error());
        } else {
          if (td->is_nettype) {
            rt->is_user_nettype = true;
            rt->user_nettype_name = td->name;
            rt->net_kind = NetKind::kUserDefined;
            rt->nettype_resolve_fn = td->nettype_resolve_fn;
            rt->nettype_resolve_pkg = td->nettype_resolve_pkg;
          }
          for (const auto& [ename, eval] : rt->enum_members) {
            unit_scope_.enums.insert_or_assign(ename, eval);
            design.unit_enums.insert_or_assign(ename, eval);
          }
          unit_scope_.typedefs.insert_or_assign(td->name, std::move(*rt));
        }
      } else if (const auto* p = std::get_if<ParamDecl>(&item.node); p != nullptr) {
        if (p->default_value != nullptr) {
          auto cv = EvalConst(*p->default_value, unit_scope_);
          if (!cv.has_value()) {
            if (!Recovering()) {
              return std::unexpected(std::move(cv).error());
            }
            RecordElabError(DiagnosticCode::kElabConstExpr, cv.error());
          } else {
            unit_scope_.params.insert_or_assign(p->name, std::move(*cv));
          }
        }
      } else if (const auto* imp = std::get_if<ImportDecl>(&item.node); imp != nullptr) {
        design.unit_imports.push_back(*imp);
        if (auto st = ApplyImport(*imp, unit_scope_); !st.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(st).error());
          }
          RecordElabError(DiagnosticCode::kElabUnknownPackage, st.error(),
                          static_cast<uint32_t>(imp->package_name.size()));
        }
      } else if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
        design.unit_classes.emplace(cls->name, cls);
      } else if (const auto* constr_decl = std::get_if<ConstraintDecl>(&item.node);
                 constr_decl != nullptr) {
        design.unit_constraints.push_back(constr_decl);
      } else if (const auto* cg = std::get_if<CovergroupDecl>(&item.node); cg != nullptr) {
        design.unit_covergroups.emplace(cg->name, cg);
      } else if (const auto* sub = std::get_if<SubprogramDecl>(&item.node); sub != nullptr) {
        design.unit_subprograms.emplace(sub->name, sub);
      } else if (const auto* dpi = std::get_if<DpiImportDecl>(&item.node); dpi != nullptr) {
        design.unit_dpi_decls.emplace(dpi->sv_name, dpi);
      } else if (const auto* bd = std::get_if<BindDecl>(&item.node); bd != nullptr) {
        design.unit_binds.push_back(bd);
      }
    }

    for (const ModuleDecl& mod : unit_.modules) {
      modules_.emplace(mod.name, &mod);
    }
    design.module_decls = modules_;

    const auto emit_conformance_err = [this](std::string msg, SourceLoc loc) -> Status {
      return EmitTier2Error(std::move(msg), loc);
    };
    SV_RETURN_IF_ERROR(detail::ValidateUnitConformanceSemantics(unit_, pkg_envs_, unit_scope_,
                                                                emit_conformance_err));

    if (unit_.modules.empty()) {
      if (opts_.allow_no_modules && !opts_.top_module.has_value()) {
        detail::DiscoverAllClassSpecializations(unit_, pkg_envs_, unit_scope_,
                                                class_specializations_);
        design.class_specializations = std::move(class_specializations_);
        if (opts_.diagnostics != nullptr && opts_.diagnostics->ErrorCount() > errs_before) {
          return std::unexpected(opts_.diagnostics->FirstError());
        }
        return design;
      }
      const Error err =
          Error::Make(ErrorCode::kElaboration, "no module declarations found in compilation unit");
      RecordElabError(DiagnosticCode::kElabNoModules, err);
      return std::unexpected(err);
    }

    // 2. Determine top module(s).
    std::vector<const ModuleDecl*> tops;
    if (opts_.top_module.has_value()) {
      const auto it = modules_.find(*opts_.top_module);
      if (it == modules_.end()) {
        std::vector<std::string_view> names;
        names.reserve(unit_.modules.size());
        for (const ModuleDecl& m : unit_.modules) {
          names.push_back(m.name);
        }
        const Error err = Error::Make(ErrorCode::kElaboration,
                                      sv::Format("top module '{}' not found", *opts_.top_module))
                              .WithSuggestions(DidYouMean(*opts_.top_module, names));
        RecordElabError(DiagnosticCode::kElabUnknownTop, err);
        return std::unexpected(err);
      }
      tops.push_back(it->second);
    } else {
      // Auto-infer: modules that are never instantiated by any other module (excluding interfaces).
      std::unordered_set<std::string_view> instantiated;
      CollectInstantiatedNames(unit_.unit_items, instantiated);
      for (const ModuleDecl& mod : unit_.modules) {
        CollectInstantiatedNames(mod.items, instantiated);
      }
      for (const ModuleDecl& mod : unit_.modules) {
        if (!mod.is_interface && !mod.is_checker && !mod.is_nested &&
            !instantiated.contains(mod.name)) {
          tops.push_back(&mod);
        }
      }
      if (tops.empty()) {
        tops.push_back(&unit_.modules.back());
      }
    }

    // 3. Elaborate each top module with CLI `-G` overrides.
    std::unordered_map<std::string, ConstValue> top_overrides;
    for (const auto& [k, v] : opts_.param_overrides) {
      if (auto parsed = Logic4::ParseSvLiteral(v); parsed.has_value()) {
        top_overrides.emplace(k, std::move(*parsed));
      } else {
        top_overrides.emplace(k, v);
      }
    }

    for (const ModuleDecl* top : tops) {
      auto inst = ElaborateModule(*top, top->name, top->name, top_overrides, nullptr, 0);
      if (!inst.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(inst).error());
        }
        RecordElabError(DiagnosticCode::kElabGeneral, inst.error());
        continue;
      }
      design.roots.push_back(std::move(*inst));
    }
    auto bind_st = detail::ApplyBindDirectives(
        design, modules_, unit_scope_, pkg_envs_,
        [this](const ModuleDecl& mod, std::string iname, std::string fpath,
               const std::unordered_map<std::string, ConstValue>& ov, const ModuleInstDecl* ast,
               uint32_t d) {
          return ElaborateModule(mod, std::move(iname), std::move(fpath), ov, ast, d);
        });
    if (!bind_st.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(bind_st).error());
      }
      RecordElabError(DiagnosticCode::kElabGeneral, bind_st.error());
    }
    if (auto vst = detail::ValidateModportAndClockingRefs(design, modules_); !vst.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(vst).error());
      }
      RecordElabError(DiagnosticCode::kElabGeneral, vst.error());
    }
    for (const ElaboratedInstance& root : design.roots) {
      SV_RETURN_IF_ERROR(ValidateTier2Semantics(root));
      SV_RETURN_IF_ERROR(detail::ValidateInstanceConformanceSemantics(root, emit_conformance_err));
    }
    detail::DiscoverParameterizedVifClassSpecs(unit_, modules_, unit_scope_, pkg_envs_,
                                               class_specializations_);
    detail::DiscoverAllClassSpecializations(unit_, pkg_envs_, unit_scope_, class_specializations_);
    design.class_specializations = std::move(class_specializations_);

    if (opts_.diagnostics != nullptr && opts_.diagnostics->ErrorCount() > errs_before) {
      return std::unexpected(opts_.diagnostics->FirstError());
    }
    return design;
  }

 private:
  [[nodiscard]] bool Recovering() const noexcept { return opts_.diagnostics != nullptr; }

  void RecordElabError(DiagnosticCode code, const Error& err, uint32_t span_len = 1) const {
    if (opts_.diagnostics == nullptr) {
      return;
    }
    const uint32_t len = span_len > 0 ? span_len : 1u;
    Diagnostic d = Diagnostic::MakeError(code, err.message,
                                         opts_.sources != nullptr
                                             ? opts_.sources->MakeSpan(err.loc, len)
                                             : DiagnosticSpan::FromSourceLoc(err.loc, len));
    d.suggestions = err.suggestions;
    if (opts_.sources != nullptr) {
      opts_.sources->EnrichDiagnostic(d, err.loc, 0);
    }
    opts_.diagnostics->Emit(std::move(d));
  }

  void RecordElabWarning(DiagnosticCode code, std::string msg, SourceLoc loc,
                         uint32_t span_len = 1) const {
    if (opts_.diagnostics == nullptr) {
      return;
    }
    const uint32_t len = span_len > 0 ? span_len : 1u;
    Diagnostic d =
        Diagnostic::MakeWarning(code, std::move(msg),
                                opts_.sources != nullptr ? opts_.sources->MakeSpan(loc, len)
                                                         : DiagnosticSpan::FromSourceLoc(loc, len));
    if (opts_.sources != nullptr) {
      opts_.sources->EnrichDiagnostic(d, loc, 0);
    }
    opts_.diagnostics->Emit(std::move(d));
  }

  void CollectInstantiatedNames(const std::vector<ModuleItem>& items,
                                std::unordered_set<std::string_view>& out) const {
    for (const ModuleItem& item : items) {
      if (const auto* inst = std::get_if<ModuleInstDecl>(&item.node); inst != nullptr) {
        out.insert(inst->module_type);
      } else if (const auto* bd = std::get_if<BindDecl>(&item.node); bd != nullptr) {
        out.insert(bd->inst.module_type);
      } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
        CollectInstantiatedNames(gif->then_items, out);
        CollectInstantiatedNames(gif->else_items, out);
      } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
        CollectInstantiatedNames(gfor->body_items, out);
      }
    }
  }

  Status CollectPackageSymbols(const PackageDecl& pkg) {
    ScopeEnv env;
    for (const ModuleItem& item : pkg.items) {
      if (const auto* sub = std::get_if<SubprogramDecl>(&item.node);
          sub != nullptr && !sub->is_task) {
        env.functions.insert_or_assign(sub->name, sub);
      }
    }
    for (const ModuleItem& item : pkg.items) {
      if (const auto* imp = std::get_if<ImportDecl>(&item.node); imp != nullptr) {
        SV_RETURN_IF_ERROR(ApplyImport(*imp, env));
      } else if (const auto* p = std::get_if<ParamDecl>(&item.node); p != nullptr) {
        SV_RETURN_IF_ERROR(detail::BindParamDeclElab(
            *p, env, nullptr, pkg_envs_,
            [this, &env](const DataType& dt) { return ResolveType(dt, env); }));
      } else if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr) {
        SV_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(td->type, env));
        if (td->is_nettype) {
          rt.is_user_nettype = true;
          rt.user_nettype_name = td->name;
          rt.net_kind = NetKind::kUserDefined;
          rt.nettype_resolve_fn = td->nettype_resolve_fn;
          rt.nettype_resolve_pkg =
              td->nettype_resolve_pkg.empty() ? pkg.name : td->nettype_resolve_pkg;
        }
        if (td->type.kind == BaseTypeKind::kEnum) {
          SV_RETURN_IF_ERROR(RegisterEnumConstants(td->type, rt.width, env));
        }
        env.typedefs.insert_or_assign(td->name, std::move(rt));
      }
    }
    pkg_envs_.insert_or_assign(pkg.name, std::move(env));
    return OkStatus();
  }

  Status ApplyImport(const ImportDecl& imp, ScopeEnv& env) {
    const auto it = pkg_envs_.find(imp.package_name);
    if (it == pkg_envs_.end()) {
      std::vector<std::string_view> pkg_names;
      pkg_names.reserve(pkg_envs_.size());
      for (const auto& [pname, _] : pkg_envs_) {
        pkg_names.push_back(pname);
      }
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         sv::Format("unknown package '{}'", imp.package_name),
                                         imp.loc)
                                 .WithSuggestions(DidYouMean(imp.package_name, pkg_names)));
    }
    const ScopeEnv& src = it->second;
    if (imp.symbol_name == "*") {
      for (const auto& [k, v] : src.params)
        env.params.insert_or_assign(k, v);
      for (const auto& [k, v] : src.array_params)
        env.array_params.insert_or_assign(k, v);
      for (const auto& [k, v] : src.param_types)
        env.param_types.insert_or_assign(k, v);
      for (const auto& [k, v] : src.typedefs)
        env.typedefs.insert_or_assign(k, v);
      for (const auto& [k, v] : src.enums)
        env.enums.insert_or_assign(k, v);
      for (const auto& [k, v] : src.functions)
        env.functions.insert_or_assign(k, v);
    } else {
      if (const auto pit = src.params.find(imp.symbol_name); pit != src.params.end())
        env.params.insert_or_assign(pit->first, pit->second);
      if (const auto ait = src.array_params.find(imp.symbol_name); ait != src.array_params.end())
        env.array_params.insert_or_assign(ait->first, ait->second);
      if (const auto ptit = src.param_types.find(imp.symbol_name); ptit != src.param_types.end())
        env.param_types.insert_or_assign(ptit->first, ptit->second);
      if (const auto tit = src.typedefs.find(imp.symbol_name); tit != src.typedefs.end())
        env.typedefs.insert_or_assign(tit->first, tit->second);
      if (const auto eit = src.enums.find(imp.symbol_name); eit != src.enums.end())
        env.enums.insert_or_assign(eit->first, eit->second);
      if (const auto fit = src.functions.find(imp.symbol_name); fit != src.functions.end())
        env.functions.insert_or_assign(fit->first, fit->second);
    }
    return OkStatus();
  }

  Result<std::vector<std::pair<std::string, Logic4>>> ExpandEnumMembers(const DataType& dt,
                                                                        uint32_t width,
                                                                        bool is_signed,
                                                                        const ScopeEnv& env) const {
    std::vector<std::pair<std::string, Logic4>> out;
    int64_t next_val = 0;
    for (const EnumMemberDecl& em : dt.enum_members) {
      std::vector<std::string> names;
      if (em.range_start != nullptr) {
        SV_ASSIGN_OR_RETURN(const int64_t first_n, EvalConstI64(*em.range_start, env));
        int64_t lo = 0;
        int64_t hi = 0;
        if (em.range_end != nullptr) {
          SV_ASSIGN_OR_RETURN(hi, EvalConstI64(*em.range_end, env));
          lo = first_n;
        } else {
          if (first_n <= 0) {
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration, "enum range count must be positive", em.loc));
          }
          lo = 0;
          hi = first_n - 1;
        }
        const int64_t span = (lo <= hi) ? (hi - lo) : (lo - hi);
        if (span > 65536) {
          return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                             "enum range exceeds maximum expansion size", em.loc));
        }
        const int64_t step = (lo <= hi) ? 1 : -1;
        names.reserve(static_cast<size_t>(span + 1));
        for (int64_t k = lo;; k += step) {
          names.push_back(em.name + std::to_string(k));
          if (k == hi) {
            break;
          }
        }
      } else {
        names.push_back(em.name);
      }

      bool first_elem = true;
      for (std::string& mname : names) {
        Logic4 member_val;
        if (first_elem && em.value != nullptr) {
          SV_ASSIGN_OR_RETURN(const ConstValue cv, EvalConst(*em.value, env));
          const auto* lv = std::get_if<Logic4>(&cv);
          if (lv == nullptr) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration, "enum value must be an integral constant", em.value->loc));
          }
          member_val = lv->Resize(width, is_signed);
          if (const auto wide = member_val.Resize(64, member_val.IsSigned()).ToU64();
              wide.has_value()) {
            next_val = static_cast<int64_t>(*wide) + 1;
          }
        } else {
          member_val = Logic4::FromI64(width, next_val, is_signed);
          ++next_val;
        }
        first_elem = false;
        out.emplace_back(std::move(mname), std::move(member_val));
      }
    }
    return out;
  }

  Status RegisterEnumConstants(const DataType& dt, uint32_t width, ScopeEnv& env) {
    SV_ASSIGN_OR_RETURN(auto members, ExpandEnumMembers(dt, width, dt.is_signed, env));
    for (auto& [mname, mval] : members) {
      env.enums.insert_or_assign(std::move(mname), std::move(mval));
    }
    return OkStatus();
  }

  Result<ElaboratedInstance> ElaborateModule(
      const ModuleDecl& mod, std::string inst_name, std::string full_path,
      const std::unordered_map<std::string, ConstValue>& overrides, const ModuleInstDecl* inst_ast,
      uint32_t depth,
      const std::unordered_map<std::string, std::vector<ConstValue>>* array_overrides = nullptr,
      const std::unordered_map<std::string, ResolvedType>* type_overrides = nullptr) {
    if (depth > opts_.max_hierarchy_depth) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      sv::Format("module hierarchy depth limit ({}) exceeded at '{}'",
                                 opts_.max_hierarchy_depth, full_path),
                      mod.loc));
    }

    ScopeEnv env = unit_scope_;
    ElaboratedInstance out;
    out.inst_name = std::move(inst_name);
    out.full_path = std::move(full_path);
    out.module_name = mod.name;
    out.is_interface = mod.is_interface;
    out.decl = &mod;
    out.inst_ast = inst_ast;
    out.loc = mod.loc;

    // 1. Apply any header imports & register module-level constant functions first.
    for (const ModuleItem& item : mod.items) {
      if (const auto* imp = std::get_if<ImportDecl>(&item.node); imp != nullptr) {
        if (auto st = ApplyImport(*imp, env); !st.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(st).error());
          }
          RecordElabError(DiagnosticCode::kElabUnknownPackage, st.error(),
                          static_cast<uint32_t>(imp->package_name.size()));
        }
      } else if (const auto* sub = std::get_if<SubprogramDecl>(&item.node);
                 sub != nullptr && !sub->is_task) {
        env.functions.insert_or_assign(sub->name, sub);
      }
    }

    // 2. Bind header parameter ports (override takes precedence over default).
    for (const ParamDecl& p : mod.params) {
      if (p.is_type_param) {
        if (type_overrides != nullptr) {
          if (const auto tit = type_overrides->find(p.name); tit != type_overrides->end()) {
            env.typedefs.insert_or_assign(p.name, tit->second);
            continue;
          }
        }
        SV_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(p.type, env));
        env.typedefs.insert_or_assign(p.name, std::move(rt));
        continue;
      }
      if (array_overrides != nullptr) {
        if (const auto aoit = array_overrides->find(p.name); aoit != array_overrides->end()) {
          if (auto ert = ResolveType(p.type, env); ert.has_value()) {
            env.param_types.insert_or_assign(p.name, std::move(*ert));
          }
          env.array_params.insert_or_assign(p.name, aoit->second);
          continue;
        }
      }
      if (const auto oit = overrides.find(p.name); oit != overrides.end()) {
        env.params.insert_or_assign(p.name, oit->second);
      } else if (p.default_value != nullptr) {
        if (!p.unpacked_dims.empty() ||
            std::holds_alternative<AssignPatternExpr>(p.default_value->node)) {
          auto st = detail::BindParamDeclElab(
              p, env, nullptr, pkg_envs_,
              [this, &env](const DataType& dt) { return ResolveType(dt, env); });
          if (!st.has_value()) {
            if (!Recovering()) {
              return std::unexpected(std::move(st).error());
            }
            RecordElabError(DiagnosticCode::kElabConstExpr, st.error());
            env.params.insert_or_assign(p.name, Logic4::Zero(32, true));
          }
          continue;
        }
        auto cv = EvalConst(*p.default_value, env);
        if (!cv.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(cv).error());
          }
          RecordElabError(DiagnosticCode::kElabConstExpr, cv.error());
          env.params.insert_or_assign(p.name, Logic4::Zero(32, true));
        } else {
          env.params.insert_or_assign(p.name, std::move(*cv));
        }
      } else {
        env.params.insert_or_assign(p.name, Logic4::Zero(32, true));
      }
    }

    // 2b. Pre-bind non-ANSI module-body `parameter`/`localparam` declarations before port
    // resolution so non-ANSI port widths (e.g. `module m (a); parameter W = 8; input [W-1:0] a;`)
    // observe both default values and `#(...)` / `-G` parameter overrides.
    if (mod.params.empty()) {
      for (const ModuleItem& item : mod.items) {
        const auto* bp = std::get_if<ParamDecl>(&item.node);
        if (bp == nullptr) {
          continue;
        }
        if (bp->is_type_param) {
          if (!bp->is_localparam && type_overrides != nullptr) {
            if (const auto tit = type_overrides->find(bp->name); tit != type_overrides->end()) {
              env.typedefs.insert_or_assign(bp->name, tit->second);
              continue;
            }
          }
          if (auto rt = ResolveType(bp->type, env); rt.has_value()) {
            env.typedefs.insert_or_assign(bp->name, std::move(*rt));
          }
          continue;
        }
        if (!bp->is_localparam && array_overrides != nullptr) {
          if (const auto aoit = array_overrides->find(bp->name); aoit != array_overrides->end()) {
            if (auto ert = ResolveType(bp->type, env); ert.has_value()) {
              env.param_types.insert_or_assign(bp->name, std::move(*ert));
            }
            env.array_params.insert_or_assign(bp->name, aoit->second);
            continue;
          }
        }
        if (!bp->is_localparam) {
          if (const auto oit = overrides.find(bp->name); oit != overrides.end()) {
            env.params.insert_or_assign(bp->name, oit->second);
            continue;
          }
        }
        const auto st = detail::BindParamDeclElab(
            *bp, env, nullptr, pkg_envs_,
            [this, &env](const DataType& dt) { return ResolveType(dt, env); });
        (void)st;
      }
    }

    // 3. Resolve ports.
    for (const PortDecl& port : mod.ports) {
      auto rt = ResolveType(port.type, env);
      if (!rt.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(rt).error());
        }
        RecordElabError(DiagnosticCode::kElabGeneral, rt.error());
        continue;
      }
      std::vector<ResolvedUnpackedDim> udims;
      if (auto ust = ResolveUnpackedDims(port.unpacked_dims, env, udims); !ust.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(ust).error());
        }
        RecordElabError(DiagnosticCode::kElabConstExpr, ust.error());
      }
      PortDir pdir = port.dir;
      // IEEE 1800-2023 §23.2.2.3: `interface_port_header` does NOT inherit sticky port direction
      // from a preceding ANSI port, whereas a `typedef` data-type port DOES inherit sticky dir.
      if (!port.has_explicit_dir && rt->kind == BaseTypeKind::kNamed) {
        const size_t hash_pos = rt->type_name.find('#');
        const std::string_view base_name =
            (hash_pos == std::string::npos) ? std::string_view(rt->type_name)
                                            : std::string_view(rt->type_name).substr(0, hash_pos);
        if (base_name == "interface" || !rt->modport_name.empty()) {
          pdir = PortDir::kNone;
        } else if (const auto mit = modules_.find(std::string(base_name));
                   mit != modules_.end() && mit->second->is_interface) {
          pdir = PortDir::kNone;
        }
      }
      env.var_types.insert_or_assign(port.name, *rt);
      out.ports.push_back(ElaboratedSignal{
          .name = port.name,
          .port_dir = pdir,
          .type = std::move(*rt),
          .unpacked_dims = std::move(udims),
          .init_expr = port.default_value.get(),
          .is_static = true,
          .is_untyped = port.is_untyped,
          .loc = port.loc,
      });
    }

    // 4. Process module body items (including generate expansion).
    SV_RETURN_IF_ERROR(ElaborateItems(mod.items, env, out, "", nullptr, depth,
                                      /*skip_imports=*/true, &overrides, array_overrides,
                                      type_overrides));
    SV_RETURN_IF_ERROR(detail::NormalizeProgramAndCheckerInstance(mod, out));

    out.params = std::move(env.params);
    out.array_params = std::move(env.array_params);
    out.param_types = std::move(env.param_types);
    out.typedefs = std::move(env.typedefs);
    out.enum_constants = std::move(env.enums);
    return out;
  }

  Status ElaborateItems(
      const std::vector<ModuleItem>& items, ScopeEnv& env, ElaboratedInstance& out,
      const std::string& gen_prefix, const std::shared_ptr<GenerateContext>& gen_ctx,
      uint32_t depth, bool skip_imports = false,
      const std::unordered_map<std::string, ConstValue>* body_overrides = nullptr,
      const std::unordered_map<std::string, std::vector<ConstValue>>* body_array_overrides =
          nullptr,
      const std::unordered_map<std::string, ResolvedType>* body_type_overrides = nullptr) {
    for (const ModuleItem& item : items) {
      auto item_st = std::visit(
          [&](const auto& node) -> Status {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, ImportDecl>) {
              if (skip_imports) {
                return OkStatus();
              }
              return ApplyImport(node, env);
            } else if constexpr (std::is_same_v<T, ParamDecl>) {
              if (!node.is_localparam && gen_ctx == nullptr) {
                if (node.is_type_param && body_type_overrides != nullptr) {
                  if (const auto tit = body_type_overrides->find(node.name);
                      tit != body_type_overrides->end()) {
                    env.typedefs.insert_or_assign(node.name, tit->second);
                    return OkStatus();
                  }
                }
                if (!node.is_type_param && body_array_overrides != nullptr) {
                  if (const auto aoit = body_array_overrides->find(node.name);
                      aoit != body_array_overrides->end()) {
                    if (auto ert = ResolveType(node.type, env); ert.has_value()) {
                      env.param_types.insert_or_assign(node.name, std::move(*ert));
                    }
                    env.array_params.insert_or_assign(node.name, aoit->second);
                    return OkStatus();
                  }
                }
                if (!node.is_type_param && body_overrides != nullptr) {
                  if (const auto oit = body_overrides->find(node.name);
                      oit != body_overrides->end()) {
                    env.params.insert_or_assign(node.name, oit->second);
                    return OkStatus();
                  }
                }
              }
              return detail::BindParamDeclElab(
                  node, env, gen_ctx.get(), pkg_envs_,
                  [this, &env](const DataType& dt) { return ResolveType(dt, env); });
            } else if constexpr (std::is_same_v<T, TypedefDecl>) {
              SV_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(node.type, env));
              if (node.is_nettype) {
                rt.is_user_nettype = true;
                rt.user_nettype_name = node.name;
                rt.net_kind = NetKind::kUserDefined;
                rt.nettype_resolve_fn = node.nettype_resolve_fn;
                rt.nettype_resolve_pkg = node.nettype_resolve_pkg;
              }
              if (node.type.kind == BaseTypeKind::kEnum) {
                SV_RETURN_IF_ERROR(RegisterEnumConstants(node.type, rt.width, env));
              }
              env.typedefs.insert_or_assign(node.name, std::move(rt));
              return OkStatus();
            } else if constexpr (std::is_same_v<T, VarDecl>) {
              SV_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(node.type, env));
              if (node.type.kind == BaseTypeKind::kEnum) {
                SV_RETURN_IF_ERROR(RegisterEnumConstants(node.type, rt.width, env));
              }
              std::vector<ResolvedUnpackedDim> udims;
              SV_RETURN_IF_ERROR(ResolveUnpackedDims(node.unpacked_dims, env, udims));
              const std::string sname =
                  gen_prefix.empty() ? node.name : (gen_prefix + "." + node.name);
              env.var_types.insert_or_assign(node.name, rt);
              out.signals.push_back(ElaboratedSignal{
                  .name = sname,
                  .port_dir = PortDir::kNone,
                  .type = std::move(rt),
                  .unpacked_dims = std::move(udims),
                  .init_expr = node.init.get(),
                  .is_static = !node.is_automatic,
                  .gen_ctx = gen_ctx,
                  .loc = node.loc,
              });
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ContinuousAssignDecl>) {
              out.assigns.push_back(&node);
              out.assign_gen_ctxs.push_back(gen_ctx);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ProcessDecl>) {
              if (node.body != nullptr) {
                ScanStmtClassSpecs(*node.body, env);
              }
              out.processes.push_back(&node);
              out.process_gen_ctxs.push_back(gen_ctx);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, GateInstDecl>) {
              out.gates.push_back(&node);
              out.gate_gen_ctxs.push_back(gen_ctx);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
              out.subprograms.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, DpiImportDecl>) {
              out.dpi_decls.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ModportDecl>) {
              out.modports.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ClockingDecl>) {
              out.clockings.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, BindDecl>) {
              out.binds.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ClassDecl>) {
              out.classes.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ConstraintDecl>) {
              out.out_of_block_constraints.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, CovergroupDecl>) {
              out.covergroups.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, SvaNamedDecl>) {
              out.sva_decls.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ConcurrentAssertDecl>) {
              out.concurrent_asserts.push_back(&node);
              out.concurrent_assert_gen_ctxs.push_back(gen_ctx);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, GenvarDecl>) {
              return OkStatus();
            } else if constexpr (std::is_same_v<T, GenerateIfDecl>) {
              SV_ASSIGN_OR_RETURN(const int64_t cond, EvalConstI64(*node.cond, env));
              if (cond != 0) {
                const std::string sub =
                    node.then_label.empty()
                        ? gen_prefix
                        : (gen_prefix.empty() ? node.then_label
                                              : gen_prefix + "." + node.then_label);
                auto sub_ctx = std::make_shared<GenerateContext>();
                sub_ctx->prefix = sub;
                if (gen_ctx != nullptr) {
                  sub_ctx->params = gen_ctx->params;
                }
                return ElaborateItems(node.then_items, env, out, sub, sub_ctx, depth);
              }
              if (!node.else_items.empty()) {
                const std::string sub =
                    node.else_label.empty()
                        ? gen_prefix
                        : (gen_prefix.empty() ? node.else_label
                                              : gen_prefix + "." + node.else_label);
                auto sub_ctx = std::make_shared<GenerateContext>();
                sub_ctx->prefix = sub;
                if (gen_ctx != nullptr) {
                  sub_ctx->params = gen_ctx->params;
                }
                return ElaborateItems(node.else_items, env, out, sub, sub_ctx, depth);
              }
              return OkStatus();
            } else if constexpr (std::is_same_v<T, GenerateForDecl>) {
              SV_ASSIGN_OR_RETURN(int64_t cur, EvalConstI64(*node.init_expr, env));
              uint32_t iters = 0;
              while (true) {
                if (iters++ >= opts_.max_generate_iters) {
                  return std::unexpected(
                      Error::Make(ErrorCode::kElaboration,
                                  "generate-for loop exceeded maximum iteration limit", node.loc));
                }
                ScopeEnv iter_env = env;
                const Logic4 genvar_val = Logic4::FromI64(32, cur, true);
                iter_env.params.insert_or_assign(node.var_name, genvar_val);
                SV_ASSIGN_OR_RETURN(const int64_t cond, EvalConstI64(*node.cond_expr, iter_env));
                if (cond == 0) {
                  break;
                }
                const std::string lbl = node.block_label.empty()
                                            ? sv::Format("genblk[{}]", cur)
                                            : sv::Format("{}[{}]", node.block_label, cur);
                const std::string sub =
                    gen_prefix.empty() ? lbl : sv::Format("{}.{}", gen_prefix, lbl);
                auto iter_gen_ctx = std::make_shared<GenerateContext>();
                iter_gen_ctx->prefix = sub;
                if (gen_ctx != nullptr) {
                  iter_gen_ctx->params = gen_ctx->params;
                }
                iter_gen_ctx->params.insert_or_assign(node.var_name, genvar_val);
                SV_RETURN_IF_ERROR(
                    ElaborateItems(node.body_items, iter_env, out, sub, iter_gen_ctx, depth));

                // Step expression: supports `i = i + 1` (stored as RHS `i + 1`) or `i++`.
                if (const auto* u = std::get_if<UnaryExpr>(&node.step_expr->node);
                    u != nullptr && (u->op == UnaryOp::kPostInc || u->op == UnaryOp::kPreInc)) {
                  ++cur;
                } else if (const auto* u2 = std::get_if<UnaryExpr>(&node.step_expr->node);
                           u2 != nullptr &&
                           (u2->op == UnaryOp::kPostDec || u2->op == UnaryOp::kPreDec)) {
                  --cur;
                } else {
                  SV_ASSIGN_OR_RETURN(cur, EvalConstI64(*node.step_expr, iter_env));
                }
              }
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ModuleInstDecl>) {
              // Warn if the same named port is connected more than once on this instance.
              if (Recovering()) {
                std::unordered_set<std::string_view> seen_ports;
                for (const NamedConn& nc : node.port_conns) {
                  if (!nc.port_name.empty() && !seen_ports.insert(nc.port_name).second) {
                    RecordElabWarning(DiagnosticCode::kWarnDuplicatePortConn,
                                      sv::Format("duplicate port connection '.{}' on instance '{}'",
                                                 nc.port_name, node.inst_name),
                                      node.loc, static_cast<uint32_t>(node.inst_name.size()));
                  }
                }
              }
              const auto mit = modules_.find(node.module_type);
              if (mit == modules_.end()) {
                std::vector<std::string_view> names;
                names.reserve(unit_.modules.size());
                for (const ModuleDecl& m : unit_.modules) {
                  names.push_back(m.name);
                }
                const Error err =
                    Error::Make(ErrorCode::kElaboration,
                                sv::Format("unknown module '{}' (or interface)", node.module_type),
                                node.loc)
                        .WithSuggestions(DidYouMean(node.module_type, names));
                if (Recovering()) {
                  RecordElabError(DiagnosticCode::kElabUnknownModule, err,
                                  static_cast<uint32_t>(node.module_type.size()));
                  return OkStatus();
                }
                return std::unexpected(err);
              }
              const ModuleDecl& child_mod = *mit->second;
              // IEEE 1800-2023 §23.3.2.2: Validate named port connections and positional overflow.
              {
                std::unordered_set<std::string_view> valid_ports;
                std::vector<std::string_view> port_names;
                valid_ports.reserve(child_mod.ports.size());
                port_names.reserve(child_mod.ports.size());
                for (const PortDecl& p : child_mod.ports) {
                  valid_ports.insert(p.name);
                  port_names.push_back(p.name);
                }
                size_t positional_count = 0;
                for (const NamedConn& nc : node.port_conns) {
                  if (nc.is_wildcard) {
                    continue;
                  }
                  if (!nc.port_name.empty()) {
                    if (!valid_ports.contains(nc.port_name)) {
                      const Error err =
                          Error::Make(ErrorCode::kElaboration,
                                      sv::Format("port '{}' does not exist in '{}' (instance '{}')",
                                                 nc.port_name, child_mod.name, node.inst_name),
                                      node.loc)
                              .WithSuggestions(DidYouMean(nc.port_name, port_names));
                      if (Recovering()) {
                        RecordElabError(DiagnosticCode::kElabUnknownPort, err,
                                        static_cast<uint32_t>(nc.port_name.size()));
                      } else {
                        return std::unexpected(err);
                      }
                    }
                  } else {
                    ++positional_count;
                    if (positional_count > child_mod.ports.size()) {
                      const Error err = Error::Make(
                          ErrorCode::kElaboration,
                          sv::Format("too many positional port connections on instance '{}' of "
                                     "module '{}' (got {}, expected at most {})",
                                     node.inst_name, child_mod.name, positional_count,
                                     child_mod.ports.size()),
                          node.loc);
                      if (Recovering()) {
                        RecordElabError(DiagnosticCode::kElabUnknownPort, err,
                                        static_cast<uint32_t>(node.inst_name.size()));
                        break;
                      }
                      return std::unexpected(err);
                    }
                  }
                }
              }
              // IEEE 1800-2023 §23.10.2: Validate named parameter overrides against header and
              // body `parameter` declarations on `child_mod`.
              std::unordered_set<std::string_view> valid_params;
              std::vector<std::string_view> param_names;
              for (const ParamDecl& p : child_mod.params) {
                if (!p.is_localparam) {
                  valid_params.insert(p.name);
                  param_names.push_back(p.name);
                }
              }
              for (const ModuleItem& ci : child_mod.items) {
                if (const auto* bp = std::get_if<ParamDecl>(&ci.node);
                    bp != nullptr && !bp->is_localparam) {
                  if (valid_params.insert(bp->name).second) {
                    param_names.push_back(bp->name);
                  }
                }
              }
              std::unordered_map<std::string, ConstValue> child_overrides;
              std::unordered_map<std::string, std::vector<ConstValue>> child_array_overrides;
              std::unordered_map<std::string, ResolvedType> child_type_overrides;
              for (size_t i = 0; i < node.param_overrides.size(); ++i) {
                const NamedConn& ov = node.param_overrides[i];
                if (!ov.port_name.empty() && !valid_params.contains(ov.port_name)) {
                  const Error err =
                      Error::Make(
                          ErrorCode::kElaboration,
                          sv::Format("parameter '{}' does not exist in '{}' (instance '{}')",
                                     ov.port_name, child_mod.name, node.inst_name),
                          node.loc)
                          .WithSuggestions(DidYouMean(ov.port_name, param_names));
                  if (Recovering()) {
                    RecordElabError(DiagnosticCode::kElabUnknownParam, err,
                                    static_cast<uint32_t>(ov.port_name.size()));
                    continue;
                  }
                  return std::unexpected(err);
                }
                if (ov.expr == nullptr) {
                  continue;
                }
                const std::string target_name =
                    !ov.port_name.empty()
                        ? ov.port_name
                        : (i < param_names.size() ? std::string(param_names[i]) : std::string{});
                if (const auto* ta = std::get_if<TypeArgExpr>(&ov.expr->node);
                    ta != nullptr && ta->type != nullptr) {
                  SV_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(*ta->type, env));
                  if (!target_name.empty()) {
                    child_type_overrides.insert_or_assign(target_name, std::move(rt));
                  }
                  continue;
                }
                if (const auto* ov_id = std::get_if<IdentExpr>(&ov.expr->node); ov_id != nullptr) {
                  const ScopeEnv* lookup = &env;
                  if (!ov_id->package_scope.empty()) {
                    if (const auto pit = pkg_envs_.find(ov_id->package_scope);
                        pit != pkg_envs_.end()) {
                      lookup = &pit->second;
                    }
                  }
                  if (const auto tit = lookup->typedefs.find(ov_id->name);
                      tit != lookup->typedefs.end()) {
                    if (!target_name.empty()) {
                      child_type_overrides.insert_or_assign(target_name, tit->second);
                    }
                    continue;
                  }
                  if (const auto ait = lookup->array_params.find(ov_id->name);
                      ait != lookup->array_params.end()) {
                    if (!target_name.empty()) {
                      child_array_overrides.insert_or_assign(target_name, ait->second);
                    }
                    continue;
                  }
                }
                SV_ASSIGN_OR_RETURN(ConstValue val, EvalConst(*ov.expr, env));
                if (!target_name.empty()) {
                  child_overrides.insert_or_assign(target_name, std::move(val));
                }
              }
              const std::string cname =
                  gen_prefix.empty() ? node.inst_name : (gen_prefix + "." + node.inst_name);
              if (node.array_range.has_value()) {
                return detail::ElaborateInstanceArray(
                    node, child_mod, cname, child_overrides, env, pkg_envs_, gen_ctx, depth, out,
                    [this, &child_array_overrides, &child_type_overrides](
                        const ModuleDecl& m, std::string n, std::string p,
                        const std::unordered_map<std::string, ConstValue>& ov,
                        const ModuleInstDecl* a, uint32_t d) {
                      return ElaborateModule(m, std::move(n), std::move(p), ov, a, d,
                                             &child_array_overrides, &child_type_overrides);
                    });
              }
              const std::string cpath = out.full_path + "." + cname;
              SV_ASSIGN_OR_RETURN(
                  ElaboratedInstance child,
                  ElaborateModule(child_mod, cname, cpath, child_overrides, &node, depth + 1,
                                  &child_array_overrides, &child_type_overrides));
              child.gen_ctx = gen_ctx;
              out.children.push_back(std::move(child));
              return OkStatus();
            }
            return OkStatus();
          },
          item.node);
      if (!item_st.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(item_st).error());
        }
        RecordElabError(DiagnosticCode::kElabGeneral, item_st.error());
      }
    }
    return OkStatus();
  }

  // ===========================================================================
  // Type Resolution & Packed Struct Layout (IEEE 1800-2023 §7.2.1)
  // ===========================================================================

  Result<ResolvedType> ResolveType(const DataType& dt, const ScopeEnv& env) {
    ResolvedType rt;
    rt.kind = dt.kind;
    rt.net_kind = dt.net_kind;
    rt.is_signed = dt.is_signed;
    rt.type_name = dt.type_name;
    rt.modport_name = dt.modport_name;

    switch (dt.kind) {
      case BaseTypeKind::kLogic:
        rt.width = 1;
        rt.four_state = true;
        break;
      case BaseTypeKind::kBit:
        rt.width = 1;
        rt.four_state = false;
        break;
      case BaseTypeKind::kInt:
        rt.width = 32;
        rt.msb = 31;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kInteger:
        rt.width = 32;
        rt.msb = 31;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = true;
        break;
      case BaseTypeKind::kShortint:
        rt.width = 16;
        rt.msb = 15;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kLongint:
        rt.width = 64;
        rt.msb = 63;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kByte:
        rt.width = 8;
        rt.msb = 7;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case BaseTypeKind::kTime:
        rt.width = 64;
        rt.msb = 63;
        rt.is_signed = false;
        rt.four_state = true;
        break;
      case BaseTypeKind::kReal:
        rt.width = 64;
        rt.four_state = false;
        rt.is_shortreal = dt.is_shortreal;
        break;
      case BaseTypeKind::kString:
      case BaseTypeKind::kEvent:
      case BaseTypeKind::kChandle:
      case BaseTypeKind::kVoid:
      case BaseTypeKind::kVirtualInterface:
        rt.width = 64;
        rt.four_state = false;
        if (dt.kind == BaseTypeKind::kVirtualInterface && !dt.class_param_args.empty()) {
          rt.type_name = detail::FormatVirtualInterfaceTypeName(dt.type_name, dt.class_param_args,
                                                                modules_, env, pkg_envs_);
        }
        break;
      case BaseTypeKind::kEnum: {
        if (dt.enum_base != nullptr) {
          SV_ASSIGN_OR_RETURN(rt, ResolveType(*dt.enum_base, env));
          rt.kind = BaseTypeKind::kEnum;
        } else {
          rt.width = 32;
          rt.msb = 31;
          rt.is_signed = true;
          rt.four_state = false;
        }
        SV_ASSIGN_OR_RETURN(rt.enum_members, ExpandEnumMembers(dt, rt.width, rt.is_signed, env));
        break;
      }
      case BaseTypeKind::kStructPacked:
      case BaseTypeKind::kUnionPacked:
      case BaseTypeKind::kUnionTagged: {
        SV_ASSIGN_OR_RETURN(rt, detail::ResolveStructOrUnionElab(dt, [&](const DataType& fdt) {
                              return ResolveType(fdt, env);
                            }));
        break;
      }
      case BaseTypeKind::kNamed: {
        const ScopeEnv* lookup = &env;
        if (!dt.package_name.empty()) {
          const auto pit = pkg_envs_.find(dt.package_name);
          if (pit != pkg_envs_.end()) {
            lookup = &pit->second;
          }
        }
        if (const auto tit = lookup->typedefs.find(dt.type_name); tit != lookup->typedefs.end()) {
          rt = tit->second;
          if (dt.net_kind != NetKind::kNone) {
            rt.net_kind = dt.net_kind;
          }
        } else if (dt.is_type_op && dt.package_name.empty()) {
          const size_t dot = dt.type_name.find('.');
          const std::string root_name =
              (dot == std::string::npos) ? dt.type_name : dt.type_name.substr(0, dot);
          if (const auto vit = env.var_types.find(root_name); vit != env.var_types.end()) {
            if (dot == std::string::npos) {
              rt = vit->second;
              rt.net_kind = dt.net_kind;
            } else {
              const std::vector<ResolvedStructField>* fields = &vit->second.struct_fields;
              const ResolvedStructField* matched = nullptr;
              size_t pos = dot + 1;
              while (pos <= dt.type_name.size()) {
                const size_t next_dot = dt.type_name.find('.', pos);
                const std::string_view seg =
                    (next_dot == std::string::npos)
                        ? std::string_view(dt.type_name).substr(pos)
                        : std::string_view(dt.type_name).substr(pos, next_dot - pos);
                matched = nullptr;
                for (const ResolvedStructField& sf : *fields) {
                  if (sf.name == seg) {
                    matched = &sf;
                    break;
                  }
                }
                if (matched == nullptr) {
                  break;
                }
                fields = &matched->sub_fields;
                if (next_dot == std::string::npos) {
                  break;
                }
                pos = next_dot + 1;
              }
              if (matched != nullptr) {
                rt = ResolvedType{};
                rt.kind = matched->sub_fields.empty() ? BaseTypeKind::kLogic
                                                      : BaseTypeKind::kStructPacked;
                rt.net_kind = dt.net_kind;
                rt.width = matched->width;
                rt.msb = (matched->width > 0) ? static_cast<int32_t>(matched->width - 1) : 0;
                rt.lsb = 0;
                rt.is_signed = matched->is_signed;
                rt.is_packed = matched->is_packed;
                rt.four_state = matched->four_state;
                rt.packed_elem_width = matched->packed_elem_width;
                rt.struct_fields = matched->sub_fields;
              } else {
                rt.width = 64;
                rt.four_state = false;
              }
            }
          } else {
            rt.width = 64;
            rt.four_state = false;
          }
        } else {
          // Class handle, parameterized class specialization, semaphore, mailbox, process, or
          // interface port.
          rt.width = 64;
          rt.four_state = false;
          if (!dt.class_param_args.empty()) {
            ClassSpecialization spec;
            spec.base_class_name = dt.type_name;
            for (const ClassParamArg& arg : dt.class_param_args) {
              ClassSpecArg sa;
              sa.param_name = arg.param_name;
              if (arg.is_type && arg.type_val != nullptr) {
                sa.is_type = true;
                SV_ASSIGN_OR_RETURN(sa.type_val, ResolveType(*arg.type_val, env));
              } else if (arg.expr_val != nullptr) {
                if (const auto* sl = std::get_if<StringLiteralExpr>(&arg.expr_val->node);
                    sl != nullptr) {
                  sa.is_string = true;
                  sa.string_val = sl->value;
                } else if (auto iv = EvalConstI64(*arg.expr_val, env); iv.has_value()) {
                  sa.value_val = Logic4::FromI64(32, *iv, true);
                } else if (const auto* id = std::get_if<IdentExpr>(&arg.expr_val->node);
                           id != nullptr) {
                  DataType named_dt;
                  named_dt.kind = BaseTypeKind::kNamed;
                  named_dt.type_name = id->name;
                  named_dt.package_name = id->package_scope;
                  sa.is_type = true;
                  SV_ASSIGN_OR_RETURN(sa.type_val, ResolveType(named_dt, env));
                }
              }
              spec.args.push_back(std::move(sa));
            }
            const std::string mangled = FormatClassSpecMangledName(dt.type_name, spec.args);
            spec.mangled_name = mangled;
            rt.type_name = mangled;
            class_specializations_.emplace(mangled, std::move(spec));
          }
        }
        break;
      }
    }

    // Apply packed dimensions (`logic [7:0]`, `logic [3:0][7:0]`, `data_t [N-1:0]`, ...).
    if (!dt.packed_dims.empty()) {
      const uint32_t base_w =
          (dt.kind == BaseTypeKind::kLogic || dt.kind == BaseTypeKind::kBit) ? 1u : rt.width;
      uint32_t packed_mult = base_w;
      int32_t first_msb = 0;
      int32_t first_lsb = 0;
      uint32_t first_span = 1;
      for (size_t i = 0; i < dt.packed_dims.size(); ++i) {
        const RangeDim& d = dt.packed_dims[i];
        if (d.kind == RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
          SV_ASSIGN_OR_RETURN(const int64_t hi, EvalConstI64(*d.msb, env));
          SV_ASSIGN_OR_RETURN(const int64_t lo, EvalConstI64(*d.lsb, env));
          const auto span = static_cast<uint32_t>(std::abs(hi - lo) + 1);
          packed_mult *= span;
          rt.packed_dims.emplace_back(static_cast<int32_t>(hi), static_cast<int32_t>(lo));
          if (i == 0) {
            first_msb = static_cast<int32_t>(hi);
            first_lsb = static_cast<int32_t>(lo);
            first_span = span;
          }
        } else if (d.kind == RangeDim::Kind::kSize && d.msb != nullptr) {
          SV_ASSIGN_OR_RETURN(const int64_t sz, EvalConstI64(*d.msb, env));
          const auto span = static_cast<uint32_t>(std::max<int64_t>(1, sz));
          packed_mult *= span;
          rt.packed_dims.emplace_back(static_cast<int32_t>(span - 1), 0);
          if (i == 0) {
            first_msb = static_cast<int32_t>(span - 1);
            first_lsb = 0;
            first_span = span;
          }
        }
      }
      rt.width = std::max<uint32_t>(1, packed_mult);
      const bool multi_packed = (dt.packed_dims.size() >= 2) || (base_w > 1u);
      rt.msb = multi_packed ? static_cast<int32_t>(rt.width - 1) : first_msb;
      rt.lsb = multi_packed ? 0 : first_lsb;
      if (multi_packed && first_span > 0) {
        rt.packed_elem_width = rt.width / first_span;
      }
    }

    return rt;
  }

  void ScanStmtClassSpecs(const Stmt& s, const ScopeEnv& env) {
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, BlockStmt>) {
            ScopeEnv local_env = env;
            for (const std::unique_ptr<TypedefDecl>& td : node.local_typedefs) {
              if (td != nullptr) {
                if (auto rt = ResolveType(td->type, local_env); rt.has_value()) {
                  local_env.typedefs.insert_or_assign(td->name, std::move(*rt));
                }
              }
            }
            for (const VarDecl& lv : node.local_vars) {
              if (!lv.type.class_param_args.empty()) {
                const auto resolved = ResolveType(lv.type, local_env);
                (void)resolved;
              }
            }
            for (const StmtPtr& sub : node.stmts) {
              if (sub != nullptr) {
                ScanStmtClassSpecs(*sub, local_env);
              }
            }
          } else if constexpr (std::is_same_v<T, IfStmt>) {
            if (node.then_branch != nullptr)
              ScanStmtClassSpecs(*node.then_branch, env);
            if (node.else_branch != nullptr)
              ScanStmtClassSpecs(*node.else_branch, env);
          } else if constexpr (std::is_same_v<T, ForkStmt>) {
            for (const StmtPtr& br : node.branches) {
              if (br != nullptr)
                ScanStmtClassSpecs(*br, env);
            }
          } else if constexpr (std::is_same_v<T, ForStmt> || std::is_same_v<T, ForeachStmt> ||
                               std::is_same_v<T, WhileStmt> || std::is_same_v<T, RepeatStmt> ||
                               std::is_same_v<T, ForeverStmt> || std::is_same_v<T, DelayStmt> ||
                               std::is_same_v<T, EventCtrlStmt>) {
            if (node.body != nullptr)
              ScanStmtClassSpecs(*node.body, env);
          }
        },
        s.node);
  }

  Status ResolveUnpackedDims(const std::vector<RangeDim>& dims, const ScopeEnv& env,
                             std::vector<ResolvedUnpackedDim>& out) {
    for (const RangeDim& d : dims) {
      ResolvedUnpackedDim rd;
      rd.kind = d.kind;
      rd.assoc_key_type = d.assoc_key_type;
      if (d.kind == RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
        SV_ASSIGN_OR_RETURN(const int64_t l, EvalConstI64(*d.msb, env));
        SV_ASSIGN_OR_RETURN(const int64_t r, EvalConstI64(*d.lsb, env));
        rd.left = static_cast<int32_t>(l);
        rd.right = static_cast<int32_t>(r);
        rd.count = static_cast<uint32_t>(std::abs(l - r) + 1);
      } else if (d.kind == RangeDim::Kind::kSize && d.msb != nullptr) {
        auto sz_res = EvalConstI64(*d.msb, env);
        if (!sz_res.has_value()) {
          if (const auto* id = std::get_if<IdentExpr>(&d.msb->node); id != nullptr) {
            rd.kind = RangeDim::Kind::kAssociative;
            rd.assoc_key_type = id->name;
            out.push_back(std::move(rd));
            continue;
          }
          return std::unexpected(sz_res.error());
        }
        const int64_t sz = *sz_res;
        rd.left = 0;
        rd.right = static_cast<int32_t>(std::max<int64_t>(1, sz) - 1);
        rd.count = static_cast<uint32_t>(std::max<int64_t>(1, sz));
      }
      out.push_back(std::move(rd));
    }
    return OkStatus();
  }

  // ===========================================================================
  // Tier-2 Semantic Validation (IEEE 1800-2023 §6.7.1, §6.20.6, §12.7.3, §16.12)
  // ===========================================================================

  Status EmitTier2Error(std::string msg, SourceLoc loc) const {
    const Error err = Error::Make(ErrorCode::kElaboration, std::move(msg), loc);
    if (Recovering()) {
      RecordElabError(DiagnosticCode::kElabGeneral, err);
      return OkStatus();
    }
    return std::unexpected(err);
  }

  static std::optional<std::string_view> RootAssignIdent(const Expr* e) noexcept {
    while (e != nullptr) {
      if (const auto* id = std::get_if<IdentExpr>(&e->node); id != nullptr) {
        if (id->package_scope.empty() && id->scope_chain.empty()) {
          return id->name;
        }
        return std::nullopt;
      }
      if (const auto* ix = std::get_if<IndexExpr>(&e->node); ix != nullptr) {
        e = ix->base.get();
        continue;
      }
      if (const auto* sl = std::get_if<SliceExpr>(&e->node); sl != nullptr) {
        e = sl->base.get();
        continue;
      }
      return std::nullopt;
    }
    return std::nullopt;
  }

  Status ValidateExprWrites(const Expr* e, const std::unordered_set<std::string>& const_vars,
                            const std::unordered_set<std::string>& ro_loop_vars) const {
    if (e == nullptr) {
      return OkStatus();
    }
    return std::visit(
        [&](const auto& node) -> Status {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, AssignExpr>) {
            if (const auto target = RootAssignIdent(node.lhs.get()); target.has_value()) {
              const std::string tstr(*target);
              if (ro_loop_vars.contains(tstr)) {
                SV_RETURN_IF_ERROR(EmitTier2Error(
                    sv::Format("cannot modify read-only foreach loop variable '{}'", tstr),
                    e->loc));
              } else if (const_vars.contains(tstr)) {
                SV_RETURN_IF_ERROR(EmitTier2Error(
                    sv::Format("cannot assign to const variable '{}'", tstr), e->loc));
              }
            }
            SV_RETURN_IF_ERROR(ValidateExprWrites(node.rhs.get(), const_vars, ro_loop_vars));
          } else if constexpr (std::is_same_v<T, UnaryExpr>) {
            if (node.op == UnaryOp::kPreInc || node.op == UnaryOp::kPreDec ||
                node.op == UnaryOp::kPostInc || node.op == UnaryOp::kPostDec) {
              if (const auto target = RootAssignIdent(node.operand.get()); target.has_value()) {
                const std::string tstr(*target);
                if (ro_loop_vars.contains(tstr)) {
                  SV_RETURN_IF_ERROR(EmitTier2Error(
                      sv::Format("cannot modify read-only foreach loop variable '{}'", tstr),
                      e->loc));
                } else if (const_vars.contains(tstr)) {
                  SV_RETURN_IF_ERROR(EmitTier2Error(
                      sv::Format("cannot assign to const variable '{}'", tstr), e->loc));
                }
              }
            }
            SV_RETURN_IF_ERROR(ValidateExprWrites(node.operand.get(), const_vars, ro_loop_vars));
          } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            SV_RETURN_IF_ERROR(ValidateExprWrites(node.lhs.get(), const_vars, ro_loop_vars));
            SV_RETURN_IF_ERROR(ValidateExprWrites(node.rhs.get(), const_vars, ro_loop_vars));
          } else if constexpr (std::is_same_v<T, TernaryExpr>) {
            SV_RETURN_IF_ERROR(ValidateExprWrites(node.cond.get(), const_vars, ro_loop_vars));
            SV_RETURN_IF_ERROR(ValidateExprWrites(node.then_expr.get(), const_vars, ro_loop_vars));
            SV_RETURN_IF_ERROR(ValidateExprWrites(node.else_expr.get(), const_vars, ro_loop_vars));
          } else if constexpr (std::is_same_v<T, CallExpr>) {
            for (const ExprPtr& arg : node.args) {
              SV_RETURN_IF_ERROR(ValidateExprWrites(arg.get(), const_vars, ro_loop_vars));
            }
          }
          return OkStatus();
        },
        e->node);
  }

  Status ValidateStmtSemantics(const Stmt* s, const std::unordered_set<std::string>& const_vars,
                               const std::unordered_set<std::string>& ro_loop_vars) const {
    if (s == nullptr) {
      return OkStatus();
    }
    return std::visit(
        [&](const auto& node) -> Status {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, BlockStmt>) {
            auto local_const = const_vars;
            auto local_ro = ro_loop_vars;
            for (const VarDecl& lv : node.local_vars) {
              local_ro.erase(lv.name);
              if (lv.is_const) {
                local_const.insert(lv.name);
              } else {
                local_const.erase(lv.name);
              }
            }
            for (const StmtPtr& sub : node.stmts) {
              SV_RETURN_IF_ERROR(ValidateStmtSemantics(sub.get(), local_const, local_ro));
            }
          } else if constexpr (std::is_same_v<T, ForkStmt>) {
            auto local_const = const_vars;
            auto local_ro = ro_loop_vars;
            for (const VarDecl& lv : node.locals) {
              local_ro.erase(lv.name);
              if (lv.is_const) {
                local_const.insert(lv.name);
              } else {
                local_const.erase(lv.name);
              }
            }
            for (const StmtPtr& br : node.branches) {
              SV_RETURN_IF_ERROR(ValidateStmtSemantics(br.get(), local_const, local_ro));
            }
          } else if constexpr (std::is_same_v<T, AssignStmt>) {
            if (const auto target = RootAssignIdent(node.lhs.get()); target.has_value()) {
              const std::string tstr(*target);
              if (ro_loop_vars.contains(tstr)) {
                SV_RETURN_IF_ERROR(EmitTier2Error(
                    sv::Format("cannot modify read-only foreach loop variable '{}'", tstr),
                    s->loc));
              } else if (const_vars.contains(tstr)) {
                SV_RETURN_IF_ERROR(EmitTier2Error(
                    sv::Format("cannot assign to const variable '{}'", tstr), s->loc));
              }
            }
            SV_RETURN_IF_ERROR(ValidateExprWrites(node.rhs.get(), const_vars, ro_loop_vars));
          } else if constexpr (std::is_same_v<T, ExprStmt>) {
            SV_RETURN_IF_ERROR(ValidateExprWrites(node.expr.get(), const_vars, ro_loop_vars));
          } else if constexpr (std::is_same_v<T, IfStmt>) {
            SV_RETURN_IF_ERROR(ValidateExprWrites(node.cond.get(), const_vars, ro_loop_vars));
            SV_RETURN_IF_ERROR(
                ValidateStmtSemantics(node.then_branch.get(), const_vars, ro_loop_vars));
            SV_RETURN_IF_ERROR(
                ValidateStmtSemantics(node.else_branch.get(), const_vars, ro_loop_vars));
          } else if constexpr (std::is_same_v<T, CaseStmt>) {
            for (const CaseItem& ci : node.items) {
              SV_RETURN_IF_ERROR(ValidateStmtSemantics(ci.body.get(), const_vars, ro_loop_vars));
            }
          } else if constexpr (std::is_same_v<T, ForStmt>) {
            auto local_const = const_vars;
            auto local_ro = ro_loop_vars;
            for (const VarDecl& v : node.init_vars) {
              local_ro.erase(v.name);
              if (v.is_const) {
                local_const.insert(v.name);
              } else {
                local_const.erase(v.name);
              }
            }
            for (const StmtPtr& st : node.init_stmts) {
              SV_RETURN_IF_ERROR(ValidateStmtSemantics(st.get(), local_const, local_ro));
            }
            for (const StmtPtr& st : node.step_stmts) {
              SV_RETURN_IF_ERROR(ValidateStmtSemantics(st.get(), local_const, local_ro));
            }
            SV_RETURN_IF_ERROR(ValidateStmtSemantics(node.body.get(), local_const, local_ro));
          } else if constexpr (std::is_same_v<T, ForeachStmt>) {
            std::unordered_set<std::string_view> seen;
            auto local_const = const_vars;
            auto local_ro = ro_loop_vars;
            for (const std::string& lv : node.loop_vars) {
              if (lv.empty()) {
                continue;
              }
              if (!seen.insert(lv).second) {
                SV_RETURN_IF_ERROR(
                    EmitTier2Error(sv::Format("duplicate foreach loop variable '{}'", lv), s->loc));
              }
              local_const.erase(lv);
              local_ro.insert(lv);
            }
            SV_RETURN_IF_ERROR(ValidateStmtSemantics(node.body.get(), local_const, local_ro));
          } else if constexpr (std::is_same_v<T, WhileStmt> || std::is_same_v<T, RepeatStmt> ||
                               std::is_same_v<T, ForeverStmt> || std::is_same_v<T, DelayStmt> ||
                               std::is_same_v<T, EventCtrlStmt> ||
                               std::is_same_v<T, CycleDelayStmt> || std::is_same_v<T, WaitStmt>) {
            SV_RETURN_IF_ERROR(ValidateStmtSemantics(node.body.get(), const_vars, ro_loop_vars));
          } else if constexpr (std::is_same_v<T, ImmediateAssertStmt>) {
            SV_RETURN_IF_ERROR(
                ValidateStmtSemantics(node.pass_stmt.get(), const_vars, ro_loop_vars));
            SV_RETURN_IF_ERROR(
                ValidateStmtSemantics(node.fail_stmt.get(), const_vars, ro_loop_vars));
          }
          return OkStatus();
        },
        s->node);
  }

  Status ValidateSvaPropSemantics(const SvaPropExpr* p) const {
    if (p == nullptr) {
      return OkStatus();
    }
    if (p->kind == SvaPropExpr::Kind::kSAlways && p->has_range &&
        p->range_max == syntax::kSvaUnbounded) {
      SV_RETURN_IF_ERROR(EmitTier2Error(
          "'s_always' requires a bounded range (unbounded '$' not allowed)", p->loc));
    }
    if (p->kind == SvaPropExpr::Kind::kEventually &&
        (!p->has_range || p->range_max == syntax::kSvaUnbounded)) {
      SV_RETURN_IF_ERROR(EmitTier2Error(
          "weak 'eventually' requires a bounded range (unbounded '$' not allowed)", p->loc));
    }
    SV_RETURN_IF_ERROR(ValidateSvaPropSemantics(p->lhs.get()));
    SV_RETURN_IF_ERROR(ValidateSvaPropSemantics(p->rhs.get()));
    return OkStatus();
  }

  Status ValidateTier2Semantics(const ElaboratedInstance& inst) const {
    // 1. IEEE 1800-2023 §6.7.1: built-in nets (`wire`, `tri`, etc.) cannot have a 2-state data
    // type (`bit`, `byte`, `shortint`, `int`, `longint`).
    auto is_2state_net = [](const ResolvedType& rt) noexcept {
      if (rt.net_kind == NetKind::kNone || rt.is_user_nettype ||
          rt.net_kind == NetKind::kUserDefined) {
        return false;
      }
      switch (rt.kind) {
        case BaseTypeKind::kBit:
        case BaseTypeKind::kByte:
        case BaseTypeKind::kShortint:
        case BaseTypeKind::kInt:
        case BaseTypeKind::kLongint:
          return true;
        default:
          return false;
      }
    };
    for (const ElaboratedSignal& sig : inst.signals) {
      if (is_2state_net(sig.type)) {
        SV_RETURN_IF_ERROR(EmitTier2Error(
            sv::Format("net '{}' cannot have a 2-state data type", sig.name), sig.loc));
      }
    }
    for (const ElaboratedSignal& port : inst.ports) {
      if (is_2state_net(port.type)) {
        SV_RETURN_IF_ERROR(EmitTier2Error(
            sv::Format("net port '{}' cannot have a 2-state data type", port.name), port.loc));
      }
    }

    // 2. IEEE 1800-2023 §6.20.6 & §12.7.3: const variable writes and foreach loop checks.
    std::unordered_set<std::string> mod_const_vars;
    if (inst.decl != nullptr) {
      for (const ModuleItem& item : inst.decl->items) {
        if (const auto* vd = std::get_if<VarDecl>(&item.node); vd != nullptr && vd->is_const) {
          mod_const_vars.insert(vd->name);
        }
      }
    }
    const std::unordered_set<std::string> empty_ro;
    for (const ProcessDecl* proc : inst.processes) {
      if (proc != nullptr) {
        SV_RETURN_IF_ERROR(ValidateStmtSemantics(proc->body.get(), mod_const_vars, empty_ro));
      }
    }
    for (const SubprogramDecl* sub : inst.subprograms) {
      if (sub == nullptr) {
        continue;
      }
      auto sub_const = mod_const_vars;
      for (const SubprogramArg& a : sub->args) {
        if (a.is_const) {
          sub_const.insert(a.name);
        } else {
          sub_const.erase(a.name);
        }
      }
      for (const VarDecl& lv : sub->local_vars) {
        if (lv.is_const) {
          sub_const.insert(lv.name);
        } else {
          sub_const.erase(lv.name);
        }
      }
      for (const StmtPtr& st : sub->body) {
        SV_RETURN_IF_ERROR(ValidateStmtSemantics(st.get(), sub_const, empty_ro));
      }
    }

    // 3. IEEE 1800-2023 §16.12.11 / §16.12.13: unbounded range on `s_always` / weak `eventually`.
    for (const ConcurrentAssertDecl* ca : inst.concurrent_asserts) {
      if (ca != nullptr) {
        SV_RETURN_IF_ERROR(ValidateSvaPropSemantics(ca->prop.root_prop.get()));
      }
    }
    for (const SvaNamedDecl* sd : inst.sva_decls) {
      if (sd != nullptr && !sd->is_sequence) {
        SV_RETURN_IF_ERROR(ValidateSvaPropSemantics(sd->body.root_prop.get()));
      }
    }

    for (const ElaboratedInstance& child : inst.children) {
      SV_RETURN_IF_ERROR(ValidateTier2Semantics(child));
    }
    return OkStatus();
  }

  // ===========================================================================
  // Compile-Time Constant Evaluator (delegated to elab_eval.cpp)
  // ===========================================================================

  Result<int64_t> EvalConstI64(const Expr& e, const ScopeEnv& env) const {
    return detail::EvalElabConstI64(e, env, pkg_envs_);
  }

  Result<ConstValue> EvalConst(const Expr& e, const ScopeEnv& env) const {
    return detail::EvalElabConst(e, env, pkg_envs_);
  }

  const CompilationUnit& unit_;
  const ElaborateOptions& opts_;
  ScopeEnv unit_scope_;
  std::unordered_map<std::string, const PackageDecl*> packages_;
  std::unordered_map<std::string, ScopeEnv> pkg_envs_;
  std::unordered_map<std::string, const ModuleDecl*> modules_;
  mutable std::unordered_map<std::string, ClassSpecialization> class_specializations_;
};

size_t CountInstances(const ElaboratedInstance& inst) noexcept {
  size_t n = 1;
  for (const ElaboratedInstance& c : inst.children) {
    n += CountInstances(c);
  }
  return n;
}

size_t CountSignals(const ElaboratedInstance& inst) noexcept {
  size_t n = inst.ports.size() + inst.signals.size();
  for (const ElaboratedInstance& c : inst.children) {
    n += CountSignals(c);
  }
  return n;
}

}  // namespace

size_t ElaboratedDesign::TotalInstances() const noexcept {
  size_t total = 0;
  for (const ElaboratedInstance& r : roots) {
    total += CountInstances(r);
  }
  return total;
}

size_t ElaboratedDesign::TotalSignals() const noexcept {
  size_t total = 0;
  for (const ElaboratedInstance& r : roots) {
    total += CountSignals(r);
  }
  return total;
}

Result<ElaboratedDesign> Elaborate(const CompilationUnit& unit, const ElaborateOptions& options) {
  Elaborator elab(unit, options);
  return elab.Run();
}

}  // namespace sv::sema
