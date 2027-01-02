/// @file
/// @brief IEEE 1800-2023 hierarchical elaborator (`Elaborate`), parameter specialization, and
/// generate expansion.
///
/// Invariant: enforces recursion depth caps, caches canonical bodies, and applies `bind` directives
/// post-elaboration.

#include "sv/sema/elab.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <unordered_set>
#include <utility>

#include "elab_body_cache.hpp"
#include "elab_class.hpp"
#include "elab_clocking_bind.hpp"
#include "elab_conformance.hpp"
#include "elab_eval.hpp"
#include "elab_partition_cache.hpp"
#include "elab_program_checker.hpp"
#include "sv/base/format.hpp"
#include "sv/base/range_span.hpp"
#include "sv/sema/design_index.hpp"
#include "sv/sema/sema_partition.hpp"
#include "sv/sema/type_guid.hpp"

namespace sv::sema {

using namespace sv::syntax;
using sv::syntax::NetKind;

namespace {

using ScopeEnv = detail::ElabScopeEnv;

constexpr uint32_t kMaxNestedClassDepth = 32u;

[[nodiscard]] bool SubtreeHasActiveBinds(const ElaboratedInstance& inst) noexcept {
  if (!inst.ActiveBinds().empty()) {
    return true;
  }
  for (const ElaboratedInstance& ch : inst.children) {
    if (SubtreeHasActiveBinds(ch)) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] bool SubtreeHasNullDecl(const ElaboratedInstance& inst) noexcept {
  if (inst.decl == nullptr || inst.canonical_body == nullptr ||
      inst.canonical_body->decl == nullptr) {
    return true;
  }
  for (const ElaboratedInstance& ch : inst.children) {
    if (SubtreeHasNullDecl(ch)) {
      return true;
    }
  }
  return false;
}

void AssignInlineNominalTypeGuid(const DataType& dt, ResolvedType& rt,
                                 std::string_view canonical_scope) noexcept {
  if (dt.kind == BaseTypeKind::kEnum || dt.kind == BaseTypeKind::kStructPacked ||
      dt.kind == BaseTypeKind::kUnionPacked || dt.kind == BaseTypeKind::kUnionTagged) {
    rt.type_guid = ComputeTypeGUID(rt, canonical_scope);
  } else if (rt.type_guid.IsZero()) {
    rt.type_guid = ComputeTypeGUID(rt, canonical_scope);
  }
}

void PopulateClassSpecializationGuids(
    std::unordered_map<std::string, ClassSpecialization>& specs) noexcept {
  for (auto& [_, spec] : specs) {
    for (ClassSpecArg& arg : spec.args) {
      if (arg.is_type && arg.type_val.type_guid.IsZero()) {
        arg.type_val.type_guid = ComputeTypeGUID(arg.type_val);
      }
    }
    if (spec.class_guid.IsZero()) {
      spec.class_guid = ComputeClassGUID(spec);
    }
  }
}

[[nodiscard]] std::optional<int64_t> RoundDoubleToI64Elab(double d) noexcept {
  if (!std::isfinite(d)) {
    return std::nullopt;
  }
  const double r = std::round(d);
  constexpr double kMinI64 = -9223372036854775808.0;
  constexpr double kMaxI64Exclusive = 9223372036854775808.0;
  if (r < kMinI64 || r >= kMaxI64Exclusive) {
    return std::nullopt;
  }
  return static_cast<int64_t>(std::llround(r));
}

[[nodiscard]] bool HasExplicitClassParamType(const DataType& dt) noexcept {
  return !(dt.kind == BaseTypeKind::kLogic && dt.packed_dims.empty() && !dt.is_signed &&
           !dt.explicit_unsigned);
}

[[nodiscard]] std::string UnquoteCliParamString(std::string_view raw) {
  if (raw.size() >= 2u && raw.front() == '"' && raw.back() == '"') {
    const std::string_view inner = raw.substr(1u, raw.size() - 2u);
    std::string out;
    out.reserve(inner.size());
    for (size_t i = 0; i < inner.size(); ++i) {
      if (inner[i] == '\\' && i + 1u < inner.size() &&
          (inner[i + 1u] == '"' || inner[i + 1u] == '\\')) {
        out.push_back(inner[i + 1u]);
        ++i;
      } else {
        out.push_back(inner[i]);
      }
    }
    return out;
  }
  return std::string(raw);
}

[[nodiscard]] ConstValue ParseCliParamOverrideValue(std::string_view raw) {
  if (raw.size() >= 2u && raw.front() == '"' && raw.back() == '"') {
    return ConstValue{UnquoteCliParamString(raw)};
  }
  if (auto parsed = Logic4::ParseSvLiteral(raw); parsed.has_value()) {
    return ConstValue{std::move(*parsed)};
  }
  if (raw.find('.') != std::string_view::npos || raw.find('e') != std::string_view::npos ||
      raw.find('E') != std::string_view::npos) {
    const std::string buf(raw);
    char* end = nullptr;
    const double dval = std::strtod(buf.c_str(), &end);
    if (end != nullptr && end != buf.c_str() && *end == '\0') {
      return ConstValue{dval};
    }
  }
  return ConstValue{std::string(raw)};
}

[[nodiscard]] Logic4 PackStringLiteralToLogic4Elab(std::string_view s) {
  if (s.empty()) {
    return Logic4::Zero(8u, false);
  }
  const auto width = static_cast<uint32_t>(s.size() * 8u);
  Logic4 out = Logic4::Zero(width, false);
  for (size_t i = 0; i < s.size(); ++i) {
    const auto ch = static_cast<uint32_t>(static_cast<uint8_t>(s[i]));
    const auto byte_lsb = static_cast<uint32_t>((s.size() - 1u - i) * 8u);
    for (uint32_t b = 0; b < 8u; ++b) {
      out.SetBit(byte_lsb + b, ((ch >> b) & 1u) != 0u ? Bit4::kOne : Bit4::kZero);
    }
  }
  return out;
}

[[nodiscard]] std::optional<double> ConstValueToDoubleElab(const ConstValue& cv) noexcept {
  if (const auto* dv = std::get_if<double>(&cv); dv != nullptr) {
    return *dv;
  }
  if (const auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
    if (!lv->IsKnown()) {
      return 0.0;
    }
    if (lv->IsSigned()) {
      const auto wide = lv->Resize(64, true).ToU64();
      return wide.has_value() ? static_cast<double>(static_cast<int64_t>(*wide)) : 0.0;
    }
    const auto u = lv->ToU64();
    return u.has_value() ? static_cast<double>(*u) : 0.0;
  }
  return std::nullopt;
}

class Elaborator {
 public:
  Elaborator(const CompilationUnit& unit, const ElaborateOptions& opts)
      : unit_(unit), opts_(opts) {}

  Timescale EffectiveUnitTimescale() const noexcept {
    Timescale ts = unit_.timescale;
    if (unit_.unit_timeunit_exp.has_value()) {
      ts.unit_exp = *unit_.unit_timeunit_exp;
    }
    if (unit_.unit_timeprecision_exp.has_value()) {
      ts.precision_exp = *unit_.unit_timeprecision_exp;
    } else {
      ts.precision_exp = std::min(ts.precision_exp, ts.unit_exp);
    }
    return ts;
  }

  Result<ElaboratedDesign> Run() {
    ElaboratedDesign design;
    design.timescale = unit_.timescale;
    unit_scope_.timescale = EffectiveUnitTimescale();
    unit_scope_.max_const_func_steps = opts_.max_const_func_steps;
    unit_scope_.max_const_func_depth = opts_.max_const_func_depth;
    unit_scope_.class_const_table = &class_const_table_;
    class_const_table_.lazy_resolve = [this](std::span<const detail::ScopeSegmentView> chain,
                                             const ScopeEnv& eval_env) -> const ScopeEnv* {
      return ResolveClassConstChain(chain, eval_env);
    };
    active_roots_ = &design.roots;
    struct ActiveRootsGuard {
      const std::vector<ElaboratedInstance>*& slot;
      ~ActiveRootsGuard() noexcept { slot = nullptr; }
    } active_roots_guard{active_roots_};
    const size_t errs_before =
        (opts_.diagnostics != nullptr) ? opts_.diagnostics->ErrorCount() : 0u;

    // 0. Pre-index module/interface/program declarations so early package, `$unit`, and
    //    parameterized class type resolution (e.g., `virtual my_if#(16)`) can inspect interface
    //    parameter lists before module hierarchy elaboration begins.
    for (const ModuleDecl& mod : unit_.modules) {
      const std::string lib = mod.library_name.empty() ? "work" : mod.library_name;
      const std::string lkey = lib + '\0' + mod.name;
      if (mod.is_extern) {
        modules_by_lib_.try_emplace(lkey, &mod);
        modules_.try_emplace(mod.name, &mod);
      } else {
        modules_by_lib_.insert_or_assign(lkey, &mod);
        if (lib == "work" || !modules_.contains(mod.name)) {
          modules_.insert_or_assign(mod.name, &mod);
        }
      }
    }
    design.module_decls = modules_;

    // 1. Pre-index all class declarations (including nested classes and isolated `-sfcu` units)
    //    so `ResolveType` inside packages, `$unit`, and modules can inspect class parameter lists.
    known_pkg_names_.insert("std");
    known_pkg_names_.insert("UPF");
    for (const PackageDecl& pkg : unit_.packages) {
      known_pkg_names_.insert(pkg.name);
    }
    CollectAllClasses(unit_.unit_items, "");
    for (const std::vector<ModuleItem>& file_items : unit_.isolated_unit_items) {
      CollectAllClasses(file_items, "");
    }
    for (const PackageDecl& pkg : unit_.packages) {
      CollectAllClasses(pkg.items, pkg.name);
    }
    for (const ModuleDecl& mod : unit_.modules) {
      CollectAllClasses(mod.items, "");
    }

    // 1a. Seed built-in IEEE 1800 `std` and IEEE 1801 `UPF` packages, then index user packages,
    // modules, and $unit.
    ScopeEnv std_env;
    std_env.max_const_func_steps = opts_.max_const_func_steps;
    std_env.max_const_func_depth = opts_.max_const_func_depth;
    std_env.class_const_table = &class_const_table_;
    pkg_envs_.emplace("std", std::move(std_env));
    const bool has_user_upf_pkg =
        std::ranges::any_of(unit_.packages, [](const PackageDecl& p) { return p.name == "UPF"; });
    if (!has_user_upf_pkg) {
      const PackageDecl& upf_pkg = GetBuiltinUpfPackageDecl();
      packages_.emplace(upf_pkg.name, &upf_pkg);
      design.packages.emplace(upf_pkg.name, &upf_pkg);
      if (auto st = CollectPackageSymbols(upf_pkg); st.has_value()) {
        if (pkg_envs_.contains(upf_pkg.name)) {
          exported_packages_.insert_or_assign(upf_pkg.name, false);
        }
      }
    }
    for (const PackageDecl& pkg : unit_.packages) {
      packages_.emplace(pkg.name, &pkg);
      design.packages.emplace(pkg.name, &pkg);
      if (auto st = CollectPackageSymbols(pkg); !st.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(st).error());
        }
        RecordElabError(DiagnosticCode::kElabGeneral, st.error());
      } else if (pkg_envs_.contains(pkg.name)) {
        if (const auto iit = pkg_internal_envs_.find(pkg.name); iit != pkg_internal_envs_.end()) {
          RecordClassOwnerEnvs(pkg.items, &iit->second);
        }
        exported_packages_.insert_or_assign(pkg.name, true);
      }
    }

    for (const ModuleItem& item : unit_.unit_items) {
      if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr) {
        std::vector<std::pair<std::string, Logic4>> inline_enums;
        auto rt = ResolveType(td->type, unit_scope_, &inline_enums);
        if (!rt.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(rt).error());
          }
          RecordElabError(DiagnosticCode::kElabGeneral, rt.error());
        } else {
          if (auto ust = ResolveTypedefUnpackedDims(*td, unit_scope_, *rt); !ust.has_value()) {
            if (!Recovering()) {
              return std::unexpected(std::move(ust).error());
            }
            RecordElabError(DiagnosticCode::kElabConstExpr, ust.error());
          }
          if (td->is_nettype) {
            rt->is_user_nettype = true;
            rt->user_nettype_name = td->name;
            rt->net_kind = NetKind::kUserDefined;
            rt->nettype_resolve_fn = td->nettype_resolve_fn;
            rt->nettype_resolve_pkg = td->nettype_resolve_pkg;
          }
          if (td->type.kind == BaseTypeKind::kEnum) {
            for (const auto& [ename, eval] : inline_enums) {
              unit_scope_.Enums().insert_or_assign(ename, eval);
              design.unit_enums.insert_or_assign(ename, eval);
            }
          }
          AssignTypedefTypeGuid(*td, *rt, "$unit::" + td->name);
          MaybeRecordScopedConstAliasForTypedef(td->name, td->type, *rt, unit_scope_, unit_scope_);
          unit_scope_.Typedefs().insert_or_assign(td->name, std::move(*rt));
        }
      } else if (const auto* p = std::get_if<ParamDecl>(&item.node); p != nullptr) {
        if (p->default_value != nullptr || p->is_type_param) {
          auto st = detail::BindParamDeclElab(
              *p, unit_scope_, nullptr, pkg_envs_,
              [this](const DataType& dt) { return ResolveType(dt, unit_scope_); });
          if (!st.has_value()) {
            if (!Recovering()) {
              return std::unexpected(std::move(st).error());
            }
            RecordElabError(DiagnosticCode::kElabConstExpr, st.error());
          } else if (p->is_type_param) {
            if (const ResolvedType* trt = unit_scope_.FindTypedef(p->name); trt != nullptr) {
              MaybeRecordScopedConstAliasForTypedef(p->name, p->type, *trt, unit_scope_,
                                                    unit_scope_);
            }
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
        RegisterClassConstDecl(*cls, "$unit::" + cls->name, &unit_scope_, unit_scope_);
        SV_RETURN_IF_ERROR(RegisterUnitClassRec(*cls, "", unit_scope_, design));
      } else if (const auto* constr_decl = std::get_if<ConstraintDecl>(&item.node);
                 constr_decl != nullptr) {
        design.unit_constraints.push_back(constr_decl);
      } else if (const auto* cg = std::get_if<CovergroupDecl>(&item.node); cg != nullptr) {
        design.unit_covergroups.emplace(cg->name, cg);
        SV_RETURN_IF_ERROR(
            BindCovergroupTransitionBins(*cg, unit_scope_, design.unit_bound_transition_bins));
      } else if (const auto* sub = std::get_if<SubprogramDecl>(&item.node); sub != nullptr) {
        design.unit_subprograms.emplace(sub->name, sub);
        if (!sub->is_task) {
          unit_scope_.Functions().insert_or_assign(sub->name, sub);
        }
      } else if (const auto* dpi = std::get_if<DpiImportDecl>(&item.node); dpi != nullptr) {
        design.unit_dpi_decls.emplace(dpi->sv_name, dpi);
      } else if (const auto* bd = std::get_if<BindDecl>(&item.node); bd != nullptr) {
        design.unit_binds.push_back(bd);
      }
    }

    // Build per-file isolated `$unit` scopes when loaded under `-sfcu` (`--separate-units`).
    isolated_unit_scopes_.clear();
    isolated_unit_scopes_.reserve(unit_.isolated_unit_items.size());
    for (size_t iso_idx = 0; iso_idx < unit_.isolated_unit_items.size(); ++iso_idx) {
      const std::vector<ModuleItem>& file_items = unit_.isolated_unit_items[iso_idx];
      ScopeEnv iso_env;
      iso_env.timescale = EffectiveUnitTimescale();
      iso_env.max_const_func_steps = opts_.max_const_func_steps;
      iso_env.max_const_func_depth = opts_.max_const_func_depth;
      iso_env.class_const_table = &class_const_table_;
      for (const ModuleItem& item : file_items) {
        if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr) {
          std::vector<std::pair<std::string, Logic4>> inline_enums;
          if (auto rt = ResolveType(td->type, iso_env, &inline_enums); rt.has_value()) {
            (void)ResolveTypedefUnpackedDims(*td, iso_env, *rt);
            if (td->is_nettype) {
              rt->is_user_nettype = true;
              rt->user_nettype_name = td->name;
              rt->net_kind = NetKind::kUserDefined;
              rt->nettype_resolve_fn = td->nettype_resolve_fn;
              rt->nettype_resolve_pkg = td->nettype_resolve_pkg;
            }
            if (td->type.kind == BaseTypeKind::kEnum) {
              for (const auto& [ename, eval] : inline_enums) {
                iso_env.Enums().insert_or_assign(ename, eval);
              }
            }
            AssignTypedefTypeGuid(*td, *rt, sv::Format("$unit_{}::{}", iso_idx + 1u, td->name));
            MaybeRecordScopedConstAliasForTypedef(td->name, td->type, *rt, iso_env, iso_env);
            iso_env.Typedefs().insert_or_assign(td->name, std::move(*rt));
          }
        } else if (const auto* p = std::get_if<ParamDecl>(&item.node); p != nullptr) {
          if (p->default_value != nullptr || p->is_type_param) {
            (void)detail::BindParamDeclElab(
                *p, iso_env, nullptr, pkg_envs_,
                [this, &iso_env](const DataType& dt) { return ResolveType(dt, iso_env); });
            if (p->is_type_param) {
              if (const ResolvedType* trt = iso_env.FindTypedef(p->name); trt != nullptr) {
                MaybeRecordScopedConstAliasForTypedef(p->name, p->type, *trt, iso_env, iso_env);
              }
            }
          }
        } else if (const auto* imp = std::get_if<ImportDecl>(&item.node); imp != nullptr) {
          (void)ApplyImport(*imp, iso_env);
        } else if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
          RegisterClassConstDecl(*cls, sv::Format("$unit_{}::{}", iso_idx + 1u, cls->name),
                                 &iso_env, iso_env);
          SV_RETURN_IF_ERROR(RegisterUnitClassRec(*cls, "", iso_env, design));
        } else if (const auto* sub = std::get_if<SubprogramDecl>(&item.node); sub != nullptr) {
          if (!sub->is_task) {
            iso_env.Functions().insert_or_assign(sub->name, sub);
          }
        }
      }
      isolated_unit_scopes_.push_back(std::move(iso_env));
    }
    RecordClassOwnerEnvs(unit_.unit_items, &unit_scope_);
    for (size_t idx = 0; idx < unit_.isolated_unit_items.size(); ++idx) {
      if (idx < isolated_unit_scopes_.size()) {
        RecordClassOwnerEnvs(unit_.isolated_unit_items[idx], &isolated_unit_scopes_[idx]);
      }
    }

    auto make_unit_tables = [](const ScopeEnv& src) -> std::shared_ptr<const UnitScopeTables> {
      auto tbl = std::make_shared<UnitScopeTables>();
      tbl->params = src.params;
      if (const auto* r = src.RareOrNull(); r != nullptr) {
        if (!r->array_params.empty()) {
          tbl->array_params = r->array_params;
        }
        if (!r->aggregate_params.empty()) {
          tbl->aggregate_params.reserve(r->aggregate_params.size());
          for (const auto& [k, v] : r->aggregate_params) {
            tbl->aggregate_params.emplace(k, std::make_shared<const AggregateConstValue>(v));
          }
        }
        if (!r->param_types.empty()) {
          tbl->param_types = r->param_types;
        }
        if (!r->typedefs.empty()) {
          tbl->typedefs = r->typedefs;
        }
        if (!r->enums.empty()) {
          tbl->enum_constants = r->enums;
        }
      }
      return tbl;
    };
    unit_scope_tables_ = make_unit_tables(unit_scope_);
    isolated_unit_tables_.clear();
    isolated_unit_tables_.reserve(isolated_unit_scopes_.size());
    for (const ScopeEnv& iso : isolated_unit_scopes_) {
      isolated_unit_tables_.push_back(make_unit_tables(iso));
    }
    design.unit_scope = unit_scope_tables_;

    // Bind package covergroups (classes were pre-indexed above).
    for (const PackageDecl& pkg : unit_.packages) {
      const ScopeEnv& penv =
          pkg_internal_envs_.contains(pkg.name)
              ? pkg_internal_envs_.at(pkg.name)
              : (pkg_envs_.contains(pkg.name) ? pkg_envs_.at(pkg.name) : unit_scope_);
      for (const ModuleItem& item : pkg.items) {
        if (const auto* cg = std::get_if<CovergroupDecl>(&item.node); cg != nullptr) {
          SV_RETURN_IF_ERROR(
              BindCovergroupTransitionBins(*cg, penv, design.unit_bound_transition_bins));
        } else if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
          SV_RETURN_IF_ERROR(BindClassCovergroupsRec(*cls, penv, design));
        }
      }
    }

    const auto emit_conformance_err = [this](std::string msg, SourceLoc loc) -> Status {
      return EmitTier2Error(std::move(msg), loc);
    };
    const auto emit_conformance_coded = [this](DiagnosticCode code, std::string msg,
                                               SourceLoc loc) -> Status {
      return EmitCodedError(code, std::move(msg), loc);
    };
    SV_RETURN_IF_ERROR(detail::ValidateUnitConformanceSemantics(
        unit_, pkg_envs_, unit_scope_, emit_conformance_err, emit_conformance_coded,
        opts_.vcs_compat));

    std::vector<std::string> explicit_tops;
    auto push_explicit_top = [&](const std::string& name) {
      if (!name.empty() && std::ranges::find(explicit_tops, name) == explicit_tops.end()) {
        explicit_tops.push_back(name);
      }
    };
    if (opts_.top_module.has_value()) {
      push_explicit_top(*opts_.top_module);
    }
    for (const std::string& tm : opts_.top_modules) {
      push_explicit_top(tm);
    }

    if (unit_.modules.empty()) {
      if (opts_.allow_no_modules && explicit_tops.empty()) {
        detail::DiscoverAllClassSpecializations(unit_, pkg_envs_, pkg_internal_envs_, unit_scope_,
                                                isolated_unit_scopes_, class_specializations_);
        PopulateClassSpecializationGuids(class_specializations_);
        design.class_specializations = std::move(class_specializations_);
        ExportPackageSymbolsToDesign(design);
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

    // 1b. Resolve active Clause 33 `config` declaration (if requested or matched).
    if (opts_.config_name.has_value()) {
      for (const ConfigDecl& cfg : unit_.configs) {
        if (cfg.name == *opts_.config_name) {
          active_config_ = &cfg;
          break;
        }
      }
      if (active_config_ == nullptr) {
        const Error err =
            Error::Make(ErrorCode::kElaboration,
                        sv::Format("configuration '{}' not found (IEEE 1800-2023 Clause 33)",
                                   *opts_.config_name));
        RecordElabError(DiagnosticCode::kElabConfigBinding, err);
        return std::unexpected(err);
      }
    } else if (!explicit_tops.empty()) {
      if (explicit_tops.size() == 1u && !modules_.contains(explicit_tops.front())) {
        for (const ConfigDecl& cfg : unit_.configs) {
          if (cfg.name == explicit_tops.front()) {
            active_config_ = &cfg;
            break;
          }
        }
      } else if (unit_.configs.size() == 1u) {
        const ConfigDecl& cfg = unit_.configs.front();
        bool all_in_cfg = !cfg.design_cells.empty();
        for (const std::string& req_top : explicit_tops) {
          std::string_view cell_only = req_top;
          if (const size_t dot = cell_only.rfind('.'); dot != std::string_view::npos) {
            cell_only = cell_only.substr(dot + 1u);
          }
          const bool matched = std::ranges::any_of(
              cfg.design_cells, [&](const auto& lc) { return lc.second == cell_only; });
          if (!matched) {
            all_in_cfg = false;
            break;
          }
        }
        if (all_in_cfg) {
          active_config_ = &cfg;
        }
      }
    } else if (unit_.configs.size() == 1u) {
      active_config_ = &unit_.configs.front();
    }

    if (active_config_ != nullptr) {
      for (const ConfigRuleDecl& rule : active_config_->rules) {
        if (rule.kind == ConfigRuleDecl::Kind::kDefaultLiblist) {
          default_liblist_ = rule.liblist;
        } else if (rule.kind == ConfigRuleDecl::Kind::kInstanceUse) {
          instance_use_rules_.insert_or_assign(rule.target, &rule);
        } else if (rule.kind == ConfigRuleDecl::Kind::kInstanceLiblist) {
          instance_liblist_rules_.insert_or_assign(rule.target, &rule);
        } else if (rule.kind == ConfigRuleDecl::Kind::kCellUse) {
          std::string cell_target = rule.target;
          if (const size_t dot = cell_target.rfind('.'); dot != std::string::npos) {
            cell_target = cell_target.substr(dot + 1u);
          }
          cell_use_rules_.insert_or_assign(std::move(cell_target), &rule);
        } else if (rule.kind == ConfigRuleDecl::Kind::kCellLiblist) {
          std::string cell_target = rule.target;
          if (const size_t dot = cell_target.rfind('.'); dot != std::string::npos) {
            cell_target = cell_target.substr(dot + 1u);
          }
          cell_liblist_rules_.insert_or_assign(std::move(cell_target), &rule);
        }
      }
    }

    // 2. Determine top module(s).
    const bool top_is_config_name = explicit_tops.size() == 1u && active_config_ != nullptr &&
                                    explicit_tops.front() == active_config_->name &&
                                    !modules_.contains(explicit_tops.front());
    std::vector<const ModuleDecl*> tops;
    if (!explicit_tops.empty() && !top_is_config_name) {
      std::vector<std::string_view> names;
      for (const std::string& req_top : explicit_tops) {
        const ModuleDecl* found = nullptr;
        if (const auto it = modules_.find(req_top); it != modules_.end()) {
          found = it->second;
        } else if (const size_t dot = req_top.find('.');
                   dot != std::string::npos && dot > 0u && dot + 1u < req_top.size()) {
          found = LookupModuleInLib(req_top.substr(0, dot), req_top.substr(dot + 1u));
        }
        if (found == nullptr) {
          if (names.empty()) {
            names.reserve(unit_.modules.size());
            for (const ModuleDecl& m : unit_.modules) {
              names.push_back(m.name);
            }
          }
          const Error err =
              Error::Make(ErrorCode::kElaboration, sv::Format("top module '{}' not found", req_top))
                  .WithSuggestions(DidYouMean(req_top, names));
          if (Recovering()) {
            RecordElabError(DiagnosticCode::kElabUnknownTop, err);
            continue;
          }
          RecordElabError(DiagnosticCode::kElabUnknownTop, err);
          return std::unexpected(err);
        }
        if (std::ranges::find(tops, found) == tops.end()) {
          tops.push_back(found);
        }
      }
      if (tops.empty()) {
        return std::unexpected(
            opts_.diagnostics != nullptr
                ? opts_.diagnostics->FirstError()
                : Error::Make(ErrorCode::kElaboration, "no valid top modules found"));
      }
    } else if (active_config_ != nullptr && !active_config_->design_cells.empty()) {
      for (const auto& [lib, cell] : active_config_->design_cells) {
        const ModuleDecl* found = LookupModuleInLib(lib, cell);
        if (found == nullptr) {
          const Error err = Error::Make(
              ErrorCode::kElaboration,
              sv::Format("config '{}' design cell '{}' not found (IEEE 1800-2023 Clause 33)",
                         active_config_->name, cell),
              active_config_->loc);
          if (Recovering()) {
            RecordElabError(DiagnosticCode::kElabConfigBinding, err,
                            static_cast<uint32_t>(cell.size()));
            continue;
          }
          return std::unexpected(err);
        }
        tops.push_back(found);
      }
      if (tops.empty()) {
        return std::unexpected(
            opts_.diagnostics != nullptr
                ? opts_.diagnostics->FirstError()
                : Error::Make(ErrorCode::kElaboration, "no valid design cells in configuration"));
      }
    } else {
      // Auto-infer: modules that are never instantiated by any other module (excluding interfaces).
      std::unordered_set<std::string_view> instantiated;
      CollectInstantiatedNames(unit_.unit_items, instantiated);
      for (const ModuleDecl& mod : unit_.modules) {
        CollectInstantiatedNames(mod.items, instantiated);
      }
      for (const ModuleDecl& mod : unit_.modules) {
        if (!mod.is_interface && !mod.is_checker && !mod.is_nested && !mod.is_extern &&
            !instantiated.contains(mod.name)) {
          tops.push_back(&mod);
        }
      }
      if (tops.empty()) {
        tops.push_back(&unit_.modules.back());
      }
    }

    for (const ModuleDecl* top : tops) {
      root_names_.insert(top->name);
    }

    // 3. Elaborate each top module with CLI `-G` / `-pvalue+` overrides (and rooted `defparam`s).
    std::unordered_map<std::string, ConstValue> top_overrides;
    std::vector<std::pair<std::string, ConstValue>> cli_rel_overrides;
    std::vector<std::pair<std::string, ConstValue>> cli_rooted_overrides;
    for (const auto& [k, v] : opts_.param_overrides) {
      ConstValue parsed = ParseCliParamOverrideValue(v);
      const size_t last_dot = k.rfind('.');
      if (last_dot == std::string::npos) {
        top_overrides.insert_or_assign(k, std::move(parsed));
      } else if (last_dot > 0u && last_dot + 1u < k.size()) {
        const std::string_view target_inst = std::string_view(k).substr(0, last_dot);
        const size_t first_dot = target_inst.find('.');
        std::string_view first_seg =
            (first_dot == std::string_view::npos) ? target_inst : target_inst.substr(0, first_dot);
        if (const size_t br = first_seg.find('['); br != std::string_view::npos) {
          first_seg = first_seg.substr(0, br);
        }
        if (root_names_.contains(std::string(first_seg))) {
          cli_rooted_overrides.emplace_back(k, std::move(parsed));
        } else {
          cli_rel_overrides.emplace_back(k, std::move(parsed));
        }
      }
    }
    PreCollectRootDefparams(tops, top_overrides);

    // Apply root-relative hierarchical overrides first, then explicit rooted overrides so rooted
    // CLI paths deterministically take precedence over both root-relative overrides and `defparam`.
    for (const auto& [full_key, val] : cli_rel_overrides) {
      const size_t last_dot = full_key.rfind('.');
      const std::string target_inst = full_key.substr(0, last_dot);
      const std::string param_name = full_key.substr(last_dot + 1u);
      for (const ModuleDecl* top : tops) {
        const std::string qualified_inst = sv::Format("{}.{}", top->name, target_inst);
        defparams_by_inst_[qualified_inst].insert_or_assign(param_name, val);
        cli_hier_override_keys_.insert(sv::Format("{}.{}", qualified_inst, param_name));
      }
    }
    for (const auto& [full_key, val] : cli_rooted_overrides) {
      const size_t last_dot = full_key.rfind('.');
      const std::string target_inst = full_key.substr(0, last_dot);
      const std::string param_name = full_key.substr(last_dot + 1u);
      defparams_by_inst_[target_inst].insert_or_assign(param_name, val);
      cli_hier_override_keys_.insert(sv::Format("{}.{}", target_inst, param_name));
    }

    root_decls_ = tops;
    root_top_overrides_ = top_overrides;
    for (const ModuleDecl* top : tops) {
      std::unordered_map<std::string, ConstValue> root_ov = top_overrides;
      if (const auto dpit = defparams_by_inst_.find(top->name);
          dpit != defparams_by_inst_.end() && !dpit->second.empty()) {
        for (const auto& [pname, pval] : dpit->second) {
          root_ov.insert_or_assign(pname, pval);
        }
      }
      liblist_stack_.push_back(default_liblist_);
      auto inst = ElaborateModule(*top, top->name, top->name, root_ov, nullptr, 0);
      liblist_stack_.pop_back();
      if (!inst.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(inst).error());
        }
        RecordElabError(DiagnosticCode::kElabGeneral, inst.error());
        continue;
      }
      design.roots.push_back(std::move(*inst));
    }
    SV_RETURN_IF_ERROR(ValidateUnappliedConfigRules());
    auto bind_st = detail::ApplyBindDirectives(
        design, modules_, unit_scope_, pkg_envs_,
        [this](const ModuleDecl& mod, std::string iname, std::string fpath,
               const detail::BoundParamOverrides& po, const ModuleInstDecl* ast, uint32_t d) {
          return ElaborateModule(
              mod, std::move(iname), std::move(fpath), po.overrides, ast, d,
              po.array_overrides.empty() ? nullptr : &po.array_overrides,
              po.type_overrides.empty() ? nullptr : &po.type_overrides,
              po.aggregate_overrides.empty() ? nullptr : &po.aggregate_overrides);
        },
        [this](const ModuleDecl& child_mod, const ModuleInstDecl& inst_node,
               const detail::ElabScopeEnv& env,
               bool is_bind) { return BindParamOverrides(child_mod, inst_node, env, is_bind); });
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
    std::unordered_set<const CanonicalInstanceBody*> validated_tier2_bodies;
    const detail::EmitConformanceWarningFn emit_conformance_warn =
        Recovering() ? detail::EmitConformanceWarningFn([this](DiagnosticCode code, std::string msg,
                                                               SourceLoc loc, uint32_t span_len) {
          RecordElabWarning(code, std::move(msg), loc, span_len);
        })
                     : detail::EmitConformanceWarningFn{};
    for (const ElaboratedInstance& root : design.roots) {
      SV_RETURN_IF_ERROR(ValidateTier2Semantics(root, validated_tier2_bodies));
      SV_RETURN_IF_ERROR(detail::ValidateInstanceConformanceSemantics(
          root, emit_conformance_err, emit_conformance_warn, unit_.default_nettype,
          emit_conformance_coded));
    }
    // Compute global minimum time precision across all elaborated instances and compilation-unit
    // timescale declarations (IEEE 1800-2023 §3.14.2.3 / §22.7).
    auto record_prec = [&](int32_t prec_exp) {
      if (!design.global_time_precision.has_value() || prec_exp < *design.global_time_precision) {
        design.global_time_precision = prec_exp;
      }
    };
    if (unit_.unit_timeprecision_exp.has_value()) {
      record_prec(*unit_.unit_timeprecision_exp);
    } else if (unit_.unit_timeunit_exp.has_value()) {
      record_prec(*unit_.unit_timeunit_exp);
    }
    auto scan_inst_prec = [&](const ElaboratedInstance& inst, auto& self) -> void {
      if (inst.timescale.has_value()) {
        record_prec(inst.timescale->precision_exp);
      }
      for (const ElaboratedInstance& ch : inst.children) {
        self(ch, self);
      }
    };
    for (const ElaboratedInstance& root : design.roots) {
      scan_inst_prec(root, scan_inst_prec);
    }

    detail::DiscoverParameterizedVifClassSpecs(unit_, modules_, unit_scope_, pkg_envs_,
                                               class_specializations_);
    detail::DiscoverAllClassSpecializations(unit_, pkg_envs_, pkg_internal_envs_, unit_scope_,
                                            isolated_unit_scopes_, class_specializations_);
    PopulateClassSpecializationGuids(class_specializations_);
    design.class_specializations = std::move(class_specializations_);
    ExportPackageSymbolsToDesign(design);
    design.canonical_body_hits = body_cache_.Hits();
    design.canonical_body_misses = body_cache_.Misses();
    design.partition_cache_hits = partition_hits_;
    design.partition_body_hits = partition_body_hits_;
    design.partition_disk_hits = partition_disk_hits_;
    design.partition_cache_misses = partition_misses_;
    design.partition_cache_invalidations = partition_invalidations_;
    design.retained_ast_owners = std::move(retained_ast_owners_);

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
    struct ActivePkgGuard {
      std::string& slot;
      std::string saved;
      ActivePkgGuard(std::string& s, std::string next) noexcept : slot(s), saved(std::move(s)) {
        slot = std::move(next);
      }
      ~ActivePkgGuard() noexcept { slot = std::move(saved); }
      ActivePkgGuard(const ActivePkgGuard&) = delete;
      ActivePkgGuard& operator=(const ActivePkgGuard&) = delete;
    } active_pkg_guard{active_pkg_name_, pkg.name};

    ScopeEnv internal_env;
    ScopeEnv export_env;
    const Timescale unit_ts = EffectiveUnitTimescale();
    internal_env.timescale = unit_ts;
    export_env.timescale = unit_ts;
    internal_env.max_const_func_steps = opts_.max_const_func_steps;
    export_env.max_const_func_steps = opts_.max_const_func_steps;
    internal_env.max_const_func_depth = opts_.max_const_func_depth;
    export_env.max_const_func_depth = opts_.max_const_func_depth;
    internal_env.class_const_table = &class_const_table_;
    export_env.class_const_table = &class_const_table_;
    std::vector<ImportDecl> pkg_imports;
    for (const ModuleItem& item : pkg.items) {
      if (const auto* sub = std::get_if<SubprogramDecl>(&item.node);
          sub != nullptr && !sub->is_task) {
        internal_env.Functions().insert_or_assign(sub->name, sub);
        export_env.Functions().insert_or_assign(sub->name, sub);
      }
    }
    for (const ModuleItem& item : pkg.items) {
      if (const auto* imp = std::get_if<ImportDecl>(&item.node); imp != nullptr) {
        pkg_imports.push_back(*imp);
        SV_RETURN_IF_ERROR(ApplyImport(*imp, internal_env));
      } else if (const auto* exp = std::get_if<PackageExportDecl>(&item.node); exp != nullptr) {
        if (exp->package_name == "*" && exp->symbol_name == "*") {
          for (const ImportDecl& prior_imp : pkg_imports) {
            SV_RETURN_IF_ERROR(ApplyImport(prior_imp, export_env));
          }
        } else {
          const ImportDecl reexp{
              .package_name = exp->package_name,
              .symbol_name = exp->symbol_name,
              .loc = exp->loc,
          };
          SV_RETURN_IF_ERROR(ApplyImport(reexp, internal_env));
          SV_RETURN_IF_ERROR(ApplyImport(reexp, export_env));
        }
      } else if (const auto* p = std::get_if<ParamDecl>(&item.node); p != nullptr) {
        SV_RETURN_IF_ERROR(detail::BindParamDeclElab(
            *p, internal_env, nullptr, pkg_envs_,
            [this, &internal_env](const DataType& dt) { return ResolveType(dt, internal_env); }));
        if (const auto pit = internal_env.params.find(p->name); pit != internal_env.params.end()) {
          export_env.params.insert_or_assign(pit->first, pit->second);
        }
        if (const auto* ir = internal_env.RareOrNull(); ir != nullptr) {
          if (const auto ait = ir->array_params.find(p->name); ait != ir->array_params.end()) {
            export_env.ArrayParams().insert_or_assign(ait->first, ait->second);
          }
          if (const auto agit = ir->aggregate_params.find(p->name);
              agit != ir->aggregate_params.end()) {
            export_env.AggregateParams().insert_or_assign(agit->first, agit->second);
          }
          if (const auto ptit = ir->param_types.find(p->name); ptit != ir->param_types.end()) {
            export_env.ParamTypes().insert_or_assign(ptit->first, ptit->second);
          }
          if (p->is_type_param) {
            if (const auto tit = ir->typedefs.find(p->name); tit != ir->typedefs.end()) {
              MaybeRecordScopedConstAliasForTypedef(p->name, p->type, tit->second, internal_env,
                                                    internal_env, &export_env);
              export_env.Typedefs().insert_or_assign(tit->first, tit->second);
            }
          }
        }
      } else if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
        RegisterClassConstDecl(*cls, pkg.name + "::" + cls->name, &internal_env, internal_env,
                               &export_env);
      } else if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr) {
        std::vector<std::pair<std::string, Logic4>> inline_enums;
        SV_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(td->type, internal_env, &inline_enums));
        SV_RETURN_IF_ERROR(ResolveTypedefUnpackedDims(*td, internal_env, rt));
        if (td->is_nettype) {
          rt.is_user_nettype = true;
          rt.user_nettype_name = td->name;
          rt.net_kind = NetKind::kUserDefined;
          rt.nettype_resolve_fn = td->nettype_resolve_fn;
          rt.nettype_resolve_pkg =
              td->nettype_resolve_pkg.empty() ? pkg.name : td->nettype_resolve_pkg;
        }
        if (td->type.kind == BaseTypeKind::kEnum) {
          for (const auto& [ename, eval] : inline_enums) {
            internal_env.Enums().insert_or_assign(ename, eval);
            export_env.Enums().insert_or_assign(ename, eval);
          }
        }
        AssignTypedefTypeGuid(*td, rt, pkg.name + "::" + td->name);
        MaybeRecordScopedConstAliasForTypedef(td->name, td->type, rt, internal_env, internal_env,
                                              &export_env);
        internal_env.Typedefs().insert_or_assign(td->name, rt);
        export_env.Typedefs().insert_or_assign(td->name, std::move(rt));
      } else if (const auto* vd = std::get_if<VarDecl>(&item.node); vd != nullptr) {
        std::vector<std::pair<std::string, Logic4>> inline_enums;
        if (auto rt = ResolveType(vd->type, internal_env, &inline_enums); rt.has_value()) {
          if (vd->type.kind == BaseTypeKind::kEnum) {
            for (const auto& [ename, eval] : inline_enums) {
              internal_env.Enums().insert_or_assign(ename, eval);
              export_env.Enums().insert_or_assign(ename, eval);
            }
          }
          std::vector<ResolvedUnpackedDim> udims;
          if (!vd->unpacked_dims.empty()) {
            (void)ResolveUnpackedDims(vd->unpacked_dims, internal_env, udims);
          }
          if (!rt->unpacked_dims.empty()) {
            udims.insert(udims.end(), rt->unpacked_dims.begin(), rt->unpacked_dims.end());
            rt->unpacked_dims.clear();
            RestoreStrippedUnpackedElemGuid(*rt);
          }
          AssignInlineNominalTypeGuid(vd->type, *rt, pkg.name + "::" + vd->name);
          internal_env.VarTypes().insert_or_assign(vd->name, *rt);
          export_env.VarTypes().insert_or_assign(vd->name, std::move(*rt));
          if (!udims.empty()) {
            internal_env.VarUnpackedDims().insert_or_assign(vd->name, udims);
            export_env.VarUnpackedDims().insert_or_assign(vd->name, std::move(udims));
          }
        }
      }
    }
    pkg_internal_envs_.insert_or_assign(pkg.name, std::move(internal_env));
    pkg_envs_.insert_or_assign(pkg.name, std::move(export_env));
    return OkStatus();
  }

  void ExportPackageSymbolsToDesign(ElaboratedDesign& design) {
    for (const auto& [pkg_name, export_aggregates] : exported_packages_) {
      const auto pit = pkg_envs_.find(pkg_name);
      if (pit == pkg_envs_.end()) {
        continue;
      }
      ScopeEnv& penv = pit->second;
      design.package_params.insert_or_assign(pkg_name, std::move(penv.params));

      if (auto* pr = penv.MutableRareOrNull(); pr != nullptr) {
        design.package_param_types.insert_or_assign(pkg_name, std::move(pr->param_types));
        if (export_aggregates) {
          std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>> moved_aggs;
          if (!pr->aggregate_params.empty()) {
            moved_aggs.reserve(pr->aggregate_params.size());
            while (!pr->aggregate_params.empty()) {
              auto nh = pr->aggregate_params.extract(pr->aggregate_params.begin());
              moved_aggs.emplace(std::move(nh.key()), std::make_shared<const AggregateConstValue>(
                                                          std::move(nh.mapped())));
            }
          }
          design.package_aggregate_params.insert_or_assign(pkg_name, std::move(moved_aggs));
        }
        design.package_enums.insert_or_assign(pkg_name, std::move(pr->enums));
        design.package_typedefs.insert_or_assign(pkg_name, std::move(pr->typedefs));
      } else {
        design.package_param_types.insert_or_assign(
            pkg_name, std::unordered_map<std::string, ResolvedType>{});
        if (export_aggregates) {
          design.package_aggregate_params.insert_or_assign(
              pkg_name,
              std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>>{});
        }
        design.package_enums.insert_or_assign(pkg_name, std::unordered_map<std::string, Logic4>{});
        design.package_typedefs.insert_or_assign(pkg_name,
                                                 std::unordered_map<std::string, ResolvedType>{});
      }
      pkg_envs_.erase(pit);
    }
    exported_packages_.clear();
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
    const auto* sr = src.RareOrNull();
    if (imp.symbol_name == "*") {
      for (const auto& [k, v] : src.params)
        env.params.insert_or_assign(k, v);
      if (sr != nullptr) {
        for (const auto& [k, v] : sr->array_params)
          env.ArrayParams().insert_or_assign(k, v);
        for (const auto& [k, v] : sr->aggregate_params)
          env.AggregateParams().insert_or_assign(k, v);
        for (const auto& [k, v] : sr->param_types)
          env.ParamTypes().insert_or_assign(k, v);
        for (const auto& [k, v] : sr->typedefs)
          env.Typedefs().insert_or_assign(k, v);
        for (const auto& [k, v] : sr->var_types)
          env.VarTypes().insert_or_assign(k, v);
        for (const auto& [k, v] : sr->var_unpacked_dims)
          env.VarUnpackedDims().insert_or_assign(k, v);
        for (const auto& [k, v] : sr->enums)
          env.Enums().insert_or_assign(k, v);
        for (const auto& [k, v] : sr->functions)
          env.Functions().insert_or_assign(k, v);
        for (const std::string& reexp_pkg : sr->imported_pkgs)
          env.ImportedPkgs().push_back(reexp_pkg);
        for (const auto& [k, v] : sr->imported_sym_pkgs)
          env.ImportedSymPkgs().insert_or_assign(k, v);
        for (const auto& [k, v] : sr->scoped_const_aliases) {
          auto& dst = env.ScopedConstAliases();
          const auto existing = dst.find(k);
          if (existing == dst.end() || existing->second.is_wildcard) {
            dst.insert_or_assign(k, detail::ScopedConstAlias{v.target_key, /*is_wildcard=*/true});
          }
        }
      }
      env.ImportedPkgs().push_back(imp.package_name);
    } else {
      env.ImportedSymPkgs().insert_or_assign(imp.symbol_name, imp.package_name);
      if (!src.params.empty()) {
        if (const auto pit = src.params.find(imp.symbol_name); pit != src.params.end())
          env.params.insert_or_assign(pit->first, pit->second);
      }
      if (sr != nullptr) {
        if (!sr->scoped_const_aliases.empty()) {
          if (const auto ait = sr->scoped_const_aliases.find(imp.symbol_name);
              ait != sr->scoped_const_aliases.end()) {
            env.ScopedConstAliases().insert_or_assign(
                ait->first,
                detail::ScopedConstAlias{ait->second.target_key, /*is_wildcard=*/false});
          }
        }
        if (!sr->array_params.empty()) {
          if (const auto ait = sr->array_params.find(imp.symbol_name);
              ait != sr->array_params.end())
            env.ArrayParams().insert_or_assign(ait->first, ait->second);
        }
        if (!sr->aggregate_params.empty()) {
          if (const auto agit = sr->aggregate_params.find(imp.symbol_name);
              agit != sr->aggregate_params.end())
            env.AggregateParams().insert_or_assign(agit->first, agit->second);
        }
        if (!sr->param_types.empty()) {
          if (const auto ptit = sr->param_types.find(imp.symbol_name);
              ptit != sr->param_types.end())
            env.ParamTypes().insert_or_assign(ptit->first, ptit->second);
        }
        if (!sr->typedefs.empty()) {
          if (const auto tit = sr->typedefs.find(imp.symbol_name); tit != sr->typedefs.end())
            env.Typedefs().insert_or_assign(tit->first, tit->second);
        }
        if (!sr->var_types.empty()) {
          if (const auto vit = sr->var_types.find(imp.symbol_name); vit != sr->var_types.end())
            env.VarTypes().insert_or_assign(vit->first, vit->second);
        }
        if (!sr->var_unpacked_dims.empty()) {
          if (const auto vuit = sr->var_unpacked_dims.find(imp.symbol_name);
              vuit != sr->var_unpacked_dims.end())
            env.VarUnpackedDims().insert_or_assign(vuit->first, vuit->second);
        }
        if (!sr->enums.empty()) {
          if (const auto eit = sr->enums.find(imp.symbol_name); eit != sr->enums.end())
            env.Enums().insert_or_assign(eit->first, eit->second);
        }
        if (!sr->functions.empty()) {
          if (const auto fit = sr->functions.find(imp.symbol_name); fit != sr->functions.end())
            env.Functions().insert_or_assign(fit->first, fit->second);
        }
      }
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

  [[nodiscard]] const ModuleDecl* LookupLiveChildModule(
      std::string_view module_name, std::string_view library_name) const noexcept {
    if (!library_name.empty()) {
      std::string lib_key;
      lib_key.reserve(library_name.size() + 1u + module_name.size());
      lib_key.append(library_name);
      lib_key.push_back('\0');
      lib_key.append(module_name);
      if (const auto lit = modules_by_lib_.find(lib_key);
          lit != modules_by_lib_.end() && lit->second != nullptr) {
        return lit->second;
      }
    }
    if (const auto mit = modules_.find(std::string(module_name));
        mit != modules_.end() && mit->second != nullptr) {
      return mit->second;
    }
    return nullptr;
  }

  [[nodiscard]] std::shared_ptr<const CanonicalInstanceBody> TryRebindMemoryBodyHit(
      const CachedPartitionEntry& mem_entry, const ModuleDecl& mod) const {
    if (mem_entry.canonical_body != nullptr && mem_entry.canonical_body->decl == &mod) {
      const auto& specs = mem_entry.canonical_body->child_specs;
      bool all_child_mods_live = true;
      for (size_t i = 0; i < specs.size(); ++i) {
        const CanonicalChildSpec& spec = specs[i];
        if (spec.inst_ast == nullptr || spec.child_mod == nullptr) {
          all_child_mods_live = false;
          break;
        }
        const ModuleDecl* live_mod = nullptr;
        if (mem_entry.persisted != nullptr && !mem_entry.persisted->body_ordinals.empty() &&
            i < mem_entry.persisted->body_ordinals[0].child_module_names.size() &&
            i < mem_entry.persisted->body_ordinals[0].child_library_names.size()) {
          live_mod =
              LookupLiveChildModule(mem_entry.persisted->body_ordinals[0].child_module_names[i],
                                    mem_entry.persisted->body_ordinals[0].child_library_names[i]);
        } else {
          live_mod = LookupLiveChildModule(spec.inst_ast->module_type, {});
        }
        if (live_mod != spec.child_mod) {
          all_child_mods_live = false;
          break;
        }
      }
      if (all_child_mods_live) {
        return mem_entry.canonical_body;
      }
    }

    if (mem_entry.persisted != nullptr && !mem_entry.persisted->bodies.empty() &&
        !mem_entry.persisted->body_ordinals.empty()) {
      auto mat_res =
          MaterializePersistedSemaPartition(*mem_entry.persisted, nullptr, opts_.sources);
      if (mat_res.has_value() && !mat_res->bodies.empty() &&
          RebindPartitionAstPointers(*mat_res->bodies[0], mod,
                                     mem_entry.persisted->body_ordinals[0], &modules_,
                                     &modules_by_lib_)) {
        return mat_res->bodies[0];
      }
      return nullptr;
    }

    if (mem_entry.canonical_body != nullptr && mem_entry.canonical_body->decl == &mod) {
      auto cloned = std::make_shared<CanonicalInstanceBody>(*mem_entry.canonical_body);
      for (CanonicalChildSpec& spec : cloned->child_specs) {
        if (spec.inst_ast == nullptr) {
          return nullptr;
        }
        const ModuleDecl* live_mod = LookupLiveChildModule(spec.inst_ast->module_type, {});
        if (live_mod == nullptr) {
          return nullptr;
        }
        spec.child_mod = live_mod;
      }
      return cloned;
    }
    return nullptr;
  }

  Result<ElaboratedInstance> ElaborateModule(
      const ModuleDecl& mod, std::string inst_name, std::string full_path,
      const std::unordered_map<std::string, ConstValue>& overrides, const ModuleInstDecl* inst_ast,
      uint32_t depth,
      const std::unordered_map<std::string, std::vector<ConstValue>>* array_overrides = nullptr,
      const std::unordered_map<std::string, ResolvedType>* type_overrides = nullptr,
      const std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>>*
          aggregate_overrides = nullptr,
      uint64_t boundary_interface_hash = 0, bool* out_subtree_had_diags = nullptr,
      bool* out_subtree_has_defparams = nullptr) {
    if (depth > opts_.max_hierarchy_depth) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      sv::Format("module hierarchy depth limit ({}) exceeded at '{}'",
                                 opts_.max_hierarchy_depth, full_path),
                      mod.loc));
    }

    const std::string mod_lib = mod.library_name.empty() ? "work" : mod.library_name;
    ISemaPartitionStore* active_store =
        (opts_.backing_store != nullptr)
            ? opts_.backing_store
            : ((opts_.partition_cache != nullptr) ? opts_.partition_cache->BackingStore()
                                                  : nullptr);
    const bool use_partition_cache =
        ((opts_.partition_cache != nullptr || active_store != nullptr) &&
         active_config_ == nullptr);
    detail::PartitionDigests digests{};
    std::shared_ptr<const CanonicalInstanceBody> reused_body;
    bool body_used_hier_lookup = false;

    if (use_partition_cache) {
      const detail::PartitionFingerprintContext fp_ctx{
          .unit = unit_,
          .modules = modules_,
          .modules_by_lib = modules_by_lib_,
          .packages = packages_,
          .defparams_by_inst = defparams_by_inst_,
          .liblist_stack = liblist_stack_,
          .active_config = active_config_,
          .mod = mod,
          .full_path = full_path,
          .overrides = overrides,
          .type_overrides = type_overrides,
          .array_overrides = array_overrides,
          .aggregate_overrides = aggregate_overrides,
          .boundary_interface_hash = boundary_interface_hash,
          .external_module_bmi_hashes = opts_.external_module_bmi_hashes,
          .external_package_bmi_hashes = opts_.external_package_bmi_hashes,
      };
      digests = detail::ComputePartitionDigests(fp_ctx);

      const CachedPartitionEntry* mem_entry = nullptr;
      if (opts_.partition_cache != nullptr) {
        mem_entry = opts_.partition_cache->Find(full_path);
        if (mem_entry == nullptr) {
          mem_entry = opts_.partition_cache->FindByKey(digests.partition_key);
        }
      }

      const bool allow_thin_subtree_bypass =
          opts_.thin_elab && digests.has_external_children && !digests.has_local_children;

      // Level 1 & Level 2 lookup in memory cache.
      if (mem_entry != nullptr && mem_entry->full_path == full_path &&
          mem_entry->module_name == mod.name && mem_entry->library_name == mod_lib) {
        const bool subtree_match =
            (mem_entry->subtree != nullptr) && !mem_entry->has_defparams &&
            (mem_entry->subtree_hash == digests.subtree_hash ||
             (allow_thin_subtree_bypass && mem_entry->partition_key == digests.partition_key));
        if (subtree_match) {
          if ((mem_entry->subtree->decl != nullptr && mem_entry->ast_owner != nullptr) ||
              mem_entry->subtree->decl == &mod) {
            ++partition_hits_;
            opts_.partition_cache->RecordSubtreeHit();
            if (mem_entry->ast_owner != nullptr &&
                retained_ast_owner_ptrs_.insert(mem_entry->ast_owner.get()).second) {
              retained_ast_owners_.push_back(mem_entry->ast_owner);
            }
            ElaboratedInstance reused = *mem_entry->subtree;
            reused.inst_name = std::move(inst_name);
            reused.full_path = std::move(full_path);
            reused.inst_ast = inst_ast;
            reused.port_bindings.clear();
            return reused;
          }
          if (mem_entry->persisted != nullptr) {
            auto mat_res =
                MaterializePersistedSemaPartition(*mem_entry->persisted, nullptr, opts_.sources);
            if (mat_res.has_value() && mat_res->root_instance.has_value() &&
                ((opts_.thin_elab && !SubtreeHasActiveBinds(*mat_res->root_instance)) ||
                 RebindSubtreeAstPointers(*mat_res, *mem_entry->persisted, mod, inst_ast, modules_,
                                          modules_by_lib_))) {
              ++partition_hits_;
              opts_.partition_cache->RecordSubtreeHit();
              ElaboratedInstance reused = std::move(*mat_res->root_instance);
              reused.inst_name = std::move(inst_name);
              reused.full_path = std::move(full_path);
              reused.inst_ast = inst_ast;
              reused.port_bindings.clear();
              return reused;
            }
          } else if (opts_.thin_elab && mem_entry->subtree->decl == nullptr &&
                     !SubtreeHasActiveBinds(*mem_entry->subtree)) {
            ++partition_hits_;
            opts_.partition_cache->RecordSubtreeHit();
            ElaboratedInstance reused = *mem_entry->subtree;
            reused.inst_name = std::move(inst_name);
            reused.full_path = std::move(full_path);
            reused.inst_ast = inst_ast;
            reused.port_bindings.clear();
            return reused;
          }
        } else if (mem_entry->partition_key == digests.partition_key &&
                   !mem_entry->used_hier_lookup && !mem_entry->has_defparams) {
          if (auto rebound = TryRebindMemoryBodyHit(*mem_entry, mod); rebound != nullptr) {
            reused_body = std::move(rebound);
            ++partition_body_hits_;
            opts_.partition_cache->RecordBodyHit();
          }
        }
      }

      // Level 1 & Level 2 lookup in persistent backing store (`ISemaPartitionStore`) on memory
      // miss.
      if (reused_body == nullptr && active_store != nullptr) {
        if (std::optional<PersistedSemaPartition> loaded =
                active_store->Load(digests.partition_key);
            loaded.has_value() && loaded->version == kSemaPartitionFormatVersion &&
            loaded->compiler_abi_tag == kDefaultSemaPartitionAbiTag &&
            (loaded->flags & kSemaPartitionFlagThinElab) == 0u && loaded->module_name == mod.name &&
            loaded->library_name == mod_lib && loaded->full_path == full_path &&
            loaded->partition_key == digests.partition_key) {
          const bool disk_subtree_ok =
              ((loaded->flags & kSemaPartitionFlagHasSubtree) != 0u &&
               (loaded->flags & kSemaPartitionFlagHasDefparams) == 0u &&
               !loaded->instance_nodes.empty()) &&
              (loaded->subtree_hash == digests.subtree_hash || allow_thin_subtree_bypass);
          if (disk_subtree_ok) {
            auto mat_res = MaterializePersistedSemaPartition(*loaded, nullptr, opts_.sources);
            const bool can_skip_rebind = mat_res.has_value() &&
                                         mat_res->root_instance.has_value() && opts_.thin_elab &&
                                         !SubtreeHasActiveBinds(*mat_res->root_instance);
            const bool ast_rebound = mat_res.has_value() && mat_res->root_instance.has_value() &&
                                     !can_skip_rebind &&
                                     RebindSubtreeAstPointers(*mat_res, *loaded, mod, inst_ast,
                                                              modules_, modules_by_lib_);
            if (can_skip_rebind || ast_rebound) {
              ++partition_hits_;
              ++partition_disk_hits_;
              ElaboratedInstance reused = std::move(*mat_res->root_instance);
              reused.inst_name = std::move(inst_name);
              reused.full_path = std::move(full_path);
              reused.inst_ast = inst_ast;
              reused.port_bindings.clear();
              if (opts_.partition_cache != nullptr) {
                opts_.partition_cache->RecordSubtreeHit();
                opts_.partition_cache->RecordDiskHit();
                ElaboratedInstance snap = reused;
                snap.inst_ast = nullptr;
                snap.port_bindings.clear();
                opts_.partition_cache->Store(CachedPartitionEntry{
                    .full_path = reused.full_path,
                    .module_name = reused.module_name,
                    .library_name = mod_lib,
                    .partition_fingerprint = loaded->subtree_hash.lo,
                    .partition_key = digests.partition_key,
                    .own_body_hash = digests.own_body_hash,
                    .param_env_hash = digests.param_env_hash,
                    .dep_interface_hash = digests.dep_interface_hash,
                    .subtree_hash = loaded->subtree_hash,
                    .used_hier_lookup = (loaded->flags & kSemaPartitionFlagUsedHierLookup) != 0u,
                    .has_defparams = (loaded->flags & kSemaPartitionFlagHasDefparams) != 0u,
                    .canonical_body = !mat_res->bodies.empty() ? mat_res->bodies[0] : nullptr,
                    .subtree = std::make_shared<const ElaboratedInstance>(std::move(snap)),
                    .persisted = std::make_shared<const PersistedSemaPartition>(std::move(*loaded)),
                    .ast_owner = ast_rebound ? opts_.ast_owner : std::shared_ptr<const void>{},
                });
              }
              return reused;
            }
          } else if ((loaded->flags & kSemaPartitionFlagUsedHierLookup) == 0u &&
                     (loaded->flags & kSemaPartitionFlagHasDefparams) == 0u &&
                     !loaded->bodies.empty() && !loaded->body_ordinals.empty()) {
            auto mat_res = MaterializePersistedSemaPartition(*loaded, nullptr, opts_.sources);
            if (mat_res.has_value() && !mat_res->bodies.empty() &&
                RebindPartitionAstPointers(*mat_res->bodies[0], mod, loaded->body_ordinals[0],
                                           &modules_, &modules_by_lib_)) {
              reused_body = mat_res->bodies[0];
              ++partition_body_hits_;
              ++partition_disk_hits_;
              if (opts_.partition_cache != nullptr) {
                opts_.partition_cache->RecordBodyHit();
                opts_.partition_cache->RecordDiskHit();
              }
            }
          }
        }
      }

      if (reused_body == nullptr) {
        const bool was_invalidation = (mem_entry != nullptr);
        ++partition_misses_;
        if (was_invalidation) {
          ++partition_invalidations_;
        }
        if (opts_.partition_cache != nullptr) {
          opts_.partition_cache->RecordMiss(was_invalidation);
        }
      }
    }

    const size_t elab_diags_before =
        (opts_.diagnostics != nullptr) ? opts_.diagnostics->Diagnostics().size() : 0u;
    std::shared_ptr<const CanonicalInstanceBody> body = std::move(reused_body);
    if (body == nullptr) {
      BodyCacheKey cache_key = BodyCacheKey::Make(&mod, unit_.timescale, overrides, type_overrides,
                                                  array_overrides, aggregate_overrides);
      body = body_cache_.Lookup(cache_key);
      if (body == nullptr) {
        const size_t body_diags_before =
            (opts_.diagnostics != nullptr) ? opts_.diagnostics->Diagnostics().size() : 0u;
        const size_t errs_before =
            (opts_.diagnostics != nullptr) ? opts_.diagnostics->ErrorCount() : 0u;
        const bool inserted_visit = hier_visiting_insts_.insert(full_path).second;
        struct InstVisitGuard {
          std::unordered_set<std::string>& set;
          std::string key;
          bool active;
          ~InstVisitGuard() {
            if (active) {
              set.erase(key);
            }
          }
        } visit_guard{.set = hier_visiting_insts_, .key = full_path, .active = inserted_visit};
        SV_ASSIGN_OR_RETURN(
            CanonicalInstanceBody elaborated_body,
            ElaborateCanonicalBody(mod, full_path, overrides, array_overrides, type_overrides,
                                   aggregate_overrides, &body_used_hier_lookup));
        body = std::make_shared<const CanonicalInstanceBody>(std::move(elaborated_body));
        if (opts_.diagnostics != nullptr &&
            opts_.diagnostics->Diagnostics().size() != body_diags_before) {
          bodies_with_diags_.insert(body.get());
        }
        if (!body_used_hier_lookup &&
            (opts_.diagnostics == nullptr || opts_.diagnostics->ErrorCount() == errs_before)) {
          body_cache_.Insert(std::move(cache_key), body);
        }
      }
    }
    bool subtree_had_diags = bodies_with_diags_.contains(body.get());
    bool subtree_has_defparams = !body->defparams.empty();

    ElaboratedInstance out = detail::MaterializeInstanceFromBody(body, std::move(inst_name),
                                                                 std::move(full_path), inst_ast);

    // Register any IEEE 1800-2023 §23.10.1 `defparam` overrides declared in this instance before
    // elaborating its children so child parameter resolution observes them.
    for (const CanonicalDefparam& dp : body->defparams) {
      RegisterDefparam(dp, out.full_path, body->child_specs);
    }

    active_inst_stack_.push_back(ActiveInstFrame{
        .full_path = out.full_path,
        .mod = &mod,
        .body = body,
        .children = &out.children,
    });
    struct ActiveInstGuard {
      std::vector<ActiveInstFrame>& stack;
      ~ActiveInstGuard() { stack.pop_back(); }
    } inst_stack_guard{active_inst_stack_};

    ParentPortBindingIndex parent_binding_index;
    for (const CanonicalChildSpec& spec : body->child_specs) {
      const std::string cpath = out.full_path + "." + spec.inst_name;
      const std::string orig_mod_name =
          (spec.inst_ast != nullptr && !spec.inst_ast->module_type.empty())
              ? spec.inst_ast->module_type
              : (spec.child_mod != nullptr ? spec.child_mod->name : std::string{});
      std::optional<std::vector<std::string>> child_liblist;
      auto eff_mod_res =
          ResolveConfigChildModule(cpath, orig_mod_name, spec.child_mod, &child_liblist);
      if (!eff_mod_res.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(eff_mod_res).error());
        }
        RecordElabError(DiagnosticCode::kElabConfigBinding, eff_mod_res.error());
        continue;
      }
      const ModuleDecl* effective_child_mod = *eff_mod_res;

      const std::unordered_map<std::string, ConstValue>* child_ov_ptr = &spec.overrides;
      std::unordered_map<std::string, ConstValue> merged_overrides;
      if (const auto dpit = defparams_by_inst_.find(cpath);
          dpit != defparams_by_inst_.end() && !dpit->second.empty()) {
        merged_overrides = spec.overrides;
        for (const auto& [pname, pval] : dpit->second) {
          // IEEE 1800-2023 §23.10.4: `defparam` takes precedence over `#(...)` assignments.
          merged_overrides.insert_or_assign(pname, pval);
        }
        child_ov_ptr = &merged_overrides;
      }

      if (child_liblist.has_value()) {
        liblist_stack_.push_back(*child_liblist);
      }
      const uint64_t child_boundary_hash =
          use_partition_cache
              ? detail::ComputeInterfaceBoundaryHash(spec.inst_ast, body->child_specs, modules_,
                                                     out.Ports(), out.Signals())
              : 0ULL;
      bool child_had_diags = false;
      bool child_has_defparams = false;
      auto child = ElaborateModule(*effective_child_mod, spec.inst_name, cpath, *child_ov_ptr,
                                   spec.inst_ast, depth + 1, &spec.array_overrides,
                                   &spec.type_overrides, &spec.aggregate_overrides,
                                   child_boundary_hash, &child_had_diags, &child_has_defparams);
      if (child_had_diags) {
        subtree_had_diags = true;
      }
      if (child_has_defparams) {
        subtree_has_defparams = true;
      }
      if (child_liblist.has_value()) {
        liblist_stack_.pop_back();
      }
      if (!child.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(child).error());
        }
        RecordElabError(DiagnosticCode::kElabGeneral, child.error());
        continue;
      }
      child->gen_ctx = spec.gen_ctx;
      child->array_elem_index = spec.array_elem_index;
      child->array_total_elems = spec.array_total_elems;
      if (auto pst = PopulateAndValidatePortBindings(out, *child, parent_binding_index);
          !pst.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(pst).error());
        }
        RecordElabError(DiagnosticCode::kElabGeneral, pst.error());
      }
      out.children.push_back(std::move(*child));
      parent_binding_index.RecordChild(out.children.back());
    }
    if (opts_.diagnostics != nullptr &&
        opts_.diagnostics->Diagnostics().size() != elab_diags_before) {
      subtree_had_diags = true;
    }
    if (out_subtree_had_diags != nullptr) {
      *out_subtree_had_diags = subtree_had_diags;
    }
    if (out_subtree_has_defparams != nullptr) {
      *out_subtree_has_defparams = subtree_has_defparams;
    }
    if (use_partition_cache && body->defparams.empty() && !subtree_has_defparams &&
        !subtree_had_diags) {
      ElaboratedInstance snapshot = out;
      snapshot.inst_ast = nullptr;
      snapshot.port_bindings.clear();
      std::shared_ptr<const PersistedSemaPartition> persisted;
      if (!opts_.thin_elab) {
        if (auto persisted_res = ExtractPersistedSemaPartition(
                *body, &snapshot, digests.partition_key, digests.own_body_hash,
                digests.param_env_hash, digests.dep_interface_hash, digests.subtree_hash,
                out.full_path, body_used_hier_lookup, /*thin_elab=*/false, opts_.sources);
            persisted_res.has_value()) {
          persisted = std::make_shared<const PersistedSemaPartition>(std::move(*persisted_res));
          if (active_store != nullptr) {
            if (const Status store_st = active_store->Store(digests.partition_key, *persisted);
                !store_st.has_value()) {
              // Best-effort CAS persistence: I/O failures must not abort elaboration.
            }
          }
        }
      }
      if (opts_.partition_cache != nullptr && !SubtreeHasNullDecl(out)) {
        opts_.partition_cache->Store(CachedPartitionEntry{
            .full_path = out.full_path,
            .module_name = out.module_name,
            .library_name = mod_lib,
            .partition_fingerprint = digests.subtree_hash.lo,
            .partition_key = digests.partition_key,
            .own_body_hash = digests.own_body_hash,
            .param_env_hash = digests.param_env_hash,
            .dep_interface_hash = digests.dep_interface_hash,
            .subtree_hash = digests.subtree_hash,
            .used_hier_lookup = body_used_hier_lookup,
            .has_defparams = subtree_has_defparams,
            .canonical_body = body,
            .subtree = std::make_shared<const ElaboratedInstance>(std::move(snapshot)),
            .persisted = std::move(persisted),
            .ast_owner = opts_.ast_owner,
        });
      }
    }
    return out;
  }

  Result<CanonicalInstanceBody> ElaborateCanonicalBody(
      const ModuleDecl& mod, std::string_view full_path,
      const std::unordered_map<std::string, ConstValue>& overrides,
      const std::unordered_map<std::string, std::vector<ConstValue>>* array_overrides,
      const std::unordered_map<std::string, ResolvedType>* type_overrides,
      const std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>>*
          aggregate_overrides,
      bool* out_used_hier_type_lookup = nullptr) {
    const bool has_iso_unit =
        (mod.compilation_unit_id != 0 && mod.compilation_unit_id <= isolated_unit_scopes_.size());
    const ScopeEnv& base_unit_scope =
        has_iso_unit ? isolated_unit_scopes_[mod.compilation_unit_id - 1u] : unit_scope_;
    ScopeEnv env;
    env.parent = &base_unit_scope;
    env.timescale = mod.timescale.value_or(EffectiveUnitTimescale());
    CanonicalInstanceBody out;
    const detail::ResolveHierTypeFn hier_type_fn =
        [this](std::string_view hier_path) -> std::optional<detail::InferredExprTypeElab> {
      return ResolveHierarchicalType(hier_path);
    };
    env.resolve_hier_type = &hier_type_fn;
    ActiveBodyFrame body_frame{
        .full_path = std::string(full_path),
        .mod = &mod,
        .env = &env,
        .out = &out,
        .used_hier_type_lookup = false,
    };
    active_body_stack_.push_back(&body_frame);
    struct ActiveBodyGuard {
      std::vector<ActiveBodyFrame*>& stack;
      bool& used_flag;
      bool* out_flag;
      ~ActiveBodyGuard() {
        if (out_flag != nullptr) {
          *out_flag = used_flag;
        }
        stack.pop_back();
      }
    } body_guard{active_body_stack_, body_frame.used_hier_type_lookup, out_used_hier_type_lookup};
    out.module_name = mod.name;
    out.library_name = mod.library_name.empty() ? "work" : mod.library_name;
    out.is_cell = mod.is_cell;
    out.is_interface = mod.is_interface;
    out.timescale = mod.timescale;
    out.decl = &mod;
    out.loc = mod.loc;
    out.unit_scope =
        has_iso_unit ? isolated_unit_tables_[mod.compilation_unit_id - 1u] : unit_scope_tables_;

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
        env.Functions().insert_or_assign(sub->name, sub);
      }
    }

    // 2. Bind header parameter ports (override takes precedence over default).
    for (const ParamDecl& p : mod.params) {
      if (p.is_type_param) {
        if (type_overrides != nullptr) {
          if (const auto tit = type_overrides->find(p.name); tit != type_overrides->end()) {
            if (auto vst = ValidateTypeParamRestriction(p, tit->second, p.loc); !vst.has_value()) {
              if (!Recovering()) {
                return std::unexpected(std::move(vst).error());
              }
              RecordElabError(DiagnosticCode::kElabGeneral, vst.error());
            }
            MaybeRecordScopedConstAliasForType(p.name, tit->second, env);
            env.Typedefs().insert_or_assign(p.name, tit->second);
            continue;
          }
        }
        SV_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(p.type, env));
        if (p.has_default_type) {
          if (auto vst = ValidateTypeParamRestriction(p, rt, p.loc); !vst.has_value()) {
            if (!Recovering()) {
              return std::unexpected(std::move(vst).error());
            }
            RecordElabError(DiagnosticCode::kElabGeneral, vst.error());
          }
        }
        MaybeRecordScopedConstAliasForTypedef(p.name, p.type, rt, env, env);
        env.Typedefs().insert_or_assign(p.name, std::move(rt));
        continue;
      }
      if (aggregate_overrides != nullptr) {
        if (const auto agit = aggregate_overrides->find(p.name);
            agit != aggregate_overrides->end() && agit->second != nullptr) {
          if (auto ert = ResolveType(p.type, env); ert.has_value()) {
            ert->unpacked_dims.clear();
            env.ParamTypes().insert_or_assign(p.name, std::move(*ert));
          }
          env.AggregateParams().insert_or_assign(p.name, *agit->second);
          if (array_overrides != nullptr) {
            if (const auto aoit = array_overrides->find(p.name); aoit != array_overrides->end()) {
              env.ArrayParams().insert_or_assign(p.name, aoit->second);
            }
          }
          continue;
        }
      }
      if (array_overrides != nullptr) {
        if (const auto aoit = array_overrides->find(p.name); aoit != array_overrides->end()) {
          if (auto ert = ResolveType(p.type, env); ert.has_value()) {
            ert->unpacked_dims.clear();
            env.ParamTypes().insert_or_assign(p.name, std::move(*ert));
          }
          env.ArrayParams().insert_or_assign(p.name, aoit->second);
          continue;
        }
      }
      if (!p.is_localparam) {
        if (const auto oit = overrides.find(p.name); oit != overrides.end()) {
          env.params.insert_or_assign(p.name, CastParamOverrideToDeclaredType(p, oit->second, env));
          continue;
        }
      }
      if (p.default_value != nullptr) {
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
      } else {
        env.params.insert_or_assign(p.name, Logic4::Zero(32, true));
      }
    }

    // 2b & 3. Resolve ports.
    // IEEE 1800-2023 §23.2.2.2: ANSI port headers must NEVER observe body `localparam`/`typedef`/
    // `enum` declarations (which would otherwise shadow `$unit` or package symbols).
    // For non-ANSI modules (`mod.has_non_ansi_ports`), run a single source-order pass over
    // `mod.items` so `ParamDecl`, `TypedefDecl`, and `NonAnsiPortRef` resolve in declaration order
    // while `out.ports` preserves the header port-list order.
    const bool allow_body_overrides = !mod.has_param_port_list;
    std::vector<bool> port_resolved(mod.ports.size(), false);
    std::vector<std::optional<ElaboratedSignal>> resolved_ports(mod.ports.size());
    std::unordered_set<const ModuleItem*> prebound_items;

    auto resolve_port = [&](size_t pidx) -> Status {
      if (pidx >= mod.ports.size() || port_resolved[pidx]) {
        return OkStatus();
      }
      const PortDecl& port = mod.ports[pidx];
      std::vector<std::pair<std::string, Logic4>> inline_enums;
      auto rt = ResolveType(port.type, env, &inline_enums);
      if (!rt.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(rt).error());
        }
        RecordElabError(DiagnosticCode::kElabGeneral, rt.error());
        port_resolved[pidx] = true;
        return OkStatus();
      }
      if (port.type.kind == BaseTypeKind::kEnum) {
        for (const auto& [ename, eval] : inline_enums) {
          env.Enums().insert_or_assign(ename, eval);
        }
      }
      std::vector<ResolvedUnpackedDim> udims;
      if (auto ust = ResolveUnpackedDims(port.unpacked_dims, env, udims); !ust.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(ust).error());
        }
        RecordElabError(DiagnosticCode::kElabConstExpr, ust.error());
      }
      if (!rt->unpacked_dims.empty()) {
        udims.insert(udims.end(), rt->unpacked_dims.begin(), rt->unpacked_dims.end());
        rt->unpacked_dims.clear();
        RestoreStrippedUnpackedElemGuid(*rt);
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
      env.VarTypes().insert_or_assign(port.name, *rt);
      if (!udims.empty()) {
        env.VarUnpackedDims().insert_or_assign(port.name, udims);
      } else if (auto* r = env.MutableRareOrNull(); r != nullptr && !r->var_unpacked_dims.empty()) {
        r->var_unpacked_dims.erase(port.name);
      }
      AssignInlineNominalTypeGuid(port.type, *rt, mod.name + "::" + port.name);
      resolved_ports[pidx] = ElaboratedSignal{
          .name = port.name,
          .port_dir = pdir,
          .type = std::move(*rt),
          .unpacked_dims = std::move(udims),
          .init_expr = port.default_value.get(),
          .is_static = true,
          .is_untyped = port.is_untyped,
          .loc = port.loc,
      };
      port_resolved[pidx] = true;
      return OkStatus();
    };

    if (mod.has_non_ansi_ports) {
      for (const ModuleItem& item : mod.items) {
        if (const auto* pref = std::get_if<NonAnsiPortRef>(&item.node); pref != nullptr) {
          SV_RETURN_IF_ERROR(resolve_port(pref->port_index));
          continue;
        }
        if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr) {
          std::vector<std::pair<std::string, Logic4>> inline_enums;
          if (auto rt = ResolveType(td->type, env, &inline_enums); rt.has_value()) {
            if (ResolveTypedefUnpackedDims(*td, env, *rt).has_value()) {
              if (td->is_nettype) {
                rt->is_user_nettype = true;
                rt->user_nettype_name = td->name;
                rt->net_kind = NetKind::kUserDefined;
                rt->nettype_resolve_fn = td->nettype_resolve_fn;
                rt->nettype_resolve_pkg = td->nettype_resolve_pkg;
              }
              if (td->type.kind == BaseTypeKind::kEnum) {
                for (const auto& [ename, eval] : inline_enums) {
                  env.Enums().insert_or_assign(ename, eval);
                }
              }
              AssignTypedefTypeGuid(*td, *rt, mod.name + "::" + td->name);
              MaybeRecordScopedConstAliasForTypedef(td->name, td->type, *rt, env, env);
              env.Typedefs().insert_or_assign(td->name, std::move(*rt));
              prebound_items.insert(&item);
            }
          }
          continue;
        }
        const auto* bp = std::get_if<ParamDecl>(&item.node);
        if (bp == nullptr) {
          continue;
        }
        // IEEE 1800-2023 §6.20.1: when a module has a `#(...)` parameter port list (even `#()`),
        // body `parameter` declarations behave as `localparam` and must not absorb overrides.
        const bool can_override_body_param = allow_body_overrides && !bp->is_localparam;
        if (bp->is_type_param) {
          if (can_override_body_param && type_overrides != nullptr) {
            if (const auto tit = type_overrides->find(bp->name); tit != type_overrides->end()) {
              if (auto vst = ValidateTypeParamRestriction(*bp, tit->second, bp->loc);
                  !vst.has_value()) {
                if (!Recovering()) {
                  return std::unexpected(std::move(vst).error());
                }
                RecordElabError(DiagnosticCode::kElabGeneral, vst.error());
              }
              MaybeRecordScopedConstAliasForType(bp->name, tit->second, env);
              env.Typedefs().insert_or_assign(bp->name, tit->second);
              prebound_items.insert(&item);
              continue;
            }
          }
          if (auto rt = ResolveType(bp->type, env); rt.has_value()) {
            if (bp->has_default_type) {
              if (auto vst = ValidateTypeParamRestriction(*bp, *rt, bp->loc); !vst.has_value()) {
                if (!Recovering()) {
                  return std::unexpected(std::move(vst).error());
                }
                RecordElabError(DiagnosticCode::kElabGeneral, vst.error());
              }
            }
            MaybeRecordScopedConstAliasForTypedef(bp->name, bp->type, *rt, env, env);
            env.Typedefs().insert_or_assign(bp->name, std::move(*rt));
            prebound_items.insert(&item);
          }
          continue;
        }
        if (can_override_body_param && aggregate_overrides != nullptr) {
          if (const auto agit = aggregate_overrides->find(bp->name);
              agit != aggregate_overrides->end() && agit->second != nullptr) {
            if (auto ert = ResolveType(bp->type, env); ert.has_value()) {
              ert->unpacked_dims.clear();
              env.ParamTypes().insert_or_assign(bp->name, std::move(*ert));
            }
            env.AggregateParams().insert_or_assign(bp->name, *agit->second);
            if (array_overrides != nullptr) {
              if (const auto aoit = array_overrides->find(bp->name);
                  aoit != array_overrides->end()) {
                env.ArrayParams().insert_or_assign(bp->name, aoit->second);
              }
            }
            prebound_items.insert(&item);
            continue;
          }
        }
        if (can_override_body_param && array_overrides != nullptr) {
          if (const auto aoit = array_overrides->find(bp->name); aoit != array_overrides->end()) {
            if (auto ert = ResolveType(bp->type, env); ert.has_value()) {
              ert->unpacked_dims.clear();
              env.ParamTypes().insert_or_assign(bp->name, std::move(*ert));
            }
            env.ArrayParams().insert_or_assign(bp->name, aoit->second);
            prebound_items.insert(&item);
            continue;
          }
        }
        if (can_override_body_param) {
          if (const auto oit = overrides.find(bp->name); oit != overrides.end()) {
            env.params.insert_or_assign(bp->name,
                                        CastParamOverrideToDeclaredType(*bp, oit->second, env));
            prebound_items.insert(&item);
            continue;
          }
        }
        if (const auto st = detail::BindParamDeclElab(
                *bp, env, nullptr, pkg_envs_,
                [this, &env](const DataType& dt) { return ResolveType(dt, env); });
            st.has_value()) {
          prebound_items.insert(&item);
        }
      }
    }

    for (size_t i = 0; i < mod.ports.size(); ++i) {
      if (!port_resolved[i]) {
        SV_RETURN_IF_ERROR(resolve_port(i));
      }
    }
    out.ports.reserve(mod.ports.size());
    for (std::optional<ElaboratedSignal>& rp : resolved_ports) {
      if (rp.has_value()) {
        out.ports.push_back(std::move(*rp));
      }
    }

    // 4. Process module body items (including generate expansion).
    // IEEE 1800-2023 §6.20.1 / §6.20.4: body `parameter` declarations only accept overrides
    // when the module has no `#(...)` parameter port list; otherwise they act as `localparam`.
    SV_RETURN_IF_ERROR(ElaborateBodyItems(mod.items, env, out, "", nullptr, /*skip_imports=*/true,
                                          allow_body_overrides ? &overrides : nullptr,
                                          allow_body_overrides ? array_overrides : nullptr,
                                          allow_body_overrides ? type_overrides : nullptr,
                                          allow_body_overrides ? aggregate_overrides : nullptr,
                                          prebound_items.empty() ? nullptr : &prebound_items));
    SV_RETURN_IF_ERROR(ElaborateSpecifyTimingChecks(out, env));
    SV_RETURN_IF_ERROR(detail::NormalizeProgramAndCheckerBody(mod, out));

    out.params = std::move(env.params);
    if (auto* r = env.MutableRareOrNull(); r != nullptr) {
      out.array_params = std::move(r->array_params);
      if (!r->aggregate_params.empty()) {
        out.aggregate_params.reserve(r->aggregate_params.size());
        while (!r->aggregate_params.empty()) {
          auto nh = r->aggregate_params.extract(r->aggregate_params.begin());
          out.aggregate_params.emplace(
              std::move(nh.key()),
              std::make_shared<const AggregateConstValue>(std::move(nh.mapped())));
        }
      }
      out.param_types = std::move(r->param_types);
      out.typedefs = std::move(r->typedefs);
      out.enum_constants = std::move(r->enums);
    }
    return out;
  }

  Status ElaborateSpecifyTimingChecks(CanonicalInstanceBody& out, const ScopeEnv& env) {
    if (out.specify_blocks.empty()) {
      return OkStatus();
    }

    auto find_signal = [&](std::string_view name) -> const ElaboratedSignal* {
      for (const ElaboratedSignal& s : out.signals) {
        if (s.name == name) {
          return &s;
        }
      }
      for (const ElaboratedSignal& p : out.ports) {
        if (p.name == name) {
          return &p;
        }
      }
      return nullptr;
    };

    auto eval_limit_double = [&](const Expr* expr) -> std::optional<double> {
      if (expr == nullptr) {
        return std::nullopt;
      }
      auto cv = EvalConst(*expr, env);
      if (!cv.has_value()) {
        return std::nullopt;
      }
      if (const auto* d = std::get_if<double>(&*cv); d != nullptr) {
        return *d;
      }
      if (const auto* lv = std::get_if<Logic4>(&*cv); lv != nullptr) {
        if (lv->IsSigned()) {
          if (auto u = lv->Resize(64, true).ToU64(); u.has_value()) {
            return static_cast<double>(static_cast<int64_t>(*u));
          }
        }
        if (auto u = lv->ToU64(); u.has_value()) {
          return static_cast<double>(*u);
        }
      }
      return std::nullopt;
    };

    auto report_or_fail = [&](DiagnosticCode code, std::string msg, SourceLoc loc) -> Status {
      if (!Recovering()) {
        return std::unexpected(Error::Make(DiagnosticCodeToErrorCode(code), std::move(msg), loc));
      }
      RecordElabError(code, Error::Make(DiagnosticCodeToErrorCode(code), std::move(msg), loc));
      return OkStatus();
    };

    for (const SpecifyBlockDecl* blk : out.specify_blocks) {
      for (const TimingCheckDecl& tc : blk->timing_checks) {
        ElaboratedTimingCheck etc;
        etc.kind = tc.kind;
        etc.reference_signal = tc.reference_event.signal;
        if (tc.data_event.has_value()) {
          etc.data_signal = tc.data_event->signal;
        }
        etc.limit1 = eval_limit_double(tc.limit1.get());
        etc.limit2 = eval_limit_double(tc.limit2.get());
        etc.has_negative_limit = (etc.limit1.has_value() && *etc.limit1 < 0.0) ||
                                 (etc.limit2.has_value() && *etc.limit2 < 0.0);
        etc.notifier = tc.notifier;
        etc.timestamp_condition = tc.timestamp_condition;
        etc.timecheck_condition = tc.timecheck_condition;
        etc.delayed_reference = tc.delayed_reference;
        etc.delayed_data = tc.delayed_data;
        etc.has_delayed_signals = !tc.delayed_reference.empty() || !tc.delayed_data.empty();
        etc.loc = tc.loc;

        // IEEE 1800-2023 §31.4: validate optional notifier resolves to a 1-bit reg/var in module
        // scope.
        if (!tc.notifier.empty()) {
          const ElaboratedSignal* nsig = find_signal(tc.notifier);
          if (nsig == nullptr) {
            SV_RETURN_IF_ERROR(
                report_or_fail(DiagnosticCode::kElabUnknownIdent,
                               sv::Format("timing check notifier '{}' is not declared in module "
                                          "'{}' (IEEE 1800-2023 §31.4)",
                                          tc.notifier, out.module_name),
                               tc.notifier_loc.IsKnown() ? tc.notifier_loc : tc.loc));
          } else if (nsig->type.net_kind != syntax::NetKind::kNone) {
            SV_RETURN_IF_ERROR(report_or_fail(
                DiagnosticCode::kElabGeneral,
                sv::Format("timing check notifier '{}' in module '{}' must be a 1-bit variable "
                           "(reg/logic), not a net (IEEE 1800-2023 §31.4)",
                           tc.notifier, out.module_name),
                tc.notifier_loc.IsKnown() ? tc.notifier_loc : tc.loc));
          } else if (nsig->type.width != 1u || !nsig->unpacked_dims.empty()) {
            SV_RETURN_IF_ERROR(report_or_fail(
                DiagnosticCode::kElabGeneral,
                sv::Format("timing check notifier '{}' in module '{}' must be a scalar 1-bit "
                           "variable, got width {} (IEEE 1800-2023 §31.4)",
                           tc.notifier, out.module_name, nsig->type.width),
                tc.notifier_loc.IsKnown() ? tc.notifier_loc : tc.loc));
          } else {
            etc.notifier_valid = true;
          }
        }

        // IEEE 1800-2023 §31.9: negative timing check limits are only permitted on `$setuphold`
        // and `$recrem` and require `limit1 + limit2 > 0`.
        if (etc.has_negative_limit) {
          const bool supports_neg =
              (tc.kind == TimingCheckKind::kSetuphold || tc.kind == TimingCheckKind::kRecrem);
          if (!supports_neg) {
            SV_RETURN_IF_ERROR(report_or_fail(
                DiagnosticCode::kElabGeneral,
                sv::Format("negative timing check limit in module '{}' is only supported on "
                           "$setuphold and $recrem (IEEE 1800-2023 §31.9)",
                           out.module_name),
                tc.loc));
          } else if (etc.limit1.has_value() && etc.limit2.has_value() &&
                     (*etc.limit1 + *etc.limit2) <= 0.0) {
            SV_RETURN_IF_ERROR(report_or_fail(
                DiagnosticCode::kElabGeneral,
                sv::Format("negative timing check window in module '{}' requires limit1 + limit2 > "
                           "0, got {} + {} <= 0 (IEEE 1800-2023 §31.9)",
                           out.module_name, *etc.limit1, *etc.limit2),
                tc.loc));
          }
        }

        // Validate explicitly declared delayed_reference / delayed_data signals if present in
        // scope.
        auto check_delayed = [&](std::string_view dname, SourceLoc dloc,
                                 std::string_view role) -> Status {
          if (dname.empty()) {
            return OkStatus();
          }
          // Strip optional constant bit-select `[idx]` for declaration lookup.
          const size_t br = dname.find('[');
          const std::string_view base =
              (br == std::string_view::npos) ? dname : dname.substr(0, br);
          if (const ElaboratedSignal* dsig = find_signal(base); dsig != nullptr) {
            if (role == "delayed_reference" && br == std::string_view::npos &&
                dsig->type.width != 1u && dsig->unpacked_dims.empty()) {
              return report_or_fail(
                  DiagnosticCode::kElabGeneral,
                  sv::Format("{} '{}' in module '{}' must be a 1-bit internal delayed signal "
                             "(IEEE 1800-2023 §31.9)",
                             role, dname, out.module_name),
                  dloc.IsKnown() ? dloc : tc.loc);
            }
          }
          return OkStatus();
        };
        SV_RETURN_IF_ERROR(
            check_delayed(tc.delayed_reference, tc.delayed_reference_loc, "delayed_reference"));
        SV_RETURN_IF_ERROR(check_delayed(tc.delayed_data, tc.delayed_data_loc, "delayed_data"));

        out.timing_checks.push_back(std::move(etc));
      }
    }
    return OkStatus();
  }

  Status ElaborateBodyItems(
      const std::vector<ModuleItem>& items, ScopeEnv& env, CanonicalInstanceBody& out,
      const std::string& gen_prefix, const std::shared_ptr<GenerateContext>& gen_ctx,
      bool skip_imports = false,
      const std::unordered_map<std::string, ConstValue>* body_overrides = nullptr,
      const std::unordered_map<std::string, std::vector<ConstValue>>* body_array_overrides =
          nullptr,
      const std::unordered_map<std::string, ResolvedType>* body_type_overrides = nullptr,
      const std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>>*
          body_aggregate_overrides = nullptr,
      const std::unordered_set<const ModuleItem*>* skip_items = nullptr) {
    std::vector<const SubprogramDecl*> local_gen_funcs;
    if (gen_ctx != nullptr) {
      for (const ModuleItem& item : items) {
        if (skip_items != nullptr && skip_items->contains(&item)) {
          continue;
        }
        if (const auto* sub = std::get_if<SubprogramDecl>(&item.node);
            sub != nullptr && !sub->is_task) {
          env.Functions().insert_or_assign(sub->name, sub);
          local_gen_funcs.push_back(sub);
        }
      }
    }
    auto bind_inline_enums = [&](const ResolvedType& base_rt,
                                 const std::vector<std::pair<std::string, Logic4>>& inline_enums) {
      if (inline_enums.empty()) {
        return;
      }
      ResolvedType lit_rt;
      if (gen_ctx != nullptr) {
        if (base_rt.kind == BaseTypeKind::kEnum) {
          lit_rt = base_rt;
          lit_rt.unpacked_dims.clear();
        } else {
          const Logic4& sample = inline_enums.front().second;
          lit_rt.kind = BaseTypeKind::kEnum;
          lit_rt.width = sample.Width();
          lit_rt.msb = (lit_rt.width > 0u) ? static_cast<int32_t>(lit_rt.width - 1u) : 0;
          lit_rt.lsb = 0;
          lit_rt.is_signed = sample.IsSigned();
          lit_rt.is_packed = true;
          lit_rt.four_state = base_rt.four_state;
          lit_rt.enum_members = inline_enums;
        }
      }
      for (const auto& [ename, eval] : inline_enums) {
        env.Enums().insert_or_assign(ename, eval);
        if (gen_ctx != nullptr) {
          gen_ctx->params.insert_or_assign(ename, ConstValue{eval});
          gen_ctx->param_types.insert_or_assign(ename, lit_rt);
        }
      }
    };
    uint32_t gen_construct_num = 0;
    for (const ModuleItem& item : items) {
      if (skip_items != nullptr && skip_items->contains(&item)) {
        continue;
      }
      auto item_st = std::visit(
          [&](const auto& node) -> Status {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, ImportDecl>) {
              if (skip_imports) {
                return OkStatus();
              }
              SV_RETURN_IF_ERROR(ApplyImport(node, env));
              if (gen_ctx != nullptr && node.symbol_name == "*" && !local_gen_funcs.empty()) {
                for (const SubprogramDecl* sub : local_gen_funcs) {
                  env.Functions().insert_or_assign(sub->name, sub);
                }
              }
              return OkStatus();
            } else if constexpr (std::is_same_v<T, NonAnsiPortRef>) {
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ParamDecl>) {
              if (!node.is_localparam && gen_ctx == nullptr) {
                if (node.is_type_param && body_type_overrides != nullptr) {
                  if (const auto tit = body_type_overrides->find(node.name);
                      tit != body_type_overrides->end()) {
                    SV_RETURN_IF_ERROR(ValidateTypeParamRestriction(node, tit->second, node.loc));
                    MaybeRecordScopedConstAliasForType(node.name, tit->second, env);
                    env.Typedefs().insert_or_assign(node.name, tit->second);
                    return OkStatus();
                  }
                }
                if (!node.is_type_param && body_aggregate_overrides != nullptr) {
                  if (const auto agit = body_aggregate_overrides->find(node.name);
                      agit != body_aggregate_overrides->end() && agit->second != nullptr) {
                    if (auto ert = ResolveType(node.type, env); ert.has_value()) {
                      ert->unpacked_dims.clear();
                      env.ParamTypes().insert_or_assign(node.name, std::move(*ert));
                    }
                    env.AggregateParams().insert_or_assign(node.name, *agit->second);
                    if (body_array_overrides != nullptr) {
                      if (const auto aoit = body_array_overrides->find(node.name);
                          aoit != body_array_overrides->end()) {
                        env.ArrayParams().insert_or_assign(node.name, aoit->second);
                      }
                    }
                    return OkStatus();
                  }
                }
                if (!node.is_type_param && body_array_overrides != nullptr) {
                  if (const auto aoit = body_array_overrides->find(node.name);
                      aoit != body_array_overrides->end()) {
                    if (auto ert = ResolveType(node.type, env); ert.has_value()) {
                      ert->unpacked_dims.clear();
                      env.ParamTypes().insert_or_assign(node.name, std::move(*ert));
                    }
                    env.ArrayParams().insert_or_assign(node.name, aoit->second);
                    return OkStatus();
                  }
                }
                if (!node.is_type_param && body_overrides != nullptr) {
                  if (const auto oit = body_overrides->find(node.name);
                      oit != body_overrides->end()) {
                    env.params.insert_or_assign(
                        node.name, CastParamOverrideToDeclaredType(node, oit->second, env));
                    return OkStatus();
                  }
                }
              }
              SV_RETURN_IF_ERROR(detail::BindParamDeclElab(
                  node, env, gen_ctx.get(), pkg_envs_,
                  [this, &env](const DataType& dt) { return ResolveType(dt, env); }));
              if (node.is_type_param) {
                if (const ResolvedType* trt = env.FindTypedef(node.name); trt != nullptr) {
                  MaybeRecordScopedConstAliasForTypedef(node.name, node.type, *trt, env, env);
                }
              }
              return OkStatus();
            } else if constexpr (std::is_same_v<T, TypedefDecl>) {
              std::vector<std::pair<std::string, Logic4>> inline_enums;
              SV_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(node.type, env, &inline_enums));
              SV_RETURN_IF_ERROR(ResolveTypedefUnpackedDims(node, env, rt));
              if (node.is_nettype) {
                rt.is_user_nettype = true;
                rt.user_nettype_name = node.name;
                rt.net_kind = NetKind::kUserDefined;
                rt.nettype_resolve_fn = node.nettype_resolve_fn;
                rt.nettype_resolve_pkg = node.nettype_resolve_pkg;
              }
              if (node.type.kind == BaseTypeKind::kEnum) {
                bind_inline_enums(rt, inline_enums);
              }
              const std::string td_scope =
                  gen_prefix.empty() ? (out.module_name + "::" + node.name)
                                     : (out.module_name + "." + gen_prefix + "::" + node.name);
              AssignTypedefTypeGuid(node, rt, td_scope);
              MaybeRecordScopedConstAliasForTypedef(node.name, node.type, rt, env, env);
              env.Typedefs().insert_or_assign(node.name, std::move(rt));
              return OkStatus();
            } else if constexpr (std::is_same_v<T, VarDecl>) {
              std::vector<std::pair<std::string, Logic4>> inline_enums;
              SV_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(node.type, env, &inline_enums));
              if (node.type.kind == BaseTypeKind::kEnum) {
                bind_inline_enums(rt, inline_enums);
              }
              std::vector<ResolvedUnpackedDim> udims;
              SV_RETURN_IF_ERROR(ResolveUnpackedDims(node.unpacked_dims, env, udims));
              if (!rt.unpacked_dims.empty()) {
                udims.insert(udims.end(), rt.unpacked_dims.begin(), rt.unpacked_dims.end());
                rt.unpacked_dims.clear();
                RestoreStrippedUnpackedElemGuid(rt);
              }
              const std::string sname =
                  gen_prefix.empty() ? node.name : (gen_prefix + "." + node.name);
              AssignInlineNominalTypeGuid(node.type, rt, out.module_name + "::" + sname);
              env.VarTypes().insert_or_assign(node.name, rt);
              if (!udims.empty()) {
                env.VarUnpackedDims().insert_or_assign(node.name, udims);
              } else if (auto* r = env.MutableRareOrNull();
                         r != nullptr && !r->var_unpacked_dims.empty()) {
                r->var_unpacked_dims.erase(node.name);
              }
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
            } else if constexpr (std::is_same_v<T, AliasDecl>) {
              out.aliases.push_back(&node);
              out.alias_gen_ctxs.push_back(gen_ctx);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, DefaultDisableIffDecl>) {
              out.default_disable_iff = &node;
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ElabSeverityDecl>) {
              return ExecuteElabSeverityTask(node, env);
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
              out.subprogram_gen_ctxs.push_back(gen_ctx);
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
              ActiveBind ab;
              ab.decl = &node;
              ab.gen_prefix = gen_prefix;
              ab.resolved_target = SubstituteBindPathParams(node.target_scope, env);
              ab.resolved_instances.reserve(node.target_instances.size());
              for (const std::string& ti : node.target_instances) {
                ab.resolved_instances.push_back(SubstituteBindPathParams(ti, env));
              }
              // Walk enclosing generate scopes and the module scope innermost-to-outermost
              // (stopping before `$unit`) so inner parameters, imports, and generate-local enums
              // always shadow outer bindings without leaking outer `param_types` onto inner
              // untyped localparams.
              for (const ScopeEnv* cur = &env; cur != nullptr && cur->parent != nullptr;
                   cur = cur->parent) {
                const auto* r = cur->RareOrNull();
                for (const auto& [k, v] : cur->params) {
                  if (ab.bind_params.try_emplace(k, v).second && r != nullptr) {
                    if (const auto ptit = r->param_types.find(k); ptit != r->param_types.end()) {
                      ab.bind_param_types.try_emplace(k, ptit->second);
                    }
                  }
                }
                if (r != nullptr) {
                  for (const auto& [k, v] : r->array_params) {
                    if (ab.bind_array_params.try_emplace(k, v).second) {
                      if (const auto ptit = r->param_types.find(k); ptit != r->param_types.end()) {
                        ab.bind_param_types.try_emplace(k, ptit->second);
                      }
                    }
                  }
                  for (const auto& [k, v] : r->aggregate_params) {
                    if (ab.bind_aggregate_params
                            .try_emplace(k, std::make_shared<const AggregateConstValue>(v))
                            .second) {
                      if (const auto ptit = r->param_types.find(k); ptit != r->param_types.end()) {
                        ab.bind_param_types.try_emplace(k, ptit->second);
                      }
                    }
                  }
                }
                if (r != nullptr && cur->parent->parent != nullptr) {
                  for (const auto& [ename, eval] : r->enums) {
                    if (ab.bind_params.try_emplace(ename, ConstValue{eval}).second &&
                        gen_ctx != nullptr) {
                      if (const auto ptit = gen_ctx->param_types.find(ename);
                          ptit != gen_ctx->param_types.end() &&
                          ptit->second.kind == BaseTypeKind::kEnum &&
                          ptit->second.width == eval.Width() &&
                          ptit->second.is_signed == eval.IsSigned()) {
                        const auto gpit = gen_ctx->params.find(ename);
                        const auto* glv = (gpit != gen_ctx->params.end())
                                              ? std::get_if<Logic4>(&gpit->second)
                                              : nullptr;
                        if (glv != nullptr && *glv == eval) {
                          ab.bind_param_types.try_emplace(ename, ptit->second);
                        }
                      }
                    }
                  }
                }
              }
              out.active_binds.push_back(std::move(ab));
              return OkStatus();
            } else if constexpr (std::is_same_v<T, DefparamDecl>) {
              for (const DefparamOverride& ov : node.overrides) {
                if (ov.value == nullptr) {
                  continue;
                }
                auto val = EvalConst(*ov.value, env);
                if (!val.has_value()) {
                  if (!Recovering()) {
                    return std::unexpected(std::move(val).error());
                  }
                  RecordElabError(DiagnosticCode::kElabConstExpr, val.error());
                  continue;
                }
                out.defparams.push_back(CanonicalDefparam{
                    .target_path = ov.target_path,
                    .gen_prefix = gen_prefix,
                    .value = std::move(*val),
                    .loc = ov.loc,
                });
              }
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ClassDecl>) {
              RegisterClassConstDecl(
                  node, sv::Format("@local_cls_{}::{}", next_local_class_const_id_++, node.name),
                  &env, env);
              out.classes.push_back(&node);
              for (const CovergroupDecl& cg : node.covergroups) {
                SV_RETURN_IF_ERROR(
                    BindCovergroupTransitionBins(cg, env, out.bound_transition_bins));
              }
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ConstraintDecl>) {
              out.out_of_block_constraints.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, CovergroupDecl>) {
              out.covergroups.push_back(&node);
              SV_RETURN_IF_ERROR(
                  BindCovergroupTransitionBins(node, env, out.bound_transition_bins));
              return OkStatus();
            } else if constexpr (std::is_same_v<T, SvaNamedDecl>) {
              out.sva_decls.push_back(&node);
              out.sva_decl_gen_ctxs.push_back(gen_ctx);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ConcurrentAssertDecl>) {
              out.concurrent_asserts.push_back(&node);
              out.concurrent_assert_gen_ctxs.push_back(gen_ctx);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, SpecifyBlockDecl>) {
              out.specify_blocks.push_back(&node);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, GenvarDecl>) {
              return OkStatus();
            } else if constexpr (std::is_same_v<T, GenerateIfDecl>) {
              ++gen_construct_num;
              SV_ASSIGN_OR_RETURN(const int64_t cond, EvalConstI64(*node.cond, env));
              if (cond != 0) {
                const std::string blk = node.then_label.empty()
                                            ? sv::Format("genblk{}", gen_construct_num)
                                            : node.then_label;
                const std::string sub = gen_prefix.empty() ? blk : (gen_prefix + "." + blk);
                auto sub_ctx = MakeChildGenerateContext(sub, gen_ctx);
                ScopeEnv branch_env;
                branch_env.parent = &env;
                return ElaborateBodyItems(node.then_items, branch_env, out, sub, sub_ctx);
              }
              if (!node.else_items.empty()) {
                const std::string blk = node.else_label.empty()
                                            ? sv::Format("genblk{}", gen_construct_num)
                                            : node.else_label;
                const std::string sub = gen_prefix.empty() ? blk : (gen_prefix + "." + blk);
                auto sub_ctx = MakeChildGenerateContext(sub, gen_ctx);
                ScopeEnv branch_env;
                branch_env.parent = &env;
                return ElaborateBodyItems(node.else_items, branch_env, out, sub, sub_ctx);
              }
              return OkStatus();
            } else if constexpr (std::is_same_v<T, GenerateForDecl>) {
              ++gen_construct_num;
              SV_ASSIGN_OR_RETURN(int64_t cur, EvalConstI64(*node.init_expr, env));
              uint32_t iters = 0;
              while (true) {
                if (iters++ >= opts_.max_generate_iters) {
                  return std::unexpected(
                      Error::Make(ErrorCode::kElaboration,
                                  "generate-for loop exceeded maximum iteration limit", node.loc));
                }
                ScopeEnv iter_env;
                iter_env.parent = &env;
                const Logic4 genvar_val = Logic4::FromI64(32, cur, true);
                iter_env.params.insert_or_assign(node.var_name, genvar_val);
                SV_ASSIGN_OR_RETURN(const int64_t cond, EvalConstI64(*node.cond_expr, iter_env));
                if (cond == 0) {
                  break;
                }
                const std::string lbl = node.block_label.empty()
                                            ? sv::Format("genblk{}[{}]", gen_construct_num, cur)
                                            : sv::Format("{}[{}]", node.block_label, cur);
                const std::string sub =
                    gen_prefix.empty() ? lbl : sv::Format("{}.{}", gen_prefix, lbl);
                auto iter_gen_ctx = MakeChildGenerateContext(sub, gen_ctx, /*extra_params=*/1u);
                iter_gen_ctx->params.insert_or_assign(node.var_name, genvar_val);
                SV_RETURN_IF_ERROR(
                    ElaborateBodyItems(node.body_items, iter_env, out, sub, iter_gen_ctx));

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
              const ModuleDecl* child_mod_ptr = nullptr;
              if (const auto mit = modules_.find(node.module_type); mit != modules_.end()) {
                child_mod_ptr = mit->second;
              } else if (active_config_ != nullptr) {
                // Allow Clause 33 `use` rules to redirect an abstract cell name to a concrete cell.
                if (const auto cit = cell_use_rules_.find(node.module_type);
                    cit != cell_use_rules_.end() && !cit->second->use_cell.empty()) {
                  if (const auto rmit = modules_.find(cit->second->use_cell);
                      rmit != modules_.end()) {
                    child_mod_ptr = rmit->second;
                  }
                }
                if (child_mod_ptr == nullptr) {
                  const std::string cname_suffix =
                      "." +
                      (gen_prefix.empty() ? node.inst_name : (gen_prefix + "." + node.inst_name));
                  for (const auto& [target_path, rule] : instance_use_rules_) {
                    if (rule != nullptr && !rule->use_cell.empty() &&
                        (target_path == node.inst_name || target_path.ends_with(cname_suffix))) {
                      if (const auto rmit = modules_.find(rule->use_cell); rmit != modules_.end()) {
                        child_mod_ptr = rmit->second;
                        break;
                      }
                    }
                  }
                }
              }
              if (child_mod_ptr == nullptr) {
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
              const ModuleDecl& child_mod = *child_mod_ptr;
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
              // IEEE 1800-2023 §6.20.1 & §23.10.2: Evaluate parameter overrides via the shared
              // `BindParamOverrides` implementation (shared with `bind` directives).
              SV_ASSIGN_OR_RETURN(detail::BoundParamOverrides bound_po,
                                  BindParamOverrides(child_mod, node, env, /*is_bind=*/false));
              const std::string cname =
                  gen_prefix.empty() ? node.inst_name : (gen_prefix + "." + node.inst_name);
              if (node.array_range.has_value()) {
                SV_ASSIGN_OR_RETURN(const auto arr_idx,
                                    detail::ResolveInstanceArrayIndices(*node.array_range, env,
                                                                        pkg_envs_, node.loc));
                InstanceArrayInfo arr_info{.base_name = cname,
                                           .left = arr_idx.left,
                                           .right = arr_idx.right,
                                           .is_interface = child_mod.is_interface,
                                           .elem_inst_names = {}};
                arr_info.elem_inst_names.reserve(arr_idx.indices.size());
                const auto total = static_cast<uint32_t>(arr_idx.indices.size());
                out.child_specs.reserve(out.child_specs.size() + arr_idx.indices.size());
                for (const int32_t idx : arr_idx.indices) {
                  const std::string ename = sv::Format("{}[{}]", cname, idx);
                  arr_info.elem_inst_names.push_back(ename);
                  out.child_specs.push_back(CanonicalChildSpec{
                      .child_mod = &child_mod,
                      .inst_name = ename,
                      .inst_ast = &node,
                      .gen_ctx = gen_ctx,
                      .array_elem_index = idx,
                      .array_total_elems = total,
                      .overrides = bound_po.overrides,
                      .array_overrides = bound_po.array_overrides,
                      .aggregate_overrides = bound_po.aggregate_overrides,
                      .type_overrides = bound_po.type_overrides,
                  });
                }
                out.instance_arrays.push_back(std::move(arr_info));
                return OkStatus();
              }
              out.child_specs.push_back(CanonicalChildSpec{
                  .child_mod = &child_mod,
                  .inst_name = cname,
                  .inst_ast = &node,
                  .gen_ctx = gen_ctx,
                  .array_elem_index = std::nullopt,
                  .array_total_elems = 0u,
                  .overrides = std::move(bound_po.overrides),
                  .array_overrides = std::move(bound_po.array_overrides),
                  .aggregate_overrides = std::move(bound_po.aggregate_overrides),
                  .type_overrides = std::move(bound_po.type_overrides),
              });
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

  /// Shared IEEE 1800-2023 §6.20.1 / §23.10.2 / §23.11 parameter-override evaluator used by both
  /// `ModuleInstDecl` and `ActiveBind` (`bind` directives), preserving scalar, type, array, and
  /// literal aggregate (`'{...}`) overrides uniformly.
  Result<detail::BoundParamOverrides> BindParamOverrides(const ModuleDecl& child_mod,
                                                         const ModuleInstDecl& node,
                                                         const ScopeEnv& env, bool is_bind) {
    std::unordered_set<std::string_view> valid_params;
    std::vector<std::string_view> param_names;
    for (const ParamDecl& p : child_mod.params) {
      if (!p.is_localparam) {
        valid_params.insert(p.name);
        param_names.push_back(p.name);
      }
    }
    if (!child_mod.has_param_port_list) {
      for (const ModuleItem& ci : child_mod.items) {
        if (const auto* bp = std::get_if<ParamDecl>(&ci.node);
            bp != nullptr && !bp->is_localparam) {
          if (valid_params.insert(bp->name).second) {
            param_names.push_back(bp->name);
          }
        }
      }
    }

    std::unordered_map<std::string, const Expr*> override_expr_by_name;
    for (size_t i = 0; i < node.param_overrides.size(); ++i) {
      const NamedConn& ov = node.param_overrides[i];
      if (!ov.port_name.empty() && !valid_params.contains(ov.port_name)) {
        const Error err =
            Error::Make(ErrorCode::kElaboration,
                        is_bind
                            ? sv::Format("parameter '{}' does not exist in bound module '{}' "
                                         "(instance '{}')",
                                         ov.port_name, child_mod.name, node.inst_name)
                            : sv::Format("parameter '{}' does not exist in '{}' (instance '{}')",
                                         ov.port_name, child_mod.name, node.inst_name),
                        node.loc)
                .WithSuggestions(DidYouMean(ov.port_name, param_names));
        if (!is_bind && Recovering()) {
          RecordElabError(DiagnosticCode::kElabUnknownParam, err,
                          static_cast<uint32_t>(ov.port_name.size()));
          continue;
        }
        return std::unexpected(err);
      }
      if (!child_mod.is_primitive && !ov.is_wildcard && ov.port_name.empty() &&
          i >= param_names.size()) {
        const Error err = Error::Make(
            ErrorCode::kElaboration,
            is_bind ? sv::Format("too many positional parameter overrides on bound "
                                 "instance '{}' of '{}' (got {}, expected at most {})",
                                 node.inst_name, child_mod.name, i + 1u, param_names.size())
                    : sv::Format("too many positional parameter overrides on instance "
                                 "'{}' of '{}' (got {}, expected at most {})",
                                 node.inst_name, child_mod.name, i + 1u, param_names.size()),
            node.loc);
        if (!is_bind && Recovering()) {
          RecordElabError(DiagnosticCode::kElabUnknownParam, err,
                          static_cast<uint32_t>(node.inst_name.size()));
          break;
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
      if (!target_name.empty()) {
        override_expr_by_name.insert_or_assign(target_name, ov.expr.get());
      }
    }

    detail::BoundParamOverrides result;
    if (child_mod.is_primitive || override_expr_by_name.empty()) {
      return result;
    }

    const bool child_has_iso_unit = (child_mod.compilation_unit_id != 0 &&
                                     child_mod.compilation_unit_id <= isolated_unit_scopes_.size());
    const ScopeEnv& child_base_unit_scope =
        child_has_iso_unit ? isolated_unit_scopes_[child_mod.compilation_unit_id - 1u]
                           : unit_scope_;
    ScopeEnv child_preview_env;
    child_preview_env.parent = &child_base_unit_scope;
    child_preview_env.timescale = child_mod.timescale.value_or(EffectiveUnitTimescale());
    for (const ModuleItem& ci : child_mod.items) {
      if (const auto* imp = std::get_if<ImportDecl>(&ci.node); imp != nullptr) {
        (void)ApplyImport(*imp, child_preview_env);
      } else if (const auto* sub = std::get_if<SubprogramDecl>(&ci.node);
                 sub != nullptr && !sub->is_task) {
        child_preview_env.Functions().insert_or_assign(sub->name, sub);
      }
    }

    auto make_const_int_expr = [](int64_t val, SourceLoc loc) -> ExprPtr {
      if (val >= 0) {
        return std::make_unique<Expr>(
            Expr{.node = IntLiteralExpr{.raw = std::to_string(val)}, .loc = loc});
      }
      const uint64_t mag = uint64_t{0} - static_cast<uint64_t>(val);
      return std::make_unique<Expr>(Expr{
          .node =
              UnaryExpr{
                  .op = UnaryOp::kMinus,
                  .operand = std::make_unique<Expr>(
                      Expr{.node = IntLiteralExpr{.raw = std::to_string(mag)}, .loc = loc}),
              },
          .loc = loc,
      });
    };

    auto process_child_param = [&](const ParamDecl& cp) -> Status {
      const auto ov_it =
          !cp.is_localparam ? override_expr_by_name.find(cp.name) : override_expr_by_name.end();
      if (ov_it == override_expr_by_name.end()) {
        if (cp.is_type_param) {
          if (auto rt = ResolveType(cp.type, child_preview_env); rt.has_value()) {
            MaybeRecordScopedConstAliasForTypedef(cp.name, cp.type, *rt, child_preview_env,
                                                  child_preview_env);
            child_preview_env.Typedefs().insert_or_assign(cp.name, std::move(*rt));
          }
        } else if (cp.default_value != nullptr) {
          if (auto st = detail::BindParamDeclElab(cp, child_preview_env, nullptr, pkg_envs_,
                                                  [this, &child_preview_env](const DataType& dt) {
                                                    return ResolveType(dt, child_preview_env);
                                                  });
              !st.has_value()) {
            child_preview_env.params.insert_or_assign(cp.name, Logic4::Zero(32, true));
          }
        } else {
          child_preview_env.params.insert_or_assign(cp.name, Logic4::Zero(32, true));
        }
        return OkStatus();
      }

      const std::string& target_name = cp.name;
      const Expr* ov_expr = ov_it->second;
      if (const auto* ta = std::get_if<TypeArgExpr>(&ov_expr->node);
          ta != nullptr && ta->type != nullptr) {
        SV_ASSIGN_OR_RETURN(ResolvedType rt, ResolveType(*ta->type, env));
        result.type_overrides.insert_or_assign(target_name, rt);
        MaybeRecordScopedConstAliasForTypedef(target_name, *ta->type, rt, env, child_preview_env);
        child_preview_env.Typedefs().insert_or_assign(target_name, std::move(rt));
        return OkStatus();
      }

      if (cp.is_type_param && (std::holds_alternative<SliceExpr>(ov_expr->node) ||
                               std::holds_alternative<IndexExpr>(ov_expr->node))) {
        struct PeeledDimRef {
          RangeDim::Kind kind = RangeDim::Kind::kRange;
          const Expr* msb = nullptr;
          const Expr* lsb = nullptr;
        };
        const Expr* type_base = ov_expr;
        std::vector<PeeledDimRef> peeled_dims;
        bool peel_ok = true;
        while (type_base != nullptr) {
          if (const auto* sl = std::get_if<SliceExpr>(&type_base->node); sl != nullptr) {
            if (sl->kind != SliceKind::kConstRange || sl->lhs == nullptr || sl->rhs == nullptr) {
              peel_ok = false;
              break;
            }
            peeled_dims.push_back(PeeledDimRef{
                .kind = RangeDim::Kind::kRange,
                .msb = sl->lhs.get(),
                .lsb = sl->rhs.get(),
            });
            type_base = sl->base.get();
          } else if (const auto* ix = std::get_if<IndexExpr>(&type_base->node); ix != nullptr) {
            if (ix->index == nullptr) {
              peel_ok = false;
              break;
            }
            peeled_dims.push_back(PeeledDimRef{
                .kind = RangeDim::Kind::kSize,
                .msb = ix->index.get(),
                .lsb = nullptr,
            });
            type_base = ix->base.get();
          } else {
            break;
          }
        }
        if (peel_ok && !peeled_dims.empty() && type_base != nullptr) {
          if (const auto* base_id = std::get_if<IdentExpr>(&type_base->node); base_id != nullptr) {
            std::reverse(peeled_dims.begin(), peeled_dims.end());
            DataType base_dt;
            base_dt.kind = BaseTypeKind::kNamed;
            base_dt.loc = type_base->loc;
            if (!base_id->package_scope.empty()) {
              base_dt.package_name = base_id->package_scope;
              base_dt.type_name = base_id->name;
            } else if (!base_id->scope_chain.empty()) {
              base_dt.package_name = base_id->scope_chain.front().name;
              std::string tname;
              for (size_t si = 1u; si < base_id->scope_chain.size(); ++si) {
                tname += base_id->scope_chain[si].name;
                tname += "::";
              }
              tname += base_id->name;
              base_dt.type_name = std::move(tname);
            } else {
              base_dt.type_name = base_id->name;
            }
            SV_ASSIGN_OR_RETURN(ResolvedType base_rt, ResolveType(base_dt, env));
            const bool base_kind_packable =
                base_rt.kind == BaseTypeKind::kLogic || base_rt.kind == BaseTypeKind::kBit ||
                base_rt.kind == BaseTypeKind::kInt || base_rt.kind == BaseTypeKind::kInteger ||
                base_rt.kind == BaseTypeKind::kByte || base_rt.kind == BaseTypeKind::kShortint ||
                base_rt.kind == BaseTypeKind::kLongint || base_rt.kind == BaseTypeKind::kTime ||
                base_rt.kind == BaseTypeKind::kEnum ||
                base_rt.kind == BaseTypeKind::kStructPacked ||
                base_rt.kind == BaseTypeKind::kUnionPacked ||
                base_rt.kind == BaseTypeKind::kUnionTagged;
            const bool base_is_unpacked =
                !base_kind_packable || !base_rt.is_packed || !base_rt.unpacked_dims.empty();
            size_t packed_count = 0u;
            if (!base_is_unpacked) {
              while (packed_count < peeled_dims.size() &&
                     peeled_dims[packed_count].kind == RangeDim::Kind::kRange) {
                ++packed_count;
              }
            }
            if (packed_count > 0u) {
              for (size_t di = 0u; di < packed_count; ++di) {
                const PeeledDimRef& pd = peeled_dims[di];
                RangeDim rd;
                rd.kind = RangeDim::Kind::kRange;
                SV_ASSIGN_OR_RETURN(const int64_t hi, EvalConstI64(*pd.msb, env));
                SV_ASSIGN_OR_RETURN(const int64_t lo, EvalConstI64(*pd.lsb, env));
                rd.msb = make_const_int_expr(hi, pd.msb->loc);
                rd.lsb = make_const_int_expr(lo, pd.lsb->loc);
                base_dt.packed_dims.push_back(std::move(rd));
              }
              SV_ASSIGN_OR_RETURN(base_rt, ResolveType(base_dt, env));
            }
            if (packed_count == peeled_dims.size()) {
              result.type_overrides.insert_or_assign(target_name, base_rt);
              child_preview_env.Typedefs().insert_or_assign(target_name, std::move(base_rt));
              return OkStatus();
            }
            CompactVector<RangeDim> udim_ast;
            udim_ast.reserve(peeled_dims.size() - packed_count);
            for (size_t di = packed_count; di < peeled_dims.size(); ++di) {
              const PeeledDimRef& pd = peeled_dims[di];
              RangeDim rd;
              rd.kind = pd.kind;
              if (pd.kind == RangeDim::Kind::kRange) {
                SV_ASSIGN_OR_RETURN(const int64_t hi, EvalConstI64(*pd.msb, env));
                SV_ASSIGN_OR_RETURN(const int64_t lo, EvalConstI64(*pd.lsb, env));
                rd.msb = make_const_int_expr(hi, pd.msb->loc);
                rd.lsb = make_const_int_expr(lo, pd.lsb->loc);
              } else {
                auto sz_res = EvalConstI64(*pd.msb, env);
                if (sz_res.has_value()) {
                  rd.msb = make_const_int_expr(*sz_res, pd.msb->loc);
                } else if (const auto* kid = std::get_if<IdentExpr>(&pd.msb->node);
                           kid != nullptr) {
                  rd.kind = RangeDim::Kind::kAssociative;
                  rd.assoc_key_type = kid->name;
                } else {
                  return std::unexpected(std::move(sz_res).error());
                }
              }
              udim_ast.push_back(std::move(rd));
            }
            SV_ASSIGN_OR_RETURN(auto resolved_udims,
                                detail::ResolveUnpackedDimsElab(udim_ast, env, pkg_envs_));
            resolved_udims.insert(resolved_udims.end(), base_rt.unpacked_dims.begin(),
                                  base_rt.unpacked_dims.end());
            base_rt.unpacked_dims = std::move(resolved_udims);
            result.type_overrides.insert_or_assign(target_name, base_rt);
            child_preview_env.Typedefs().insert_or_assign(target_name, std::move(base_rt));
            return OkStatus();
          }
        }
      }

      if (const auto* ov_id = std::get_if<IdentExpr>(&ov_expr->node); ov_id != nullptr) {
        const ScopeEnv* lookup =
            detail::ResolveScopedConstEnv(ov_id->package_scope, ov_id->scope_chain, env, pkg_envs_);
        if (lookup != nullptr) {
          if (const ResolvedType* tv = lookup->FindTypedef(ov_id->name); tv != nullptr) {
            result.type_overrides.insert_or_assign(target_name, *tv);
            MaybeRecordScopedConstAliasForType(target_name, *tv, child_preview_env);
            child_preview_env.Typedefs().insert_or_assign(target_name, *tv);
            return OkStatus();
          }
        }
        if (cp.is_type_param) {
          SV_ASSIGN_OR_RETURN(ResolvedType rt, ResolveIdentTypeInElab(*ov_id, ov_expr->loc, env));
          result.type_overrides.insert_or_assign(target_name, rt);
          MaybeRecordScopedConstAliasForIdent(target_name, *ov_id, rt, env, child_preview_env);
          child_preview_env.Typedefs().insert_or_assign(target_name, std::move(rt));
          return OkStatus();
        }
        if (lookup != nullptr) {
          if (const AggregateConstValue* agv = lookup->FindAggregateParam(ov_id->name);
              agv != nullptr && !agv->IsScalar()) {
            result.aggregate_overrides.insert_or_assign(
                target_name, std::make_shared<const AggregateConstValue>(*agv));
            if (auto ert = ResolveType(cp.type, child_preview_env); ert.has_value()) {
              ert->unpacked_dims.clear();
              child_preview_env.ParamTypes().insert_or_assign(target_name, std::move(*ert));
            }
            child_preview_env.AggregateParams().insert_or_assign(target_name, *agv);
            if (const std::vector<ConstValue>* av = lookup->FindArrayParam(ov_id->name);
                av != nullptr) {
              result.array_overrides.insert_or_assign(target_name, *av);
              child_preview_env.ArrayParams().insert_or_assign(target_name, *av);
            }
            return OkStatus();
          }
          if (const std::vector<ConstValue>* av = lookup->FindArrayParam(ov_id->name);
              av != nullptr) {
            result.array_overrides.insert_or_assign(target_name, *av);
            if (auto ert = ResolveType(cp.type, child_preview_env); ert.has_value()) {
              ert->unpacked_dims.clear();
              child_preview_env.ParamTypes().insert_or_assign(target_name, std::move(*ert));
            }
            child_preview_env.ArrayParams().insert_or_assign(target_name, *av);
            return OkStatus();
          }
        }
      }

      std::optional<ResolvedType> target_rt;
      std::vector<ResolvedUnpackedDim> target_udims;
      bool expect_aggregate = false;
      if (auto crt = ResolveType(cp.type, child_preview_env); crt.has_value()) {
        if (!crt->is_packed && !crt->struct_fields.empty()) {
          expect_aggregate = true;
        }
        target_rt = std::move(*crt);
      }
      if (!cp.unpacked_dims.empty()) {
        if (auto cud =
                detail::ResolveUnpackedDimsElab(cp.unpacked_dims, child_preview_env, pkg_envs_);
            cud.has_value()) {
          target_udims = std::move(*cud);
          expect_aggregate = true;
        }
      }
      if (target_rt.has_value() && !target_rt->unpacked_dims.empty()) {
        target_udims.insert(target_udims.end(), target_rt->unpacked_dims.begin(),
                            target_rt->unpacked_dims.end());
        target_rt->unpacked_dims.clear();
        expect_aggregate = true;
      }
      if (expect_aggregate || std::holds_alternative<AssignPatternExpr>(ov_expr->node)) {
        auto agg_val = detail::EvalElabAggregateConst(
            *ov_expr, env, pkg_envs_, target_rt.has_value() ? &(*target_rt) : nullptr,
            target_udims.empty() ? nullptr : &target_udims);
        if (agg_val.has_value() && !agg_val->IsScalar()) {
          if (target_rt.has_value()) {
            child_preview_env.ParamTypes().insert_or_assign(target_name, *target_rt);
          }
          child_preview_env.AggregateParams().insert_or_assign(target_name, *agg_val);
          if (target_udims.size() == 1u) {
            if (const auto* arr = agg_val->AsArray(); arr != nullptr) {
              std::vector<ConstValue> flat;
              flat.reserve(arr->elements.size());
              bool all_scalar = true;
              for (const AggregateConstValue& el : arr->elements) {
                if (auto sc = ToConstValue(el); sc.has_value()) {
                  flat.push_back(std::move(*sc));
                } else {
                  all_scalar = false;
                  break;
                }
              }
              if (all_scalar) {
                child_preview_env.ArrayParams().insert_or_assign(target_name, flat);
                result.array_overrides.insert_or_assign(target_name, std::move(flat));
              }
            }
          }
          result.aggregate_overrides.insert_or_assign(
              target_name, std::make_shared<const AggregateConstValue>(std::move(*agg_val)));
          return OkStatus();
        }
        if (agg_val.has_value()) {
          if (auto sc = ToConstValue(*agg_val); sc.has_value()) {
            child_preview_env.params.insert_or_assign(
                target_name, CastParamOverrideToDeclaredType(cp, *sc, child_preview_env));
            result.overrides.insert_or_assign(target_name, std::move(*sc));
            return OkStatus();
          }
        }
      }
      SV_ASSIGN_OR_RETURN(ConstValue val, EvalConst(*ov_expr, env));
      child_preview_env.params.insert_or_assign(
          target_name, CastParamOverrideToDeclaredType(cp, val, child_preview_env));
      result.overrides.insert_or_assign(target_name, std::move(val));
      return OkStatus();
    };

    if (child_mod.has_param_port_list) {
      for (const ParamDecl& cp : child_mod.params) {
        SV_RETURN_IF_ERROR(process_child_param(cp));
      }
    } else {
      for (const ParamDecl& cp : child_mod.params) {
        SV_RETURN_IF_ERROR(process_child_param(cp));
      }
      for (const ModuleItem& ci : child_mod.items) {
        if (const auto* td = std::get_if<TypedefDecl>(&ci.node); td != nullptr) {
          std::vector<std::pair<std::string, Logic4>> inline_enums;
          if (auto rt = ResolveType(td->type, child_preview_env, &inline_enums); rt.has_value()) {
            (void)ResolveTypedefUnpackedDims(*td, child_preview_env, *rt);
            if (td->type.kind == BaseTypeKind::kEnum) {
              for (const auto& [ename, eval] : inline_enums) {
                child_preview_env.Enums().insert_or_assign(ename, eval);
              }
            }
            MaybeRecordScopedConstAliasForTypedef(td->name, td->type, *rt, child_preview_env,
                                                  child_preview_env);
            child_preview_env.Typedefs().insert_or_assign(td->name, std::move(*rt));
          }
        } else if (const auto* bp = std::get_if<ParamDecl>(&ci.node); bp != nullptr) {
          SV_RETURN_IF_ERROR(process_child_param(*bp));
        }
      }
    }
    return result;
  }

  // ===========================================================================
  // Type Resolution & Packed Struct Layout (IEEE 1800-2023 §7.2.1)
  // ===========================================================================

  Result<bool> SpecializeClassInElab(const std::string& base_key, const ClassDecl* cls_decl,
                                     std::span<const ClassParamArg> ast_args, const ScopeEnv& env,
                                     SourceLoc loc, ScopeEnv& out_cls_env, std::string& out_mangled,
                                     const ScopeEnv* enclosing_env = nullptr) {
    if (cls_decl == nullptr || cls_decl->params.empty()) {
      return false;
    }
    if (resolve_type_depth_ >= 32u) {
      return false;
    }
    struct DepthGuard {
      uint32_t& depth;
      explicit DepthGuard(uint32_t& d) noexcept : depth(d) { ++depth; }
      ~DepthGuard() noexcept { --depth; }
    } depth_guard{resolve_type_depth_};

    std::vector<const ClassParamArg*> override_by_idx(cls_decl->params.size(), nullptr);
    for (size_t i = 0; i < ast_args.size(); ++i) {
      const ClassParamArg& arg = ast_args[i];
      if (!arg.param_name.empty()) {
        for (size_t j = 0; j < cls_decl->params.size(); ++j) {
          if (cls_decl->params[j].name == arg.param_name) {
            if (arg.type_val != nullptr || arg.expr_val != nullptr) {
              override_by_idx[j] = &arg;
            }
            break;
          }
        }
      } else if (i < cls_decl->params.size()) {
        override_by_idx[i] = &arg;
      }
    }

    // Phase 1: Evaluate explicit caller type arguments in the caller's environment BEFORE
    // inserting `cls_decl` into `resolving_class_defaults_`, so self-nested specializations
    // (`Box#(Box#(logic [7:0])::elem_t)`, `Box#(Box#(logic [7:0])::elem_t)::elem_t`) succeed.
    std::vector<std::optional<ResolvedType>> pre_eval_types(cls_decl->params.size());
    for (size_t j = 0; j < cls_decl->params.size(); ++j) {
      const ParamDecl& pdecl = cls_decl->params[j];
      const ClassParamArg* arg = override_by_idx[j];
      if (arg == nullptr) {
        continue;
      }
      if (!pdecl.is_type_param && arg->is_type) {
        return false;
      }
      if (pdecl.is_type_param) {
        if (arg->is_type && arg->type_val != nullptr) {
          SV_ASSIGN_OR_RETURN(pre_eval_types[j], ResolveType(*arg->type_val, env));
        } else if (arg->expr_val != nullptr) {
          if (const auto* id = std::get_if<IdentExpr>(&arg->expr_val->node); id != nullptr) {
            SV_ASSIGN_OR_RETURN(pre_eval_types[j],
                                ResolveIdentTypeInElab(*id, arg->expr_val->loc, env));
          } else {
            return false;
          }
        }
      }
    }

    // Phase 2: Guard `cls_decl` against self-referential default cycles before resolving
    // parameter types and omitted defaults.
    if (!resolving_class_defaults_.insert(cls_decl).second) {
      return false;
    }
    struct DefaultGuard {
      std::unordered_set<const ClassDecl*>& set;
      const ClassDecl* ptr;
      ~DefaultGuard() { set.erase(ptr); }
    } dguard{resolving_class_defaults_, cls_decl};

    if (enclosing_env != nullptr) {
      out_cls_env.parent = enclosing_env;
    } else if (const auto oit = all_class_owner_envs_.find(cls_decl);
               oit != all_class_owner_envs_.end() && oit->second != nullptr) {
      out_cls_env.parent = oit->second;
    } else {
      out_cls_env.parent = &env;
    }
    std::string owner_pkg_name;
    if (const auto pnit = all_class_pkg_names_.find(cls_decl); pnit != all_class_pkg_names_.end()) {
      owner_pkg_name = pnit->second;
    }
    struct ScopedOwnerPkg {
      std::string& slot;
      std::string saved;
      ScopedOwnerPkg(std::string& s, std::string next) noexcept : slot(s), saved(std::move(s)) {
        slot = std::move(next);
      }
      ~ScopedOwnerPkg() noexcept { slot = std::move(saved); }
      ScopedOwnerPkg(const ScopedOwnerPkg&) = delete;
      ScopedOwnerPkg& operator=(const ScopedOwnerPkg&) = delete;
    };

    auto eval_value_for_param = [&](const Expr& expr, const ParamDecl& pdecl,
                                    const ResolvedType& prt,
                                    const std::vector<ResolvedUnpackedDim>& pudims,
                                    const ScopeEnv& eval_env, ClassSpecArg& sa) -> bool {
      const bool has_explicit_type = HasExplicitClassParamType(pdecl.type);
      const bool is_unpacked_agg =
          !pudims.empty() || (!prt.is_packed && !prt.struct_fields.empty());

      if (const auto* sl = std::get_if<StringLiteralExpr>(&expr.node); sl != nullptr) {
        sa.is_string = true;
        sa.string_val = sl->value;
        return true;
      }
      if (is_unpacked_agg) {
        if (auto agg = detail::EvalElabAggregateConst(expr, eval_env, pkg_envs_, &prt,
                                                      pudims.empty() ? nullptr : &pudims);
            agg.has_value()) {
          sa.is_aggregate = true;
          sa.aggregate_val = std::make_shared<const AggregateConstValue>(std::move(*agg));
          return true;
        }
        return false;
      }
      if (!has_explicit_type) {
        if (auto agg = detail::EvalElabAggregateConst(expr, eval_env, pkg_envs_);
            agg.has_value() && !agg->IsScalar()) {
          sa.is_aggregate = true;
          sa.aggregate_val = std::make_shared<const AggregateConstValue>(std::move(*agg));
          return true;
        }
      }
      Result<ConstValue> cv = [&]() -> Result<ConstValue> {
        if (const auto* pat = std::get_if<AssignPatternExpr>(&expr.node); pat != nullptr) {
          return detail::EvalElabAssignPattern(*pat, has_explicit_type ? &prt : nullptr, eval_env,
                                               pkg_envs_, expr.loc);
        }
        const std::optional<uint32_t> ctx_w = (has_explicit_type && prt.is_packed && prt.width > 0u)
                                                  ? std::optional<uint32_t>{prt.width}
                                                  : std::nullopt;
        return detail::EvalElabConst(expr, eval_env, pkg_envs_, ctx_w, std::nullopt);
      }();
      if (!cv.has_value()) {
        return false;
      }
      if (const auto* sv = std::get_if<std::string>(&(*cv)); sv != nullptr) {
        sa.is_string = true;
        sa.string_val = *sv;
        return true;
      }
      if (auto* lv = std::get_if<Logic4>(&(*cv)); lv != nullptr) {
        if (has_explicit_type && prt.is_packed && prt.width > 0u &&
            prt.kind != BaseTypeKind::kReal && prt.kind != BaseTypeKind::kString) {
          Logic4 sized = lv->Resize(prt.width, lv->IsSigned()).Resize(prt.width, prt.is_signed);
          if (!prt.four_state) {
            sized = sized.ToTwoState();
          }
          sa.value_val = std::move(sized);
        } else {
          sa.value_val = std::move(*lv);
        }
        return true;
      }
      if (const auto* dv = std::get_if<double>(&(*cv)); dv != nullptr) {
        if (const auto rounded = RoundDoubleToI64Elab(*dv); rounded.has_value()) {
          const uint32_t w = (has_explicit_type && prt.width > 0u) ? prt.width : 32u;
          const bool sg = has_explicit_type ? prt.is_signed : true;
          sa.value_val = Logic4::FromI64(w, *rounded, sg);
          return true;
        }
      }
      return false;
    };

    ClassSpecialization spec;
    spec.base_class_name = base_key;
    bool all_resolved = true;

    for (size_t j = 0; j < cls_decl->params.size(); ++j) {
      const ParamDecl& pdecl = cls_decl->params[j];
      ClassSpecArg sa;
      ResolvedType prt;
      std::vector<ResolvedUnpackedDim> pudims;
      if (!pdecl.is_type_param) {
        Result<ResolvedType> r = [&]() {
          ScopedOwnerPkg pkg_guard(active_pkg_name_, owner_pkg_name);
          return ResolveType(pdecl.type, out_cls_env);
        }();
        if (r.has_value()) {
          prt = std::move(*r);
        } else if (auto r2 = ResolveType(pdecl.type, env); r2.has_value()) {
          prt = std::move(*r2);
        }
        if (!pdecl.unpacked_dims.empty()) {
          ScopedOwnerPkg pkg_guard(active_pkg_name_, owner_pkg_name);
          if (auto ur =
                  detail::ResolveUnpackedDimsElab(pdecl.unpacked_dims, out_cls_env, pkg_envs_);
              ur.has_value()) {
            pudims = std::move(*ur);
          }
        }
        if (!prt.unpacked_dims.empty()) {
          pudims.insert(pudims.end(), prt.unpacked_dims.begin(), prt.unpacked_dims.end());
          prt.unpacked_dims.clear();
        }
      }

      if (const ClassParamArg* arg = override_by_idx[j]; arg != nullptr) {
        if (pdecl.is_type_param) {
          if (!pre_eval_types[j].has_value()) {
            all_resolved = false;
            break;
          }
          sa.is_type = true;
          sa.type_val = *pre_eval_types[j];
        } else if (arg->is_type) {
          all_resolved = false;
          break;
        } else if (arg->expr_val != nullptr) {
          // Value parameter: NEVER fall through to `sa.is_type = true`!
          if (!eval_value_for_param(*arg->expr_val, pdecl, prt, pudims, env, sa)) {
            all_resolved = false;
            break;
          }
        }
      } else {
        if (pdecl.is_type_param) {
          if (!pdecl.has_default_type) {
            all_resolved = false;
            break;
          }
          Result<ResolvedType> def_rt = [&]() {
            ScopedOwnerPkg pkg_guard(active_pkg_name_, owner_pkg_name);
            return ResolveType(pdecl.type, out_cls_env);
          }();
          if (!def_rt.has_value()) {
            def_rt = ResolveType(pdecl.type, env);
          }
          if (!def_rt.has_value()) {
            all_resolved = false;
            break;
          }
          sa.is_type = true;
          sa.type_val = std::move(*def_rt);
        } else if (pdecl.default_value != nullptr) {
          ScopedOwnerPkg pkg_guard(active_pkg_name_, owner_pkg_name);
          if (!eval_value_for_param(*pdecl.default_value, pdecl, prt, pudims, out_cls_env, sa)) {
            all_resolved = false;
            break;
          }
        } else {
          all_resolved = false;
          break;
        }
      }

      if (pdecl.is_type_param && sa.is_type) {
        SV_RETURN_IF_ERROR(ValidateTypeParamRestriction(pdecl, sa.type_val, loc));
      }

      if (pdecl.is_type_param || sa.is_type) {
        if (const ClassParamArg* arg = override_by_idx[j]; arg != nullptr) {
          if (arg->is_type && arg->type_val != nullptr) {
            MaybeRecordScopedConstAliasForTypedef(pdecl.name, *arg->type_val, sa.type_val, env,
                                                  out_cls_env);
          } else if (arg->expr_val != nullptr) {
            if (const auto* id = std::get_if<IdentExpr>(&arg->expr_val->node); id != nullptr) {
              MaybeRecordScopedConstAliasForIdent(pdecl.name, *id, sa.type_val, env, out_cls_env);
            } else {
              MaybeRecordScopedConstAliasForType(pdecl.name, sa.type_val, out_cls_env);
            }
          } else {
            MaybeRecordScopedConstAliasForType(pdecl.name, sa.type_val, out_cls_env);
          }
        } else if (pdecl.has_default_type) {
          ScopedOwnerPkg pkg_guard(active_pkg_name_, owner_pkg_name);
          MaybeRecordScopedConstAliasForTypedef(pdecl.name, pdecl.type, sa.type_val, out_cls_env,
                                                out_cls_env);
        } else {
          MaybeRecordScopedConstAliasForType(pdecl.name, sa.type_val, out_cls_env);
        }
        out_cls_env.Typedefs().insert_or_assign(pdecl.name, sa.type_val);
      } else if (sa.is_string) {
        out_cls_env.params.insert_or_assign(pdecl.name, sa.string_val);
      } else if (sa.is_aggregate && sa.aggregate_val != nullptr) {
        out_cls_env.AggregateParams().insert_or_assign(pdecl.name, *sa.aggregate_val);
        out_cls_env.ParamTypes().insert_or_assign(pdecl.name, prt);
      } else {
        out_cls_env.params.insert_or_assign(pdecl.name, sa.value_val);
        if (HasExplicitClassParamType(pdecl.type)) {
          out_cls_env.ParamTypes().insert_or_assign(pdecl.name, prt);
        }
      }
      spec.args.push_back(std::move(sa));
    }

    if (all_resolved) {
      out_mangled = FormatClassSpecMangledName(base_key, spec.args);
      spec.mangled_name = out_mangled;
      spec.class_guid = ComputeClassGUID(spec);
      class_specializations_.emplace(out_mangled, std::move(spec));
      return true;
    }
    return false;
  }

  Result<ResolvedType> ResolveIdentTypeInElab(const IdentExpr& id, SourceLoc loc,
                                              const ScopeEnv& env) {
    DataType named_dt;
    named_dt.kind = BaseTypeKind::kNamed;
    named_dt.type_name = id.name;
    named_dt.loc = loc;
    if (id.scope_chain.empty()) {
      named_dt.package_name = id.package_scope;
      return ResolveType(named_dt, env);
    }
    // `id.scope_chain` is the full authoritative chain (`id.package_scope` duplicates
    // `scope_chain[0].name` when `scope_chain.size() == 1` and unparameterized).
    std::string_view raw_pkg;
    std::span<const ScopeSegment> raw_segs = id.scope_chain;
    auto is_pkg_seg = [&](std::string_view name) {
      return pkg_envs_.contains(std::string(name)) || IsKnownPackageName(name) || name == "$unit";
    };
    if (raw_segs.size() == 1u && raw_segs[0].param_args.empty() && is_pkg_seg(raw_segs[0].name)) {
      named_dt.package_name = raw_segs[0].name;
      return ResolveType(named_dt, env);
    }
    if (raw_segs[0].param_args.empty() && is_pkg_seg(raw_segs[0].name)) {
      raw_pkg = raw_segs[0].name;
      raw_segs = raw_segs.subspan(1u);
    }
    std::string pkg_qual;
    std::string cur_qual;
    std::vector<ScopeEnv> seg_envs;
    ResolvedType scoped_rt;
    SV_ASSIGN_OR_RETURN(const bool found_scoped,
                        ResolveClassScopedChainInElab(named_dt, raw_pkg, raw_segs, env, scoped_rt,
                                                      &pkg_qual, &cur_qual, &seg_envs));
    if (found_scoped) {
      return scoped_rt;
    }
    ResolvedType rt;
    rt.kind = BaseTypeKind::kNamed;
    rt.type_name = id.name;
    rt.width = 64;
    rt.four_state = false;
    const std::string nested_name =
        cur_qual.empty() ? std::string(id.name) : (cur_qual + "::" + std::string(id.name));
    auto [base_key, nested_decl] = FindClassDeclInElab(nested_name, pkg_qual, &env);
    if (nested_decl != nullptr && base_key != id.name) {
      rt.type_name = base_key;
    }
    if (nested_decl != nullptr && !nested_decl->params.empty()) {
      ScopeEnv cls_default_env;
      std::string mangled;
      const ScopeEnv* enc_env = !seg_envs.empty() ? &seg_envs.back() : nullptr;
      SV_ASSIGN_OR_RETURN(const bool ok, SpecializeClassInElab(base_key, nested_decl, {}, env, loc,
                                                               cls_default_env, mangled, enc_env));
      if (ok) {
        rt.type_name = std::move(mangled);
      }
    }
    return rt;
  }

  Result<bool> ResolveClassScopedChainInElab(const DataType& dt, std::string_view raw_pkg_name,
                                             std::span<const ScopeSegment> raw_segments,
                                             const ScopeEnv& env, ResolvedType& out_rt,
                                             std::string* out_pkg_qual = nullptr,
                                             std::string* out_cur_qual = nullptr,
                                             std::vector<ScopeEnv>* out_seg_envs = nullptr) {
    if (resolve_type_depth_ >= 32u) {
      return false;
    }
    std::string_view pkg_qual;
    struct SegRef {
      std::string_view name;
      const std::vector<ClassParamArg>* args = nullptr;
    };
    static const std::vector<ClassParamArg> kEmptyArgs;
    std::vector<SegRef> segs;
    segs.reserve(raw_segments.size() + 1u);
    if (!raw_pkg_name.empty()) {
      const bool shadowed_by_direct_alias =
          env.FindScopedConstAlias(raw_pkg_name, /*include_wildcard=*/false) != nullptr;
      if (!shadowed_by_direct_alias &&
          (pkg_envs_.contains(std::string(raw_pkg_name)) || IsKnownPackageName(raw_pkg_name) ||
           raw_pkg_name == "$unit")) {
        pkg_qual = raw_pkg_name;
      } else {
        segs.push_back(SegRef{.name = raw_pkg_name, .args = &kEmptyArgs});
      }
    }
    for (const ScopeSegment& s : raw_segments) {
      const std::vector<ClassParamArg>& sargs = s.param_args;
      segs.push_back(SegRef{.name = s.name, .args = &sargs});
    }
    if (out_pkg_qual != nullptr) {
      *out_pkg_qual = std::string(pkg_qual);
    }
    if (segs.empty()) {
      if (out_seg_envs != nullptr) {
        out_seg_envs->clear();
      }
      return false;
    }

    std::vector<ScopeEnv> local_seg_envs;
    std::vector<ScopeEnv>& seg_envs = (out_seg_envs != nullptr) ? *out_seg_envs : local_seg_envs;
    seg_envs.clear();
    seg_envs.resize(segs.size());
    std::string cur_qual;
    std::string cur_spec_key;
    const ClassDecl* prev_cls = nullptr;
    for (size_t si = 0; si < segs.size(); ++si) {
      if (segs[si].args->empty()) {
        const detail::ScopedConstAlias* alias = nullptr;
        if (si == 0u) {
          if (pkg_qual.empty()) {
            alias = env.FindScopedConstAlias(segs[0].name, /*include_wildcard=*/true);
          } else if (pkg_qual == "$unit") {
            alias = unit_scope_.FindScopedConstAlias(segs[0].name, /*include_wildcard=*/true);
          } else if (const auto pit = pkg_envs_.find(std::string(pkg_qual));
                     pit != pkg_envs_.end()) {
            alias = pit->second.FindScopedConstAlias(segs[0].name, /*include_wildcard=*/true);
          }
        } else if (const auto* pr = seg_envs[si - 1u].RareOrNull(); pr != nullptr) {
          if (const auto ait = pr->scoped_const_aliases.find(segs[si].name);
              ait != pr->scoped_const_aliases.end()) {
            alias = &ait->second;
          }
        }
        if (alias != nullptr) {
          if (const ScopeEnv* cached = class_const_table_.Find(alias->target_key);
              cached != nullptr) {
            cur_spec_key = alias->target_key;
            seg_envs[si] = *cached;
            const auto dit = class_const_decls_.find(alias->target_key);
            prev_cls = (dit != class_const_decls_.end()) ? dit->second : nullptr;
            if (si > 0u) {
              seg_envs[si].parent = &seg_envs[si - 1u];
            } else if (prev_cls != nullptr) {
              if (const auto oit = all_class_owner_envs_.find(prev_cls);
                  oit != all_class_owner_envs_.end() && oit->second != nullptr) {
                seg_envs[si].parent = oit->second;
              } else {
                seg_envs[si].parent = &env;
              }
            } else {
              seg_envs[si].parent = &env;
            }
            if (prev_cls != nullptr) {
              if (!cur_qual.empty()) {
                cur_qual.append("::");
              }
              cur_qual.append(prev_cls->name);
            } else {
              if (!cur_qual.empty()) {
                cur_qual.append("::");
              }
              cur_qual.append(segs[si].name);
            }
            if (out_cur_qual != nullptr) {
              *out_cur_qual = cur_qual;
            }
            continue;
          }
        }
      }
      if (!cur_qual.empty()) {
        cur_qual.append("::");
      }
      cur_qual.append(segs[si].name);
      if (out_cur_qual != nullptr) {
        *out_cur_qual = cur_qual;
      }
      auto [base_key, cls_decl] = FindClassDeclInElab(cur_qual, pkg_qual, &env);
      if (cls_decl == nullptr && prev_cls != nullptr) {
        for (const ClassDecl& nested : prev_cls->nested_classes) {
          if (nested.name == segs[si].name) {
            cls_decl = &nested;
            break;
          }
        }
      }
      if (cls_decl == nullptr) {
        seg_envs.clear();
        return false;
      }
      const ScopeEnv* enc_env = (si > 0u) ? &seg_envs[si - 1u] : nullptr;
      if (!cls_decl->params.empty()) {
        std::string mangled;
        SV_ASSIGN_OR_RETURN(const bool ok,
                            SpecializeClassInElab(base_key, cls_decl, *segs[si].args, env, dt.loc,
                                                  seg_envs[si], mangled, enc_env));
        if (!ok) {
          seg_envs.clear();
          return false;
        }
        cur_spec_key = std::move(mangled);
      } else {
        if (enc_env != nullptr) {
          seg_envs[si].parent = enc_env;
        } else if (const auto oit = all_class_owner_envs_.find(cls_decl);
                   oit != all_class_owner_envs_.end() && oit->second != nullptr) {
          seg_envs[si].parent = oit->second;
        } else {
          seg_envs[si].parent = &env;
        }
      }

      std::string owner_pkg_name;
      if (const auto pnit = all_class_pkg_names_.find(cls_decl);
          pnit != all_class_pkg_names_.end()) {
        owner_pkg_name = pnit->second;
      }
      struct ScopedOwnerPkg {
        std::string& slot;
        std::string saved;
        ScopedOwnerPkg(std::string& s, std::string next) noexcept : slot(s), saved(std::move(s)) {
          slot = std::move(next);
        }
        ~ScopedOwnerPkg() noexcept { slot = std::move(saved); }
        ScopedOwnerPkg(const ScopedOwnerPkg&) = delete;
        ScopedOwnerPkg& operator=(const ScopedOwnerPkg&) = delete;
      } pkg_guard(active_pkg_name_, owner_pkg_name);

      const BindingLocalKey bl_key{.cls = cls_decl, .spec_key = cur_spec_key};
      if (!binding_class_locals_.insert(bl_key).second) {
        seg_envs.clear();
        return false;
      }
      struct BindingLocalGuard {
        std::unordered_set<BindingLocalKey, BindingLocalKeyHash>& set;
        const BindingLocalKey& key;
        ~BindingLocalGuard() { set.erase(key); }
      } bl_guard{binding_class_locals_, bl_key};

      ScopeEnv& cls_env = seg_envs[si];
      for (const ImportDecl& imp : cls_decl->imports) {
        (void)ApplyImport(imp, cls_env);
      }
      std::vector<const ParamDecl*> unresolved_local_params;
      for (const ParamDecl& lp : cls_decl->local_params) {
        if (!detail::BindParamDeclElab(
                 lp, cls_env, nullptr, pkg_envs_,
                 [this, &cls_env](const DataType& fdt) { return ResolveType(fdt, cls_env); })
                 .has_value()) {
          unresolved_local_params.push_back(&lp);
        }
      }
      for (const TypedefDecl& td : cls_decl->typedefs) {
        std::vector<std::pair<std::string, Logic4>> inline_enums;
        if (auto trt = ResolveType(td.type, cls_env, &inline_enums); trt.has_value()) {
          (void)ResolveTypedefUnpackedDims(td, cls_env, *trt);
          if (td.type.kind == BaseTypeKind::kEnum) {
            for (const auto& [ename, eval] : inline_enums) {
              cls_env.Enums().insert_or_assign(ename, eval);
            }
          }
          cls_env.Typedefs().insert_or_assign(td.name, std::move(*trt));
        }
      }
      for (const VarDecl& f : cls_decl->fields) {
        if (f.type.kind == BaseTypeKind::kEnum) {
          std::vector<std::pair<std::string, Logic4>> inline_enums;
          if (auto frt = ResolveType(f.type, cls_env, &inline_enums); frt.has_value()) {
            for (const auto& [ename, eval] : inline_enums) {
              cls_env.Enums().insert_or_assign(ename, eval);
            }
          }
        }
      }
      for (const ParamDecl* lp : unresolved_local_params) {
        (void)detail::BindParamDeclElab(
            *lp, cls_env, nullptr, pkg_envs_,
            [this, &cls_env](const DataType& fdt) { return ResolveType(fdt, cls_env); });
      }
      prev_cls = cls_decl;
    }

    if (const auto* r = seg_envs.back().RareOrNull(); r != nullptr) {
      if (const auto tit = r->typedefs.find(dt.type_name); tit != r->typedefs.end()) {
        out_rt = tit->second;
        if (dt.net_kind != NetKind::kNone) {
          out_rt.net_kind = dt.net_kind;
          out_rt.drive_strength = dt.drive_strength;
          out_rt.charge_strength = dt.charge_strength;
        }
        const bool prev_signed = out_rt.is_signed;
        if (dt.is_signed) {
          out_rt.is_signed = true;
        } else if (dt.explicit_unsigned) {
          out_rt.is_signed = false;
        }
        if (out_rt.is_signed != prev_signed || out_rt.type_guid.IsZero()) {
          out_rt.type_guid = ComputeTypeGUID(out_rt);
        }
        return true;
      }
    }
    return false;
  }

  Result<ResolvedType> ResolveType(
      const DataType& dt, const ScopeEnv& env,
      std::vector<std::pair<std::string, Logic4>>* out_inline_enum_members = nullptr) {
    if (dt.is_type_op && dt.type_op_expr != nullptr) {
      detail::InferredExprTypeElab inferred =
          detail::InferExprTypeWithUnpackedElab(*dt.type_op_expr, env, pkg_envs_);
      const bool had_unpacked = !inferred.unpacked_dims.empty();
      const TypeGUID elem_guid = inferred.type.type_guid;
      inferred.type.unpacked_dims = std::move(inferred.unpacked_dims);
      if (dt.net_kind != NetKind::kNone) {
        inferred.type.net_kind = dt.net_kind;
      }
      if (had_unpacked) {
        inferred.type.type_guid =
            DeriveUnpackedArrayTypeGUID(inferred.type, elem_guid, inferred.type.unpacked_dims);
        RecordUnpackedElemGuid(inferred.type.type_guid, elem_guid);
      } else if (inferred.type.type_guid.IsZero()) {
        inferred.type.type_guid = ComputeTypeGUID(inferred.type);
      }
      return inferred.type;
    }
    ResolvedType rt;
    rt.kind = dt.kind;
    rt.net_kind = dt.net_kind;
    rt.drive_strength = dt.drive_strength;
    rt.charge_strength = dt.charge_strength;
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
          rt.net_kind = dt.net_kind;
          rt.drive_strength = dt.drive_strength;
          rt.charge_strength = dt.charge_strength;
        } else {
          rt.width = 32;
          rt.msb = 31;
          rt.is_signed = true;
          rt.four_state = false;
        }
        SV_ASSIGN_OR_RETURN(rt.enum_members, ExpandEnumMembers(dt, rt.width, rt.is_signed, env));
        if (out_inline_enum_members != nullptr) {
          *out_inline_enum_members = rt.enum_members;
        }
        break;
      }
      case BaseTypeKind::kStructPacked:
      case BaseTypeKind::kUnionPacked:
      case BaseTypeKind::kUnionTagged: {
        SV_ASSIGN_OR_RETURN(rt, detail::ResolveStructOrUnionElab(
                                    dt, [&](const DataType& fdt) { return ResolveType(fdt, env); },
                                    [&](const Expr& ex) { return EvalConstI64(ex, env); }));
        rt.net_kind = dt.net_kind;
        rt.drive_strength = dt.drive_strength;
        rt.charge_strength = dt.charge_strength;
        break;
      }
      case BaseTypeKind::kNamed: {
        if (!dt.scope_segments.empty()) {
          std::string pkg_qual;
          std::string cur_qual;
          std::vector<ScopeEnv> seg_envs;
          if (dt.class_param_args.empty()) {
            SV_ASSIGN_OR_RETURN(
                const bool found_scoped,
                ResolveClassScopedChainInElab(dt, dt.package_name, dt.scope_segments, env, rt,
                                              &pkg_qual, &cur_qual, &seg_envs));
            if (found_scoped) {
              break;
            }
          } else {
            ResolvedType dummy_rt;
            SV_ASSIGN_OR_RETURN(const bool ignored, ResolveClassScopedChainInElab(
                                                        dt, dt.package_name, dt.scope_segments, env,
                                                        dummy_rt, &pkg_qual, &cur_qual, &seg_envs));
            (void)ignored;
          }
          // Not a typedef in the last scope segment: treat as nested class `cur_qual::type_name`.
          rt.width = 64;
          rt.four_state = false;
          const std::string nested_name = cur_qual.empty()
                                              ? std::string(dt.type_name)
                                              : (cur_qual + "::" + std::string(dt.type_name));
          auto [base_key, cls_decl] = FindClassDeclInElab(nested_name, pkg_qual, &env);
          if (cls_decl != nullptr && base_key != dt.type_name) {
            rt.type_name = base_key;
          }
          const bool has_explicit_args = !dt.class_param_args.empty();
          const bool has_param_class = (cls_decl != nullptr && !cls_decl->params.empty());
          if (has_param_class) {
            ScopeEnv cls_default_env;
            std::string mangled;
            const ScopeEnv* enc_env = !seg_envs.empty() ? &seg_envs.back() : nullptr;
            SV_ASSIGN_OR_RETURN(
                const bool ok,
                SpecializeClassInElab(base_key, cls_decl,
                                      std::span<const ClassParamArg>(dt.class_param_args.data(),
                                                                     dt.class_param_args.size()),
                                      env, dt.loc, cls_default_env, mangled, enc_env));
            if (ok) {
              rt.type_name = std::move(mangled);
            }
          } else if (has_explicit_args) {
            rt.type_name = nested_name;
          }
          break;
        }
        std::vector<ScopeEnv> pkg_class_seg_envs;
        const bool is_local_alias_shadow =
            !dt.package_name.empty() &&
            env.FindScopedConstAlias(dt.package_name, /*include_wildcard=*/false) != nullptr;
        if (!dt.package_name.empty() && dt.package_name != "$unit" &&
            (is_local_alias_shadow ||
             (!pkg_envs_.contains(dt.package_name) && !IsKnownPackageName(dt.package_name)))) {
          if (dt.class_param_args.empty()) {
            SV_ASSIGN_OR_RETURN(
                const bool found_scoped,
                ResolveClassScopedChainInElab(dt, dt.package_name, {}, env, rt, nullptr, nullptr,
                                              &pkg_class_seg_envs));
            if (found_scoped) {
              break;
            }
          } else {
            ResolvedType dummy_rt;
            SV_ASSIGN_OR_RETURN(const bool ignored, ResolveClassScopedChainInElab(
                                                        dt, dt.package_name, {}, env, dummy_rt,
                                                        nullptr, nullptr, &pkg_class_seg_envs));
            (void)ignored;
          }
        }
        const ScopeEnv* lookup = &env;
        if (!dt.package_name.empty()) {
          const auto pit = pkg_envs_.find(dt.package_name);
          if (pit != pkg_envs_.end()) {
            lookup = &pit->second;
          }
        }
        if (const ResolvedType* tv = lookup->FindTypedef(dt.type_name); tv != nullptr) {
          rt = *tv;
          if (dt.net_kind != NetKind::kNone) {
            rt.net_kind = dt.net_kind;
            rt.drive_strength = dt.drive_strength;
            rt.charge_strength = dt.charge_strength;
          }
        } else if (dt.is_type_op && dt.package_name.empty()) {
          const size_t dot = dt.type_name.find('.');
          const std::string root_name =
              (dot == std::string::npos) ? dt.type_name : dt.type_name.substr(0, dot);
          if (const auto [vt, vud] = env.FindVarTypeAndUnpackedDims(root_name); vt != nullptr) {
            if (dot == std::string::npos) {
              rt = *vt;
              if (vud != nullptr && !vud->empty()) {
                const TypeGUID elem_guid = rt.type_guid;
                rt.unpacked_dims = *vud;
                rt.type_guid = DeriveUnpackedArrayTypeGUID(rt, elem_guid, rt.unpacked_dims);
                RecordUnpackedElemGuid(rt.type_guid, elem_guid);
              }
              rt.net_kind = dt.net_kind;
              rt.drive_strength = dt.drive_strength;
              rt.charge_strength = dt.charge_strength;
            } else {
              const std::vector<ResolvedStructField>* fields = &vt->struct_fields;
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
                rt.drive_strength = dt.drive_strength;
                rt.charge_strength = dt.charge_strength;
                rt.width = matched->width;
                rt.msb = (matched->width > 0) ? static_cast<int32_t>(matched->width - 1) : 0;
                rt.lsb = 0;
                rt.is_signed = matched->is_signed;
                rt.is_packed = matched->is_packed;
                rt.four_state = matched->four_state;
                rt.packed_elem_width = matched->packed_elem_width;
                rt.packed_elem_signed_mask = matched->packed_elem_signed_mask;
                rt.packed_dims = matched->packed_dims;
                rt.struct_fields = matched->sub_fields;
                rt.unpacked_dims = matched->unpacked_dims;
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
          auto [base_key, cls_decl] = FindClassDeclInElab(dt.type_name, dt.package_name, &env);
          if (cls_decl != nullptr && base_key != dt.type_name) {
            rt.type_name = base_key;
          } else if (cls_decl == nullptr && !dt.package_name.empty() &&
                     IsKnownPackageName(dt.package_name) && dt.package_name != "std") {
            rt.type_name = base_key;
          }
          const bool has_explicit_args = !dt.class_param_args.empty();
          const bool has_param_class = (cls_decl != nullptr && !cls_decl->params.empty());
          if (has_explicit_args || has_param_class) {
            if (has_param_class) {
              ScopeEnv cls_default_env;
              std::string mangled;
              const ScopeEnv* enc_env =
                  !pkg_class_seg_envs.empty() ? &pkg_class_seg_envs.back() : nullptr;
              SV_ASSIGN_OR_RETURN(
                  const bool ok,
                  SpecializeClassInElab(base_key, cls_decl,
                                        std::span<const ClassParamArg>(dt.class_param_args.data(),
                                                                       dt.class_param_args.size()),
                                        env, dt.loc, cls_default_env, mangled, enc_env));
              if (ok) {
                rt.type_name = std::move(mangled);
              }
            } else if (has_explicit_args) {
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
                  } else if (auto agg =
                                 detail::EvalElabAggregateConst(*arg.expr_val, env, pkg_envs_);
                             agg.has_value() && !agg->IsScalar()) {
                    sa.is_aggregate = true;
                    sa.aggregate_val = std::make_shared<const AggregateConstValue>(std::move(*agg));
                  } else if (auto cv = detail::EvalElabConst(*arg.expr_val, env, pkg_envs_);
                             cv.has_value()) {
                    if (const auto* sv = std::get_if<std::string>(&(*cv)); sv != nullptr) {
                      sa.is_string = true;
                      sa.string_val = *sv;
                    } else if (const auto* lv = std::get_if<Logic4>(&(*cv)); lv != nullptr) {
                      sa.value_val = *lv;
                    } else if (const auto* dv = std::get_if<double>(&(*cv)); dv != nullptr) {
                      if (const auto rounded = RoundDoubleToI64Elab(*dv); rounded.has_value()) {
                        sa.value_val = Logic4::FromI64(32u, *rounded, true);
                      }
                    }
                  } else if (const auto* id = std::get_if<IdentExpr>(&arg.expr_val->node);
                             id != nullptr) {
                    sa.is_type = true;
                    SV_ASSIGN_OR_RETURN(sa.type_val,
                                        ResolveIdentTypeInElab(*id, arg.expr_val->loc, env));
                  }
                }
                spec.args.push_back(std::move(sa));
              }
              const std::string mangled = FormatClassSpecMangledName(dt.type_name, spec.args);
              spec.mangled_name = mangled;
              spec.class_guid = ComputeClassGUID(spec);
              rt.type_name = mangled;
              class_specializations_.emplace(mangled, std::move(spec));
            }
          }
        }
        break;
      }
    }

    // Apply packed dimensions (`logic [7:0]`, `logic [3:0][7:0]`, `data_t [N-1:0]`, ...).
    if (!dt.packed_dims.empty()) {
      const TypeGUID base_type_guid = rt.type_guid;
      const bool base_was_nominal = !base_type_guid.IsZero() && IsNominalType(rt);
      const uint32_t base_w =
          (dt.kind == BaseTypeKind::kLogic || dt.kind == BaseTypeKind::kBit) ? 1u : rt.width;
      uint32_t packed_mult = base_w;
      int32_t first_msb = 0;
      int32_t first_lsb = 0;
      uint32_t first_span = 1;
      std::vector<std::pair<int32_t, int32_t>> new_packed_dims;
      new_packed_dims.reserve(dt.packed_dims.size() + rt.packed_dims.size());
      for (size_t i = 0; i < dt.packed_dims.size(); ++i) {
        const RangeDim& d = dt.packed_dims[i];
        if (d.kind == RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
          SV_ASSIGN_OR_RETURN(const int64_t hi, EvalConstI64(*d.msb, env));
          SV_ASSIGN_OR_RETURN(const int64_t lo, EvalConstI64(*d.lsb, env));
          const auto span_opt = sv::base::CheckedRangeSpan(hi, lo);
          if (!span_opt.has_value()) {
            return std::unexpected(Error::Make(ErrorCode::kInvalidWidth,
                                               "packed dimension range exceeds maximum width"));
          }
          const uint32_t span = *span_opt;
          packed_mult *= span;
          new_packed_dims.emplace_back(static_cast<int32_t>(hi), static_cast<int32_t>(lo));
          if (i == 0) {
            first_msb = static_cast<int32_t>(hi);
            first_lsb = static_cast<int32_t>(lo);
            first_span = span;
          }
        } else if (d.kind == RangeDim::Kind::kSize && d.msb != nullptr) {
          SV_ASSIGN_OR_RETURN(const int64_t sz, EvalConstI64(*d.msb, env));
          const auto span = static_cast<uint32_t>(std::max<int64_t>(1, sz));
          packed_mult *= span;
          new_packed_dims.emplace_back(static_cast<int32_t>(span - 1), 0);
          if (i == 0) {
            first_msb = static_cast<int32_t>(span - 1);
            first_lsb = 0;
            first_span = span;
          }
        }
      }
      const size_t added_dims = new_packed_dims.size();
      new_packed_dims.insert(new_packed_dims.end(), rt.packed_dims.begin(), rt.packed_dims.end());
      rt.packed_dims = std::move(new_packed_dims);
      rt.width = std::max<uint32_t>(1, packed_mult);
      const bool multi_packed = (rt.packed_dims.size() >= 2) || (base_w > 1u);
      rt.msb = multi_packed ? static_cast<int32_t>(rt.width - 1) : first_msb;
      rt.lsb = multi_packed ? 0 : first_lsb;
      if (multi_packed && first_span > 0) {
        rt.packed_elem_width = rt.width / first_span;
      }
      if (dt.kind == BaseTypeKind::kLogic || dt.kind == BaseTypeKind::kBit) {
        rt.packed_elem_signed_mask = 0;
      } else if (added_dims > 0u) {
        const bool elem_was_signed = rt.is_signed;
        uint64_t next_mask = (added_dims < 64u) ? (rt.packed_elem_signed_mask << added_dims) : 0u;
        if (elem_was_signed && added_dims <= 64u) {
          next_mask |= (uint64_t{1} << (added_dims - 1u));
        }
        rt.packed_elem_signed_mask = next_mask;
        rt.is_signed = (dt.kind == BaseTypeKind::kNamed) ? dt.is_signed : false;
      }
      if (rt.kind == BaseTypeKind::kEnum) {
        rt.kind = rt.four_state ? BaseTypeKind::kLogic : BaseTypeKind::kBit;
        rt.enum_members.clear();
      }
      rt.type_guid = DerivePackedArrayTypeGUID(
          rt, base_type_guid,
          std::span<const std::pair<int32_t, int32_t>>(rt.packed_dims.data(), added_dims),
          base_was_nominal);
    }

    if (rt.type_guid.IsZero()) {
      rt.type_guid = ComputeTypeGUID(rt);
    }
    return rt;
  }

  void ScanStmtClassSpecs(const Stmt& s, const ScopeEnv& env) {
    auto needs_spec_scan = [](const DataType& dt) noexcept -> bool {
      return !dt.class_param_args.empty() || !dt.scope_segments.empty();
    };
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, BlockStmt>) {
            if (node.local_typedefs.empty()) {
              for (const VarDecl& lv : node.local_vars) {
                if (needs_spec_scan(lv.type)) {
                  const auto resolved = ResolveType(lv.type, env);
                  (void)resolved;
                }
              }
              for (const StmtPtr& sub : node.stmts) {
                if (sub != nullptr) {
                  ScanStmtClassSpecs(*sub, env);
                }
              }
              return;
            }
            ScopeEnv local_env;
            local_env.parent = &env;
            for (const std::unique_ptr<TypedefDecl>& td : node.local_typedefs) {
              if (td != nullptr) {
                if (auto rt = ResolveType(td->type, local_env); rt.has_value()) {
                  (void)ResolveTypedefUnpackedDims(*td, local_env, *rt);
                  local_env.Typedefs().insert_or_assign(td->name, std::move(*rt));
                }
              }
            }
            for (const VarDecl& lv : node.local_vars) {
              if (needs_spec_scan(lv.type)) {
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
            for (const VarDecl& lv : node.locals) {
              if (needs_spec_scan(lv.type)) {
                const auto resolved = ResolveType(lv.type, env);
                (void)resolved;
              }
            }
            for (const StmtPtr& br : node.branches) {
              if (br != nullptr)
                ScanStmtClassSpecs(*br, env);
            }
          } else if constexpr (std::is_same_v<T, ForStmt>) {
            for (const VarDecl& iv : node.init_vars) {
              if (needs_spec_scan(iv.type)) {
                const auto resolved = ResolveType(iv.type, env);
                (void)resolved;
              }
            }
            if (node.body != nullptr)
              ScanStmtClassSpecs(*node.body, env);
          } else if constexpr (std::is_same_v<T, ForeachStmt> || std::is_same_v<T, WhileStmt> ||
                               std::is_same_v<T, RepeatStmt> || std::is_same_v<T, ForeverStmt> ||
                               std::is_same_v<T, DelayStmt> || std::is_same_v<T, EventCtrlStmt> ||
                               std::is_same_v<T, WaitStmt> || std::is_same_v<T, CycleDelayStmt>) {
            if (node.body != nullptr)
              ScanStmtClassSpecs(*node.body, env);
          } else if constexpr (std::is_same_v<T, WaitOrderStmt> ||
                               std::is_same_v<T, ImmediateAssertStmt> ||
                               std::is_same_v<T, ExpectStmt>) {
            if (node.pass_stmt != nullptr)
              ScanStmtClassSpecs(*node.pass_stmt, env);
            if (node.fail_stmt != nullptr)
              ScanStmtClassSpecs(*node.fail_stmt, env);
          }
        },
        s.node);
  }

  void RecordUnpackedElemGuid(const TypeGUID& array_guid, const TypeGUID& base_guid) noexcept {
    if (array_guid.IsZero() || base_guid.IsZero() || array_guid == base_guid) {
      return;
    }
    TypeGUID root_elem_guid = base_guid;
    if (const auto it = unpacked_array_elem_guid_.find(base_guid);
        it != unpacked_array_elem_guid_.end()) {
      root_elem_guid = it->second;
    }
    unpacked_array_elem_guid_.emplace(array_guid, root_elem_guid);
  }

  void RestoreStrippedUnpackedElemGuid(ResolvedType& rt) const noexcept {
    if (const auto it = unpacked_array_elem_guid_.find(rt.type_guid);
        it != unpacked_array_elem_guid_.end()) {
      rt.type_guid = it->second;
    } else {
      rt.type_guid = ComputeTypeGUID(rt);
    }
  }

  void AssignTypedefTypeGuid(const TypedefDecl& td, ResolvedType& rt,
                             std::string_view canonical_scope) {
    const bool introduces_nominal = td.is_nettype || td.type.kind == BaseTypeKind::kEnum ||
                                    td.type.kind == BaseTypeKind::kStructPacked ||
                                    td.type.kind == BaseTypeKind::kUnionPacked ||
                                    td.type.kind == BaseTypeKind::kUnionTagged;
    if (introduces_nominal) {
      if (!rt.unpacked_dims.empty()) {
        ResolvedType elem = rt;
        elem.unpacked_dims.clear();
        const TypeGUID elem_guid = ComputeTypeGUID(elem, canonical_scope);
        rt.type_guid = DeriveUnpackedArrayTypeGUID(rt, elem_guid, rt.unpacked_dims);
        RecordUnpackedElemGuid(rt.type_guid, elem_guid);
      } else {
        rt.type_guid = ComputeTypeGUID(rt, canonical_scope);
      }
    } else if (rt.type_guid.IsZero()) {
      rt.type_guid = ComputeTypeGUID(rt, canonical_scope);
    }
  }

  Status ResolveTypedefUnpackedDims(const TypedefDecl& td, const ScopeEnv& env, ResolvedType& rt) {
    if (td.unpacked_dims.empty()) {
      return OkStatus();
    }
    const TypeGUID prev_guid = rt.type_guid;
    std::vector<ResolvedUnpackedDim> td_udims;
    SV_RETURN_IF_ERROR(ResolveUnpackedDims(td.unpacked_dims, env, td_udims));
    std::vector<ResolvedUnpackedDim> merged = td_udims;
    merged.insert(merged.end(), rt.unpacked_dims.begin(), rt.unpacked_dims.end());
    rt.unpacked_dims = std::move(merged);
    const bool introduces_nominal = td.is_nettype || td.type.kind == BaseTypeKind::kEnum ||
                                    td.type.kind == BaseTypeKind::kStructPacked ||
                                    td.type.kind == BaseTypeKind::kUnionPacked ||
                                    td.type.kind == BaseTypeKind::kUnionTagged;
    if (!introduces_nominal) {
      rt.type_guid = DeriveUnpackedArrayTypeGUID(rt, prev_guid, td_udims);
      RecordUnpackedElemGuid(rt.type_guid, prev_guid);
    }
    return OkStatus();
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
        const auto span_opt = sv::base::CheckedRangeSpan(l, r);
        if (!span_opt.has_value()) {
          return std::unexpected(Error::Make(ErrorCode::kInvalidWidth,
                                             "unpacked dimension range exceeds maximum size"));
        }
        rd.count = *span_opt;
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
    return EmitCodedError(DiagnosticCode::kElabGeneral, std::move(msg), loc);
  }

  Status EmitCodedError(DiagnosticCode code, std::string msg, SourceLoc loc) const {
    const Error err = Error::Make(ErrorCode::kElaboration, std::move(msg), loc);
    if (Recovering()) {
      RecordElabError(code, err);
      return OkStatus();
    }
    return std::unexpected(err);
  }

  Status RegisterUnitClassRec(const ClassDecl& cls, std::string_view prefix,
                              const ScopeEnv& scope_env, ElaboratedDesign& design,
                              uint32_t depth = 0u) {
    if (depth > kMaxNestedClassDepth) {
      return OkStatus();
    }
    std::string qual;
    if (prefix.empty()) {
      if (unit_top_level_classes_.insert(cls.name).second) {
        design.unit_classes.insert_or_assign(cls.name, &cls);
      }
    } else {
      qual = std::string(prefix) + "::" + cls.name;
      design.unit_classes.emplace(qual, &cls);
      design.unit_classes.try_emplace(cls.name, &cls);
    }
    for (const CovergroupDecl& cg : cls.covergroups) {
      SV_RETURN_IF_ERROR(
          BindCovergroupTransitionBins(cg, scope_env, design.unit_bound_transition_bins));
    }
    const std::string_view next_prefix = prefix.empty() ? std::string_view(cls.name) : qual;
    for (const ClassDecl& nested : cls.nested_classes) {
      SV_RETURN_IF_ERROR(RegisterUnitClassRec(nested, next_prefix, scope_env, design, depth + 1u));
    }
    return OkStatus();
  }

  Status BindClassCovergroupsRec(const ClassDecl& cls, const ScopeEnv& scope_env,
                                 ElaboratedDesign& design, uint32_t depth = 0u) {
    if (depth > kMaxNestedClassDepth) {
      return OkStatus();
    }
    for (const CovergroupDecl& cg_in_cls : cls.covergroups) {
      SV_RETURN_IF_ERROR(
          BindCovergroupTransitionBins(cg_in_cls, scope_env, design.unit_bound_transition_bins));
    }
    for (const ClassDecl& nested : cls.nested_classes) {
      SV_RETURN_IF_ERROR(BindClassCovergroupsRec(nested, scope_env, design, depth + 1u));
    }
    return OkStatus();
  }

  void RegisterClassKey(const std::string& local_key, std::string_view pkg_name,
                        const ClassDecl& cls, bool is_bare_nested_alias) {
    const std::string owner_key = pkg_name.empty() ? std::string("$unit") : std::string(pkg_name);
    const std::string pkg_bucket(pkg_name);
    auto& pmap = pkg_classes_[pkg_bucket];
    auto& ptop = pkg_top_level_classes_[pkg_bucket];
    if (!is_bare_nested_alias) {
      ptop.insert(local_key);
      pmap.insert_or_assign(local_key, &cls);
    } else if (!ptop.contains(local_key)) {
      pmap.try_emplace(local_key, &cls);
    }
    const std::string qual_key = owner_key + "::" + local_key;
    if (!is_bare_nested_alias) {
      all_classes_.insert_or_assign(qual_key, &cls);
    } else {
      all_classes_.try_emplace(qual_key, &cls);
    }

    if (const auto oit = bare_class_owners_.find(local_key); oit != bare_class_owners_.end()) {
      if (oit->second != owner_key) {
        colliding_class_names_.insert(local_key);
        all_classes_.erase(local_key);
      } else if (!colliding_class_names_.contains(local_key)) {
        if (!is_bare_nested_alias) {
          all_classes_.insert_or_assign(local_key, &cls);
        } else if (!all_top_level_classes_.contains(local_key)) {
          all_classes_.try_emplace(local_key, &cls);
        }
      }
    } else {
      bare_class_owners_.emplace(local_key, owner_key);
      if (!colliding_class_names_.contains(local_key)) {
        if (!is_bare_nested_alias) {
          all_classes_.insert_or_assign(local_key, &cls);
        } else if (!all_top_level_classes_.contains(local_key)) {
          all_classes_.try_emplace(local_key, &cls);
        }
      }
    }
    if (!is_bare_nested_alias) {
      all_top_level_classes_.insert(local_key);
    }
  }

  void CollectClassDeclRec(const ClassDecl& cls, std::string_view pkg_name = {},
                           std::string_view prefix = {}, uint32_t depth = 0u) {
    if (depth > kMaxNestedClassDepth) {
      return;
    }
    if (!pkg_name.empty()) {
      all_class_pkg_names_.insert_or_assign(&cls, std::string(pkg_name));
    }
    std::string qual;
    if (prefix.empty()) {
      RegisterClassKey(cls.name, pkg_name, cls, /*is_bare_nested_alias=*/false);
    } else {
      qual = std::string(prefix) + "::" + cls.name;
      RegisterClassKey(qual, pkg_name, cls, /*is_bare_nested_alias=*/false);
      RegisterClassKey(cls.name, pkg_name, cls, /*is_bare_nested_alias=*/true);
    }
    const std::string_view next_prefix = prefix.empty() ? std::string_view(cls.name) : qual;
    for (const ClassDecl& nested : cls.nested_classes) {
      CollectClassDeclRec(nested, pkg_name, next_prefix, depth + 1u);
    }
  }

  void RecordClassOwnerEnvRec(const ClassDecl& cls, const ScopeEnv* owner_env,
                              uint32_t depth = 0u) {
    if (depth > kMaxNestedClassDepth || owner_env == nullptr) {
      return;
    }
    all_class_owner_envs_.insert_or_assign(&cls, owner_env);
    for (const ClassDecl& nested : cls.nested_classes) {
      RecordClassOwnerEnvRec(nested, owner_env, depth + 1u);
    }
  }

  void RecordClassOwnerEnvs(const std::vector<ModuleItem>& items, const ScopeEnv* owner_env) {
    if (owner_env == nullptr) {
      return;
    }
    for (const ModuleItem& item : items) {
      if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
        RecordClassOwnerEnvRec(*cls, owner_env);
      } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
        RecordClassOwnerEnvs(gif->then_items, owner_env);
        RecordClassOwnerEnvs(gif->else_items, owner_env);
      } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
        RecordClassOwnerEnvs(gfor->body_items, owner_env);
      }
    }
  }

  [[nodiscard]] std::string CanonicalClassKey(std::string_view owner_pkg,
                                              std::string_view local_name) const {
    if (colliding_class_names_.contains(std::string(local_name))) {
      if (!owner_pkg.empty()) {
        return std::string(owner_pkg) + "::" + std::string(local_name);
      }
      return "$unit::" + std::string(local_name);
    }
    return std::string(local_name);
  }

  [[nodiscard]] bool IsKnownPackageName(std::string_view name) const {
    const std::string key(name);
    return known_pkg_names_.contains(key) || pkg_envs_.contains(key) || packages_.contains(key);
  }

  [[nodiscard]] std::pair<std::string, const ClassDecl*> FindClassDeclInElab(
      std::string_view name, std::string_view qualifier, const ScopeEnv* env = nullptr) const {
    if (qualifier.empty()) {
      if (const size_t sep = name.find("::"); sep != std::string_view::npos) {
        qualifier = name.substr(0, sep);
        name = name.substr(sep + 2u);
      }
    }
    const std::string local_name(name);

    // 1. Explicit qualifier.
    if (!qualifier.empty()) {
      const std::string qstr(qualifier);
      if (qstr == "$unit") {
        if (const auto pit = pkg_classes_.find(""); pit != pkg_classes_.end()) {
          if (const auto cit = pit->second.find(local_name); cit != pit->second.end()) {
            return {CanonicalClassKey("", local_name), cit->second};
          }
        }
        return {"$unit::" + local_name, nullptr};
      }
      if (IsKnownPackageName(qstr)) {
        if (const auto pit = pkg_classes_.find(qstr); pit != pkg_classes_.end()) {
          if (const auto cit = pit->second.find(local_name); cit != pit->second.end()) {
            return {CanonicalClassKey(qstr, local_name), cit->second};
          }
        }
        return {qstr + "::" + local_name, nullptr};
      }
      const std::string qual = qstr + "::" + local_name;
      if (!active_pkg_name_.empty()) {
        if (const auto pit = pkg_classes_.find(active_pkg_name_); pit != pkg_classes_.end()) {
          if (const auto cit = pit->second.find(qual); cit != pit->second.end()) {
            return {CanonicalClassKey(active_pkg_name_, qual), cit->second};
          }
        }
      }
      if (env != nullptr) {
        for (const ScopeEnv* cur = env; cur != nullptr; cur = cur->parent) {
          if (const auto* r = cur->RareOrNull(); r != nullptr) {
            if (const auto sit = r->imported_sym_pkgs.find(qstr);
                sit != r->imported_sym_pkgs.end()) {
              if (const auto pit = pkg_classes_.find(sit->second); pit != pkg_classes_.end()) {
                if (const auto cit = pit->second.find(qual); cit != pit->second.end()) {
                  return {CanonicalClassKey(sit->second, qual), cit->second};
                }
              }
            }
            for (auto it = r->imported_pkgs.rbegin(); it != r->imported_pkgs.rend(); ++it) {
              if (const auto pit = pkg_classes_.find(*it); pit != pkg_classes_.end()) {
                if (const auto cit = pit->second.find(qual); cit != pit->second.end()) {
                  return {CanonicalClassKey(*it, qual), cit->second};
                }
              }
            }
          }
        }
      }
      if (const auto it = all_classes_.find(qual); it != all_classes_.end()) {
        return {it->first, it->second};
      }
      return {qual, nullptr};
    }

    // 2. Active package scope.
    if (!active_pkg_name_.empty()) {
      if (const auto pit = pkg_classes_.find(active_pkg_name_); pit != pkg_classes_.end()) {
        if (const auto cit = pit->second.find(local_name); cit != pit->second.end()) {
          return {CanonicalClassKey(active_pkg_name_, local_name), cit->second};
        }
      }
    }

    // 3. Imported packages (explicit symbol imports first, then wildcard imports).
    if (env != nullptr) {
      for (const ScopeEnv* cur = env; cur != nullptr; cur = cur->parent) {
        if (const auto* r = cur->RareOrNull(); r != nullptr) {
          if (const auto sit = r->imported_sym_pkgs.find(local_name);
              sit != r->imported_sym_pkgs.end()) {
            if (const auto pit = pkg_classes_.find(sit->second); pit != pkg_classes_.end()) {
              if (const auto cit = pit->second.find(local_name); cit != pit->second.end()) {
                return {CanonicalClassKey(sit->second, local_name), cit->second};
              }
            }
          }
          for (auto it = r->imported_pkgs.rbegin(); it != r->imported_pkgs.rend(); ++it) {
            if (const auto pit = pkg_classes_.find(*it); pit != pkg_classes_.end()) {
              if (const auto cit = pit->second.find(local_name); cit != pit->second.end()) {
                return {CanonicalClassKey(*it, local_name), cit->second};
              }
            }
          }
        }
      }
    }

    // 4. Bare unambiguous class lookup (with `$unit` fallback).
    if (const auto it = all_classes_.find(local_name); it != all_classes_.end()) {
      return {it->first, it->second};
    }
    if (const auto pit = pkg_classes_.find(""); pit != pkg_classes_.end()) {
      if (const auto cit = pit->second.find(local_name); cit != pit->second.end()) {
        return {CanonicalClassKey("", local_name), cit->second};
      }
    }
    return {local_name, nullptr};
  }

  void CollectAllClasses(const std::vector<ModuleItem>& items, std::string_view pkg_name = {}) {
    for (const ModuleItem& item : items) {
      if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
        CollectClassDeclRec(*cls, pkg_name);
      } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
        CollectAllClasses(gif->then_items, pkg_name);
        CollectAllClasses(gif->else_items, pkg_name);
      } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
        CollectAllClasses(gfor->body_items, pkg_name);
      }
    }
  }

  [[nodiscard]] Status ValidateTypeParamRestriction(const ParamDecl& p, const ResolvedType& rt,
                                                    SourceLoc err_loc) const {
    if (p.type_restriction == TypeParamRestriction::kNone) {
      return OkStatus();
    }
    auto find_cls_by_type_name = [&](std::string_view n) -> const ClassDecl* {
      const size_t hp = n.find('#');
      if (hp != std::string_view::npos) {
        n = n.substr(0, hp);
      }
      if (const auto cit = all_classes_.find(std::string(n)); cit != all_classes_.end()) {
        return cit->second;
      }
      return nullptr;
    };
    bool ok = false;
    std::string_view req_name = "type";
    switch (p.type_restriction) {
      case TypeParamRestriction::kNone:
        return OkStatus();
      case TypeParamRestriction::kEnum:
        req_name = "enum";
        ok = (rt.kind == BaseTypeKind::kEnum);
        break;
      case TypeParamRestriction::kStruct:
        req_name = "struct";
        ok = (rt.kind == BaseTypeKind::kStructPacked && !rt.is_union);
        break;
      case TypeParamRestriction::kUnion:
        req_name = "union";
        ok = (rt.kind == BaseTypeKind::kUnionPacked || rt.kind == BaseTypeKind::kUnionTagged ||
              rt.is_union);
        break;
      case TypeParamRestriction::kClass: {
        req_name = "class";
        if (rt.kind == BaseTypeKind::kNamed && !rt.type_name.empty()) {
          if (const ClassDecl* cls = find_cls_by_type_name(rt.type_name); cls != nullptr) {
            ok = !cls->is_interface_class;
          }
        }
        break;
      }
      case TypeParamRestriction::kInterfaceClass: {
        req_name = "interface class";
        if (rt.kind == BaseTypeKind::kNamed && !rt.type_name.empty()) {
          if (const ClassDecl* cls = find_cls_by_type_name(rt.type_name); cls != nullptr) {
            ok = cls->is_interface_class;
          }
        }
        break;
      }
    }
    if (!ok) {
      return EmitCodedError(
          DiagnosticCode::kElabRestrictedTypeParam,
          sv::Format("type override for restricted type parameter '{}' violates 'type {}' "
                     "constraint (IEEE 1800-2023 §6.20.3)",
                     p.name, req_name),
          err_loc);
    }
    return OkStatus();
  }

  [[nodiscard]] Status ExecuteElabSeverityTask(const ElabSeverityDecl& decl,
                                               const ScopeEnv& env) const {
    size_t start_idx = 0;
    if (decl.severity == ElabSeverityDecl::Severity::kFatal && !decl.args.empty() &&
        decl.args[0] != nullptr) {
      if (auto first_cv = EvalConst(*decl.args[0], env);
          first_cv.has_value() && std::holds_alternative<Logic4>(*first_cv)) {
        start_idx = 1;
      }
    }
    std::string msg;
    if (start_idx < decl.args.size() && decl.args[start_idx] != nullptr) {
      auto fmt_cv = EvalConst(*decl.args[start_idx], env);
      if (fmt_cv.has_value()) {
        if (const auto* s = std::get_if<std::string>(&(*fmt_cv)); s != nullptr) {
          size_t arg_i = start_idx + 1u;
          for (size_t i = 0; i < s->size(); ++i) {
            if ((*s)[i] == '%' && i + 1u < s->size()) {
              size_t j = i + 1u;
              while (j < s->size() && ((*s)[j] >= '0' && (*s)[j] <= '9')) {
                ++j;
              }
              if (j < s->size()) {
                const char spec = (*s)[j];
                if (spec == '%') {
                  msg.push_back('%');
                  i = j;
                  continue;
                }
                if (arg_i < decl.args.size() && decl.args[arg_i] != nullptr) {
                  auto av = EvalConst(*decl.args[arg_i++], env);
                  if (av.has_value()) {
                    if (const auto* lv = std::get_if<Logic4>(&(*av)); lv != nullptr) {
                      const auto u = lv->Resize(64, lv->IsSigned()).ToU64();
                      if (u.has_value()) {
                        if (spec == 'h' || spec == 'H' || spec == 'x' || spec == 'X') {
                          msg += sv::Format("{:x}", *u);
                        } else if (lv->IsSigned()) {
                          msg += std::to_string(static_cast<int64_t>(*u));
                        } else {
                          msg += std::to_string(*u);
                        }
                      }
                    } else if (const auto* sv_arg = std::get_if<std::string>(&(*av));
                               sv_arg != nullptr) {
                      msg += *sv_arg;
                    } else if (const auto* dv = std::get_if<double>(&(*av)); dv != nullptr) {
                      msg += std::to_string(*dv);
                    }
                  }
                  i = j;
                  continue;
                }
              }
            }
            msg.push_back((*s)[i]);
          }
        } else if (const auto* lv = std::get_if<Logic4>(&(*fmt_cv)); lv != nullptr) {
          if (const auto u = lv->Resize(64, lv->IsSigned()).ToU64(); u.has_value()) {
            msg = std::to_string(static_cast<int64_t>(*u));
          }
        }
      }
    }
    if (msg.empty()) {
      switch (decl.severity) {
        case ElabSeverityDecl::Severity::kFatal:
          msg = "elaboration $fatal task executed (IEEE 1800-2023 §20.11)";
          break;
        case ElabSeverityDecl::Severity::kError:
          msg = "elaboration $error task executed (IEEE 1800-2023 §20.11)";
          break;
        case ElabSeverityDecl::Severity::kWarning:
          msg = "elaboration $warning task executed (IEEE 1800-2023 §20.11)";
          break;
        case ElabSeverityDecl::Severity::kInfo:
          msg = "elaboration $info task executed (IEEE 1800-2023 §20.11)";
          break;
      }
    }
    if (decl.severity == ElabSeverityDecl::Severity::kFatal ||
        decl.severity == ElabSeverityDecl::Severity::kError) {
      return EmitCodedError(DiagnosticCode::kElabSeverityTask, std::move(msg), decl.loc);
    }
    if (decl.severity == ElabSeverityDecl::Severity::kWarning) {
      RecordElabWarning(DiagnosticCode::kElabSeverityTask, std::move(msg), decl.loc);
      return OkStatus();
    }
    if (opts_.diagnostics != nullptr) {
      Diagnostic d;
      d.severity = DiagnosticSeverity::kNote;
      d.code = DiagnosticCode::kElabSeverityTask;
      d.message = std::move(msg);
      d.span = opts_.sources != nullptr ? opts_.sources->MakeSpan(decl.loc, 1u)
                                        : DiagnosticSpan::FromSourceLoc(decl.loc, 1u);
      opts_.diagnostics->Emit(std::move(d));
    }
    return OkStatus();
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
          } else if constexpr (std::is_same_v<T, ImmediateAssertStmt> ||
                               std::is_same_v<T, WaitOrderStmt> || std::is_same_v<T, ExpectStmt>) {
            SV_RETURN_IF_ERROR(
                ValidateStmtSemantics(node.pass_stmt.get(), const_vars, ro_loop_vars));
            SV_RETURN_IF_ERROR(
                ValidateStmtSemantics(node.fail_stmt.get(), const_vars, ro_loop_vars));
          }
          return OkStatus();
        },
        s->node);
  }

  static std::string ClockExprKey(const Expr* e) {
    if (e == nullptr) {
      return {};
    }
    return std::visit(
        [&](const auto& n) -> std::string {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, IdentExpr>) {
            return n.name;
          } else if constexpr (std::is_same_v<T, MemberExpr>) {
            return ClockExprKey(n.base.get()) + "." + n.member;
          } else if constexpr (std::is_same_v<T, IndexExpr>) {
            return ClockExprKey(n.base.get()) + "[" + ClockExprKey(n.index.get()) + "]";
          } else if constexpr (std::is_same_v<T, IntLiteralExpr>) {
            return n.raw;
          } else if constexpr (std::is_same_v<T, UnaryExpr>) {
            return std::string("u") + std::to_string(static_cast<int>(n.op)) + "(" +
                   ClockExprKey(n.operand.get()) + ")";
          } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            return "(" + ClockExprKey(n.lhs.get()) + "b" + std::to_string(static_cast<int>(n.op)) +
                   ClockExprKey(n.rhs.get()) + ")";
          } else {
            return "?";
          }
        },
        e->node);
  }

  static std::string ClockEventKey(const EventControl& ev) {
    if (ev.terms.empty()) {
      return {};
    }
    std::string out;
    for (const EventTerm& it : ev.terms) {
      if (!out.empty()) {
        out.push_back(',');
      }
      out.push_back(static_cast<char>('0' + static_cast<int>(it.edge)));
      out.push_back(':');
      if (it.expr != nullptr) {
        out += ClockExprKey(it.expr.get());
      }
    }
    return out;
  }

  static std::string SeqLeadingClock(const SvaSeqExpr* s) {
    if (s == nullptr) {
      return {};
    }
    if (s->kind == SvaSeqExpr::Kind::kClocked && s->clock_event.has_value()) {
      return ClockEventKey(*s->clock_event);
    }
    if (s->kind == SvaSeqExpr::Kind::kMatchItem || s->kind == SvaSeqExpr::Kind::kRepeat) {
      return SeqLeadingClock(s->lhs.get());
    }
    if (s->kind == SvaSeqExpr::Kind::kConcat && s->lhs != nullptr) {
      return SeqLeadingClock(s->lhs.get());
    }
    return {};
  }

  static std::string SeqTrailingClock(const SvaSeqExpr* s, const std::string& cur) {
    if (s == nullptr) {
      return cur;
    }
    if (s->kind == SvaSeqExpr::Kind::kClocked && s->clock_event.has_value()) {
      return SeqTrailingClock(s->lhs.get(), ClockEventKey(*s->clock_event));
    }
    if (s->kind == SvaSeqExpr::Kind::kMatchItem || s->kind == SvaSeqExpr::Kind::kRepeat) {
      return SeqTrailingClock(s->lhs.get(), cur);
    }
    if (s->kind == SvaSeqExpr::Kind::kConcat) {
      const std::string lc = s->lhs != nullptr ? SeqTrailingClock(s->lhs.get(), cur) : cur;
      return SeqTrailingClock(s->rhs.get(), lc);
    }
    return cur;
  }

  static void CollectExprIdents(const Expr* e, std::vector<std::string>& out) {
    if (e == nullptr) {
      return;
    }
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, IdentExpr>) {
            if (node.package_scope.empty() && node.scope_chain.empty()) {
              out.push_back(node.name);
            }
          } else if constexpr (std::is_same_v<T, UnaryExpr>) {
            CollectExprIdents(node.operand.get(), out);
          } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            CollectExprIdents(node.lhs.get(), out);
            CollectExprIdents(node.rhs.get(), out);
          } else if constexpr (std::is_same_v<T, TernaryExpr>) {
            CollectExprIdents(node.cond.get(), out);
            CollectExprIdents(node.then_expr.get(), out);
            CollectExprIdents(node.else_expr.get(), out);
          } else if constexpr (std::is_same_v<T, IndexExpr>) {
            CollectExprIdents(node.base.get(), out);
            CollectExprIdents(node.index.get(), out);
          } else if constexpr (std::is_same_v<T, SliceExpr>) {
            CollectExprIdents(node.base.get(), out);
            CollectExprIdents(node.lhs.get(), out);
            CollectExprIdents(node.rhs.get(), out);
          } else if constexpr (std::is_same_v<T, MemberExpr>) {
            CollectExprIdents(node.base.get(), out);
          } else if constexpr (std::is_same_v<T, CallExpr>) {
            for (const ExprPtr& a : node.args) {
              CollectExprIdents(a.get(), out);
            }
          } else if constexpr (std::is_same_v<T, ConcatExpr>) {
            for (const ExprPtr& el : node.elements) {
              CollectExprIdents(el.get(), out);
            }
          } else if constexpr (std::is_same_v<T, CastExpr>) {
            CollectExprIdents(node.operand.get(), out);
          }
        },
        e->node);
  }

  Status CheckExprSvaLocalsAssigned(const Expr* e,
                                    const std::unordered_set<std::string>& declared_locals,
                                    const std::unordered_set<std::string>& assigned_locals,
                                    SourceLoc loc) const {
    if (e == nullptr || declared_locals.empty()) {
      return OkStatus();
    }
    std::vector<std::string> refs;
    CollectExprIdents(e, refs);
    for (const std::string& nm : refs) {
      if (declared_locals.contains(nm) && !assigned_locals.contains(nm)) {
        SV_RETURN_IF_ERROR(EmitTier2Error(
            sv::Format(
                "SVA local variable '{}' is read before being assigned (IEEE 1800-2023 §16.10)",
                nm),
            e->loc.IsKnown() ? e->loc : loc));
      }
    }
    return OkStatus();
  }

  Status ValidateSvaSeqSemantics(const SvaSeqExpr* s, const std::string& cur_clk,
                                 const std::unordered_set<std::string>& declared_locals,
                                 const std::unordered_set<std::string>& formal_args,
                                 std::unordered_set<std::string>& assigned_locals,
                                 bool check_match_targets) const {
    if (s == nullptr) {
      return OkStatus();
    }
    switch (s->kind) {
      case SvaSeqExpr::Kind::kBool:
        return CheckExprSvaLocalsAssigned(s->expr.get(), declared_locals, assigned_locals, s->loc);
      case SvaSeqExpr::Kind::kClocked: {
        const std::string next_clk =
            s->clock_event.has_value() ? ClockEventKey(*s->clock_event) : cur_clk;
        return ValidateSvaSeqSemantics(s->lhs.get(), next_clk, declared_locals, formal_args,
                                       assigned_locals, check_match_targets);
      }
      case SvaSeqExpr::Kind::kMatchItem: {
        SV_RETURN_IF_ERROR(ValidateSvaSeqSemantics(s->lhs.get(), cur_clk, declared_locals,
                                                   formal_args, assigned_locals,
                                                   check_match_targets));
        for (const SvaLocalAssignAst& ma : s->match_items) {
          if (check_match_targets && !declared_locals.contains(ma.var_name) &&
              !formal_args.contains(ma.var_name)) {
            SV_RETURN_IF_ERROR(EmitTier2Error(
                sv::Format("SVA match-item target '{}' is not a declared SVA local variable "
                           "(IEEE 1800-2023 §16.10)",
                           ma.var_name),
                ma.loc));
          }
          if (ma.compound_op.has_value() && declared_locals.contains(ma.var_name) &&
              !assigned_locals.contains(ma.var_name)) {
            SV_RETURN_IF_ERROR(EmitTier2Error(
                sv::Format("SVA local variable '{}' is read before being assigned (IEEE 1800-2023 "
                           "§16.10)",
                           ma.var_name),
                ma.loc));
          }
          SV_RETURN_IF_ERROR(
              CheckExprSvaLocalsAssigned(ma.rhs.get(), declared_locals, assigned_locals, ma.loc));
          assigned_locals.insert(ma.var_name);
        }
        for (const ExprPtr& call : s->match_calls) {
          SV_RETURN_IF_ERROR(
              CheckExprSvaLocalsAssigned(call.get(), declared_locals, assigned_locals, s->loc));
        }
        return OkStatus();
      }
      case SvaSeqExpr::Kind::kConcat: {
        std::string eff_clk = cur_clk;
        if (s->lhs != nullptr) {
          SV_RETURN_IF_ERROR(ValidateSvaSeqSemantics(s->lhs.get(), cur_clk, declared_locals,
                                                     formal_args, assigned_locals,
                                                     check_match_targets));
          eff_clk = SeqTrailingClock(s->lhs.get(), cur_clk);
          const std::string rhs_clk = SeqLeadingClock(s->rhs.get());
          if (!eff_clk.empty() && !rhs_clk.empty() && eff_clk != rhs_clk) {
            if (s->min_val != 1u || s->max_val != 1u) {
              SV_RETURN_IF_ERROR(EmitTier2Error(
                  sv::Format("multi-clock sequence concatenation requires '##1' between distinct "
                             "clocks, not '##[{}..{}]' (IEEE 1800-2023 §16.13.1)",
                             s->min_val, s->max_val),
                  s->loc));
            }
          }
        }
        return ValidateSvaSeqSemantics(s->rhs.get(), eff_clk, declared_locals, formal_args,
                                       assigned_locals, check_match_targets);
      }
      case SvaSeqExpr::Kind::kRepeat: {
        auto copy = assigned_locals;
        SV_RETURN_IF_ERROR(ValidateSvaSeqSemantics(s->lhs.get(), cur_clk, declared_locals,
                                                   formal_args, copy, check_match_targets));
        if (s->min_val > 0u) {
          assigned_locals = std::move(copy);
        }
        return OkStatus();
      }
      case SvaSeqExpr::Kind::kThroughout:
        SV_RETURN_IF_ERROR(
            CheckExprSvaLocalsAssigned(s->expr.get(), declared_locals, assigned_locals, s->loc));
        return ValidateSvaSeqSemantics(s->rhs.get(), cur_clk, declared_locals, formal_args,
                                       assigned_locals, check_match_targets);
      case SvaSeqExpr::Kind::kIntersect:
      case SvaSeqExpr::Kind::kWithin: {
        const std::string ca =
            SeqLeadingClock(s->lhs.get()).empty() ? cur_clk : SeqLeadingClock(s->lhs.get());
        const std::string cb =
            SeqLeadingClock(s->rhs.get()).empty() ? cur_clk : SeqLeadingClock(s->rhs.get());
        if (!ca.empty() && !cb.empty() && ca != cb) {
          SV_RETURN_IF_ERROR(EmitTier2Error(
              "sequence operator cannot combine differently clocked sequences (IEEE 1800-2023 "
              "§16.13.1)",
              s->loc));
        }
        auto fa = assigned_locals;
        auto fb = assigned_locals;
        SV_RETURN_IF_ERROR(ValidateSvaSeqSemantics(s->lhs.get(), cur_clk, declared_locals,
                                                   formal_args, fa, check_match_targets));
        SV_RETURN_IF_ERROR(ValidateSvaSeqSemantics(s->rhs.get(), cur_clk, declared_locals,
                                                   formal_args, fb, check_match_targets));
        assigned_locals.insert(fa.begin(), fa.end());
        assigned_locals.insert(fb.begin(), fb.end());
        return OkStatus();
      }
      case SvaSeqExpr::Kind::kAnd: {
        auto fa = assigned_locals;
        auto fb = assigned_locals;
        SV_RETURN_IF_ERROR(ValidateSvaSeqSemantics(s->lhs.get(), cur_clk, declared_locals,
                                                   formal_args, fa, check_match_targets));
        SV_RETURN_IF_ERROR(ValidateSvaSeqSemantics(s->rhs.get(), cur_clk, declared_locals,
                                                   formal_args, fb, check_match_targets));
        assigned_locals.insert(fa.begin(), fa.end());
        assigned_locals.insert(fb.begin(), fb.end());
        return OkStatus();
      }
      case SvaSeqExpr::Kind::kOr: {
        auto fa = assigned_locals;
        auto fb = assigned_locals;
        SV_RETURN_IF_ERROR(ValidateSvaSeqSemantics(s->lhs.get(), cur_clk, declared_locals,
                                                   formal_args, fa, check_match_targets));
        SV_RETURN_IF_ERROR(ValidateSvaSeqSemantics(s->rhs.get(), cur_clk, declared_locals,
                                                   formal_args, fb, check_match_targets));
        std::unordered_set<std::string> inter;
        for (const std::string& nm : fa) {
          if (fb.contains(nm)) {
            inter.insert(nm);
          }
        }
        assigned_locals = std::move(inter);
        return OkStatus();
      }
    }
    return OkStatus();
  }

  Status ValidateSvaPropSemantics(const SvaPropExpr* p, const std::string& cur_clk,
                                  const std::unordered_set<std::string>& declared_locals,
                                  const std::unordered_set<std::string>& formal_args,
                                  const std::unordered_set<std::string>& assigned_locals,
                                  bool check_match_targets) const {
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
    if (p->kind == SvaPropExpr::Kind::kClocked) {
      const std::string next_clk =
          p->clock_event.has_value() ? ClockEventKey(*p->clock_event) : cur_clk;
      return ValidateSvaPropSemantics(p->lhs.get(), next_clk, declared_locals, formal_args,
                                      assigned_locals, check_match_targets);
    }
    if (p->kind == SvaPropExpr::Kind::kSequence) {
      auto local_flow = assigned_locals;
      return ValidateSvaSeqSemantics(p->seq.get(), cur_clk, declared_locals, formal_args,
                                     local_flow, check_match_targets);
    }
    if (p->kind == SvaPropExpr::Kind::kOverlapImpl ||
        p->kind == SvaPropExpr::Kind::kNonOverlapImpl) {
      auto mid_flow = assigned_locals;
      SV_RETURN_IF_ERROR(ValidateSvaSeqSemantics(p->seq.get(), cur_clk, declared_locals,
                                                 formal_args, mid_flow, check_match_targets));
      const std::string next_clk = SeqTrailingClock(p->seq.get(), cur_clk);
      return ValidateSvaPropSemantics(p->rhs.get(), next_clk, declared_locals, formal_args,
                                      mid_flow, check_match_targets);
    }
    if (p->cond != nullptr) {
      SV_RETURN_IF_ERROR(
          CheckExprSvaLocalsAssigned(p->cond.get(), declared_locals, assigned_locals, p->loc));
    }
    SV_RETURN_IF_ERROR(ValidateSvaPropSemantics(p->lhs.get(), cur_clk, declared_locals, formal_args,
                                                assigned_locals, check_match_targets));
    SV_RETURN_IF_ERROR(ValidateSvaPropSemantics(p->rhs.get(), cur_clk, declared_locals, formal_args,
                                                assigned_locals, check_match_targets));
    return OkStatus();
  }

  Status ValidateTier2Semantics(
      const ElaboratedInstance& inst,
      std::unordered_set<const CanonicalInstanceBody*>& validated_bodies) const {
    const CanonicalInstanceBody* body_ptr = inst.canonical_body.get();
    const bool skip_local = (body_ptr != nullptr && validated_bodies.contains(body_ptr));
    if (!skip_local) {
      const size_t errs_before =
          (opts_.diagnostics != nullptr) ? opts_.diagnostics->ErrorCount() : 0u;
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
      for (const ElaboratedSignal& sig : inst.Signals()) {
        if (is_2state_net(sig.type)) {
          SV_RETURN_IF_ERROR(EmitTier2Error(
              sv::Format("net '{}' cannot have a 2-state data type", sig.name), sig.loc));
        }
      }
      for (const ElaboratedSignal& port : inst.Ports()) {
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
      for (const ProcessDecl* proc : inst.Processes()) {
        if (proc != nullptr) {
          SV_RETURN_IF_ERROR(ValidateStmtSemantics(proc->body.get(), mod_const_vars, empty_ro));
        }
      }
      for (const SubprogramDecl* sub : inst.Subprograms()) {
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

      // 3. IEEE 1800-2023 §16.10–§16.13: SVA local variables, match items, multi-clock rules,
      // and bounded range checks on `s_always` / weak `eventually`.
      const std::unordered_set<std::string> empty_sva_set;
      for (const ConcurrentAssertDecl* ca : inst.ConcurrentAsserts()) {
        if (ca != nullptr) {
          const std::string clk0 = ca->prop.clock_event.has_value()
                                       ? ClockEventKey(*ca->prop.clock_event)
                                       : std::string{};
          SV_RETURN_IF_ERROR(ValidateSvaPropSemantics(ca->prop.root_prop.get(), clk0, empty_sva_set,
                                                      empty_sva_set, empty_sva_set,
                                                      /*check_match_targets=*/false));
        }
      }
      for (const SvaNamedDecl* sd : inst.SvaDecls()) {
        if (sd == nullptr) {
          continue;
        }
        std::unordered_set<std::string> decl_locals;
        std::unordered_set<std::string> init_locals;
        std::unordered_set<std::string> formal_set(sd->formal_args.begin(), sd->formal_args.end());
        for (const VarDecl& lv : sd->local_vars) {
          decl_locals.insert(lv.name);
          if (lv.init != nullptr) {
            init_locals.insert(lv.name);
          }
        }
        const std::string clk0 =
            sd->body.clock_event.has_value() ? ClockEventKey(*sd->body.clock_event) : std::string{};
        if (sd->is_sequence) {
          auto flow = init_locals;
          SV_RETURN_IF_ERROR(ValidateSvaSeqSemantics(sd->body.root_seq.get(), clk0, decl_locals,
                                                     formal_set, flow,
                                                     /*check_match_targets=*/true));
        } else {
          SV_RETURN_IF_ERROR(ValidateSvaPropSemantics(sd->body.root_prop.get(), clk0, decl_locals,
                                                      formal_set, init_locals,
                                                      /*check_match_targets=*/true));
        }
      }

      if (body_ptr != nullptr &&
          (opts_.diagnostics == nullptr || opts_.diagnostics->ErrorCount() == errs_before)) {
        validated_bodies.insert(body_ptr);
      }
    }

    for (const ElaboratedInstance& child : inst.children) {
      SV_RETURN_IF_ERROR(ValidateTier2Semantics(child, validated_bodies));
    }
    return OkStatus();
  }

  // ===========================================================================
  // Clause 33 `config` Binding & §23.10.1 Hierarchical `defparam` Helpers
  // ===========================================================================

  static std::string SubstituteBindPathParams(const std::string& raw, const ScopeEnv& env) {
    if (raw.find('[') == std::string::npos) {
      return raw;
    }
    std::string out;
    out.reserve(raw.size());
    size_t i = 0;
    while (i < raw.size()) {
      if (raw[i] == '[') {
        const size_t close = raw.find(']', i + 1u);
        if (close != std::string::npos) {
          const std::string inner = raw.substr(i + 1u, close - i - 1u);
          if (const ConstValue* pv = env.FindParam(inner); pv != nullptr) {
            if (const auto* lv = std::get_if<Logic4>(pv); lv != nullptr) {
              const auto iv = static_cast<int64_t>(lv->Resize(64, true).ToU64().value_or(0));
              out.push_back('[');
              out += std::to_string(iv);
              out.push_back(']');
              i = close + 1u;
              continue;
            }
          }
        }
      }
      out.push_back(raw[i++]);
    }
    return out;
  }

  [[nodiscard]] const ModuleDecl* LookupModuleInLib(const std::string& lib,
                                                    const std::string& cell) const {
    if (!lib.empty()) {
      const std::string lkey = lib + '\0' + cell;
      if (const auto it = modules_by_lib_.find(lkey); it != modules_by_lib_.end()) {
        return it->second;
      }
      if (lib == "work") {
        if (const auto it = modules_.find(cell); it != modules_.end()) {
          return it->second;
        }
      }
      return nullptr;
    }
    if (!liblist_stack_.empty()) {
      for (const std::string& l : liblist_stack_.back()) {
        const std::string lkey = l + '\0' + cell;
        if (const auto it = modules_by_lib_.find(lkey); it != modules_by_lib_.end()) {
          return it->second;
        }
      }
    }
    if (const auto it = modules_.find(cell); it != modules_.end()) {
      return it->second;
    }
    return nullptr;
  }

  [[nodiscard]] const ModuleDecl* LookupModuleInLiblist(const std::vector<std::string>& libs,
                                                        const std::string& cell) const {
    for (const std::string& l : libs) {
      const std::string lkey = l + '\0' + cell;
      if (const auto it = modules_by_lib_.find(lkey); it != modules_by_lib_.end()) {
        return it->second;
      }
    }
    return nullptr;
  }

  Result<const ModuleDecl*> ResolveConfigChildModule(
      const std::string& cpath, const std::string& orig_mod_name, const ModuleDecl* fallback_mod,
      std::optional<std::vector<std::string>>* out_child_liblist = nullptr) {
    if (active_config_ == nullptr) {
      return fallback_mod;
    }
    // IEEE 1800-2023 §33.4.1 precedence:
    //   1. `instance <path> use [lib.]<cell>`
    //   2. `instance <path> liblist <libs...>` (also inherited by subtree)
    //   3. `cell [lib.]<cell> use [lib.]<cell>`
    //   4. `cell [lib.]<cell> liblist <libs...>`
    //   5. Active inherited / `default liblist`
    if (const auto iit = instance_use_rules_.find(cpath); iit != instance_use_rules_.end()) {
      const ConfigRuleDecl* rule = iit->second;
      if (!rule->use_cell.empty()) {
        const ModuleDecl* found = LookupModuleInLib(rule->use_lib, rule->use_cell);
        if (found == nullptr) {
          const Error err =
              Error::Make(ErrorCode::kElaboration,
                          sv::Format("config '{}' cannot bind '{}' to unknown cell '{}' "
                                     "(IEEE 1800-2023 Clause 33)",
                                     active_config_->name, cpath, rule->use_cell),
                          rule->loc);
          if (Recovering()) {
            if (reported_config_rules_.insert(rule).second) {
              RecordElabError(DiagnosticCode::kElabConfigBinding, err,
                              static_cast<uint32_t>(rule->use_cell.size()));
            }
            return fallback_mod;
          }
          return std::unexpected(err);
        }
        return found;
      }
    }
    if (const auto ill = instance_liblist_rules_.find(cpath);
        ill != instance_liblist_rules_.end()) {
      if (out_child_liblist != nullptr) {
        *out_child_liblist = ill->second->liblist;
      }
      if (const ModuleDecl* found = LookupModuleInLiblist(ill->second->liblist, orig_mod_name);
          found != nullptr) {
        return found;
      }
      return fallback_mod;
    }
    if (const auto cit = cell_use_rules_.find(orig_mod_name); cit != cell_use_rules_.end()) {
      const ConfigRuleDecl* rule = cit->second;
      if (!rule->use_cell.empty()) {
        const ModuleDecl* found = LookupModuleInLib(rule->use_lib, rule->use_cell);
        if (found == nullptr) {
          const Error err =
              Error::Make(ErrorCode::kElaboration,
                          sv::Format("config '{}' cannot bind '{}' to unknown cell '{}' "
                                     "(IEEE 1800-2023 Clause 33)",
                                     active_config_->name, cpath, rule->use_cell),
                          rule->loc);
          if (Recovering()) {
            if (reported_config_rules_.insert(rule).second) {
              RecordElabError(DiagnosticCode::kElabConfigBinding, err,
                              static_cast<uint32_t>(rule->use_cell.size()));
            }
            return fallback_mod;
          }
          return std::unexpected(err);
        }
        return found;
      }
    }
    if (const auto cll = cell_liblist_rules_.find(orig_mod_name);
        cll != cell_liblist_rules_.end()) {
      if (const ModuleDecl* found = LookupModuleInLiblist(cll->second->liblist, orig_mod_name);
          found != nullptr) {
        return found;
      }
    }
    if (!liblist_stack_.empty() && !liblist_stack_.back().empty()) {
      if (const ModuleDecl* found = LookupModuleInLiblist(liblist_stack_.back(), orig_mod_name);
          found != nullptr) {
        return found;
      }
    }
    return fallback_mod;
  }

  Status ValidateUnappliedConfigRules() {
    if (active_config_ == nullptr) {
      return OkStatus();
    }
    for (const ConfigRuleDecl& rule : active_config_->rules) {
      if ((rule.kind != ConfigRuleDecl::Kind::kInstanceUse &&
           rule.kind != ConfigRuleDecl::Kind::kCellUse) ||
          rule.use_cell.empty()) {
        continue;
      }
      if (LookupModuleInLib(rule.use_lib, rule.use_cell) != nullptr) {
        continue;
      }
      if (!reported_config_rules_.insert(&rule).second) {
        continue;
      }
      const Error err =
          Error::Make(ErrorCode::kElaboration,
                      sv::Format("config '{}' rule for '{}' references unknown cell '{}' "
                                 "(IEEE 1800-2023 Clause 33)",
                                 active_config_->name, rule.target, rule.use_cell),
                      rule.loc);
      if (Recovering()) {
        RecordElabError(DiagnosticCode::kElabConfigBinding, err,
                        static_cast<uint32_t>(rule.use_cell.size()));
      } else {
        return std::unexpected(err);
      }
    }
    return OkStatus();
  }

  struct ParentPortBindingIndex {
    bool initialized = false;
    std::unordered_map<std::string_view, const ElaboratedSignal*> sig_by_name;
    std::unordered_map<std::string_view, const ElaboratedSignal*> port_by_name;
    std::unordered_set<std::string_view> iface_array_names;
    std::unordered_map<std::string_view, const InstanceArrayInfo*> inst_array_by_base;
    std::unordered_set<std::string> iface_child_names;

    void EnsureInitialized(const ElaboratedInstance& parent) {
      if (initialized) {
        return;
      }
      initialized = true;
      sig_by_name.reserve(parent.Signals().size());
      for (const ElaboratedSignal& s : parent.Signals()) {
        sig_by_name.emplace(s.name, &s);
      }
      port_by_name.reserve(parent.Ports().size());
      for (const ElaboratedSignal& p : parent.Ports()) {
        port_by_name.emplace(p.name, &p);
      }
      if (!parent.InstanceArrays().empty()) {
        inst_array_by_base.reserve(parent.InstanceArrays().size());
        for (const InstanceArrayInfo& arr : parent.InstanceArrays()) {
          inst_array_by_base.emplace(arr.base_name, &arr);
          if (arr.is_interface) {
            iface_array_names.insert(arr.base_name);
          }
        }
      }
    }

    void RecordChild(const ElaboratedInstance& ch) {
      if (!ch.is_interface) {
        return;
      }
      iface_child_names.insert(ch.inst_name);
      size_t br = ch.inst_name.find('[');
      while (br != std::string::npos) {
        iface_child_names.insert(ch.inst_name.substr(0, br));
        br = ch.inst_name.find('[', br + 1u);
      }
    }

    [[nodiscard]] const ElaboratedSignal* FindSignalOrPort(std::string_view name,
                                                           std::string_view gp) const {
      std::string_view cur_gp = gp;
      std::string key_buf;
      for (;;) {
        std::string_view key = name;
        if (!cur_gp.empty()) {
          key_buf.clear();
          key_buf.reserve(cur_gp.size() + 1u + name.size());
          key_buf.append(cur_gp);
          key_buf.push_back('.');
          key_buf.append(name);
          key = key_buf;
        }
        if (const auto sit = sig_by_name.find(key); sit != sig_by_name.end()) {
          return sit->second;
        }
        if (const auto pit = port_by_name.find(key); pit != port_by_name.end()) {
          return pit->second;
        }
        if (cur_gp.empty()) {
          break;
        }
        const size_t dot = cur_gp.rfind('.');
        cur_gp = (dot == std::string_view::npos) ? std::string_view{} : cur_gp.substr(0, dot);
      }
      return nullptr;
    }

    [[nodiscard]] bool IsInterface(std::string_view name) const {
      if (iface_array_names.contains(name)) {
        return true;
      }
      if (!iface_child_names.empty() && iface_child_names.contains(std::string(name))) {
        return true;
      }
      return false;
    }

    [[nodiscard]] const InstanceArrayInfo* FindInstanceArray(std::string_view base_name) const {
      if (const auto it = inst_array_by_base.find(base_name); it != inst_array_by_base.end()) {
        return it->second;
      }
      return nullptr;
    }
  };

  Status PopulateAndValidatePortBindings(const ElaboratedInstance& parent,
                                         ElaboratedInstance& child,
                                         ParentPortBindingIndex& parent_index) {
    if (child.inst_ast == nullptr || child.decl == nullptr || child.decl->is_primitive ||
        child.is_interface || child.is_checker || child.Ports().empty()) {
      return OkStatus();
    }
    parent_index.EnsureInitialized(parent);

    const std::string_view gen_prefix =
        (child.gen_ctx != nullptr) ? std::string_view(child.gen_ctx->prefix) : std::string_view{};

    // Compute instance-array position from right (IEEE 1800-2023 §23.3.3.5: rightmost gets LSB
    // slice).
    std::optional<uint32_t> pos_from_right;
    if (child.array_elem_index.has_value() && child.array_total_elems > 1u) {
      const int32_t idx = *child.array_elem_index;
      std::string_view base_name = child.inst_name;
      if (const size_t br = base_name.rfind('['); br != std::string_view::npos) {
        base_name = base_name.substr(0, br);
      }
      if (const InstanceArrayInfo* arr = parent_index.FindInstanceArray(base_name);
          arr != nullptr) {
        pos_from_right = static_cast<uint32_t>(arr->left >= arr->right ? (idx - arr->right)
                                                                       : (arr->right - idx));
      } else {
        pos_from_right = static_cast<uint32_t>(idx >= 0 ? idx : 0);
      }
    }

    const auto& conns = child.inst_ast->port_conns;
    const NamedConn* wildcard_conn = nullptr;
    const bool use_conn_index = (conns.size() > 8u);
    std::unordered_map<std::string_view, size_t> named_conn_idx;
    std::vector<size_t> pos_conn_idx;
    if (use_conn_index) {
      named_conn_idx.reserve(conns.size());
      for (size_t i = 0; i < conns.size(); ++i) {
        const NamedConn& nc = conns[i];
        if (nc.is_wildcard) {
          if (wildcard_conn == nullptr) {
            wildcard_conn = &nc;
          }
          continue;
        }
        if (!nc.port_name.empty()) {
          named_conn_idx.emplace(nc.port_name, i);
        } else {
          pos_conn_idx.push_back(i);
        }
      }
    } else {
      for (const NamedConn& nc : conns) {
        if (nc.is_wildcard) {
          wildcard_conn = &nc;
          break;
        }
      }
    }

    for (size_t pidx = 0; pidx < child.Ports().size(); ++pidx) {
      const ElaboratedSignal& port = child.Ports()[pidx];
      const NamedConn* matched = nullptr;
      if (use_conn_index) {
        size_t best_idx = conns.size();
        if (const auto nit = named_conn_idx.find(port.name); nit != named_conn_idx.end()) {
          best_idx = nit->second;
        }
        if (pidx < pos_conn_idx.size() && pos_conn_idx[pidx] < best_idx) {
          best_idx = pos_conn_idx[pidx];
        }
        if (best_idx < conns.size()) {
          matched = &conns[best_idx];
        }
      } else {
        size_t pos_cursor = 0;
        for (const NamedConn& nc : conns) {
          if (nc.is_wildcard) {
            continue;
          }
          if (!nc.port_name.empty()) {
            if (nc.port_name == port.name) {
              matched = &nc;
              break;
            }
          } else {
            if (pos_cursor == pidx) {
              matched = &nc;
              break;
            }
            ++pos_cursor;
          }
        }
      }
      if (matched == nullptr) {
        matched = wildcard_conn;
      }
      if (matched == nullptr || matched->is_unconnected) {
        continue;
      }

      ElaboratedPortBinding binding;
      binding.port_name = port.name;
      binding.port_dir = port.port_dir;
      const bool is_implicit_named = !matched->is_wildcard && !matched->port_name.empty() &&
                                     !matched->is_unconnected && matched->expr == nullptr;
      binding.is_implicit = matched->is_wildcard || is_implicit_named;

      const ElaboratedSignal* psig = nullptr;
      const Expr* expr = matched->expr.get();
      if (binding.is_implicit) {
        psig = parent_index.FindSignalOrPort(port.name, gen_prefix);
        if (psig != nullptr) {
          binding.parent_signal_name = psig->name;
        } else if (is_implicit_named && !parent_index.IsInterface(port.name) &&
                   port.type.kind != BaseTypeKind::kVirtualInterface &&
                   port.type.kind != BaseTypeKind::kNamed) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              sv::Format("undeclared identifier '{}' in implicit port connection (IEEE §23.3.2.3)",
                         port.name),
              child.inst_ast->loc));
        }
      } else if (expr != nullptr) {
        if (const auto* id = std::get_if<IdentExpr>(&expr->node);
            id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
          psig = parent_index.FindSignalOrPort(id->name, gen_prefix);
          if (psig != nullptr) {
            binding.parent_signal_name = psig->name;
          }
        }
      }

      const bool is_non_lvalue_expr =
          (expr != nullptr) && (std::holds_alternative<IntLiteralExpr>(expr->node) ||
                                std::holds_alternative<RealLiteralExpr>(expr->node) ||
                                std::holds_alternative<StringLiteralExpr>(expr->node) ||
                                std::holds_alternative<BinaryExpr>(expr->node) ||
                                std::holds_alternative<UnaryExpr>(expr->node) ||
                                std::holds_alternative<TernaryExpr>(expr->node) ||
                                std::holds_alternative<CallExpr>(expr->node));

      const SourceLoc err_loc =
          (expr != nullptr && expr->loc.IsKnown()) ? expr->loc : child.inst_ast->loc;

      if (port.port_dir == PortDir::kInout) {
        if (is_non_lvalue_expr && !opts_.vcs_compat) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              sv::Format("inout port '{}' cannot be connected to a non-lvalue expression "
                         "(IEEE 1800-2023 §23.3.3.3)",
                         port.name),
              err_loc));
        }
        if (psig != nullptr) {
          const bool p_is_net = (psig->type.net_kind != NetKind::kNone);
          if (p_is_net) {
            binding.is_collapsed_inout = true;
          } else if (psig->type.is_packed && psig->port_dir != PortDir::kInout &&
                     psig->port_dir != PortDir::kRef) {
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration,
                            sv::Format("inout port '{}' must connect to a net, not variable '{}' "
                                       "(IEEE 1800-2023 §23.3.3.3)",
                                       port.name, psig->name),
                            err_loc));
          }
        }
      } else if (port.port_dir == PortDir::kRef) {
        if (is_non_lvalue_expr) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration,
                          sv::Format("ref port '{}' must connect to a variable, not an expression "
                                     "(IEEE 1800-2023 §23.3.3.1)",
                                     port.name),
                          err_loc));
        }
        if (psig != nullptr) {
          const bool p_is_net = (psig->type.net_kind != NetKind::kNone);
          if (p_is_net) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration,
                sv::Format("ref port '{}' cannot connect to net '{}' (IEEE 1800-2023 §23.3.3.1)",
                           port.name, psig->name),
                err_loc));
          }
          binding.is_ref_alias = true;
          if (!pos_from_right.has_value() && port.type.is_packed && psig->type.is_packed &&
              port.type.width > 0u && psig->type.width > 0u &&
              (port.type.width != psig->type.width ||
               port.type.is_signed != psig->type.is_signed)) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration,
                sv::Format("ref port '{}' requires an equivalent data type to actual '{}' "
                           "(IEEE 1800-2023 §23.3.3.1)",
                           port.name, psig->name),
                err_loc));
          }
        }
      }

      if (pos_from_right.has_value() && psig != nullptr && port.type.is_packed &&
          psig->type.is_packed && port.type.width > 0u && psig->type.width > 0u) {
        const uint32_t pw = port.type.width;
        const uint32_t aw = psig->type.width;
        const uint32_t n = child.array_total_elems;
        if (aw == pw) {
          binding.is_array_scalar_fanout = true;
          binding.array_slice_width = pw;
        } else if (aw == n * pw) {
          binding.array_slice_lsb = (*pos_from_right) * pw;
          binding.array_slice_width = pw;
        } else {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              sv::Format("port '{}' width ({}) is incompatible with connection width ({}) on "
                         "{}-element instance array (IEEE 1800-2023 §23.3.3.5)",
                         port.name, pw, aw, n),
              err_loc));
        }
      }

      child.port_bindings.push_back(std::move(binding));
    }
    return OkStatus();
  }

  void PreCollectRootDefparams(const std::vector<const ModuleDecl*>& tops,
                               const std::unordered_map<std::string, ConstValue>& top_overrides) {
    ScopeEnv root_env;
    root_env.parent = &unit_scope_;
    for (const auto& [k, v] : top_overrides) {
      root_env.params.insert_or_assign(k, v);
    }
    for (const ModuleDecl* top : tops) {
      for (const ModuleItem& item : top->items) {
        const auto* dp = std::get_if<DefparamDecl>(&item.node);
        if (dp == nullptr) {
          continue;
        }
        for (const DefparamOverride& ov : dp->overrides) {
          if (ov.value == nullptr) {
            continue;
          }
          const size_t last_dot = ov.target_path.rfind('.');
          if (last_dot == std::string::npos || last_dot + 1u >= ov.target_path.size()) {
            continue;
          }
          const std::string target_inst = ov.target_path.substr(0, last_dot);
          const std::string param_name = ov.target_path.substr(last_dot + 1u);
          const size_t first_dot = target_inst.find('.');
          std::string_view first_seg = (first_dot == std::string::npos)
                                           ? std::string_view(target_inst)
                                           : std::string_view(target_inst).substr(0, first_dot);
          if (const size_t br = first_seg.find('['); br != std::string_view::npos) {
            first_seg = first_seg.substr(0, br);
          }
          if (!root_names_.contains(std::string(first_seg))) {
            continue;
          }
          if (auto val = EvalConst(*ov.value, root_env); val.has_value()) {
            defparams_by_inst_[target_inst].insert_or_assign(param_name, std::move(*val));
          }
        }
      }
    }
  }

  ConstValue CastParamOverrideToDeclaredType(const ParamDecl& param, const ConstValue& raw_val,
                                             ScopeEnv& env) {
    ConstValue cv = raw_val;
    if (std::holds_alternative<UnboundedConst>(cv)) {
      return cv;
    }

    if (param.type.kind == BaseTypeKind::kString) {
      if (const auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
        return ConstValue{detail::UnpackLogic4ToStringElab(*lv)};
      }
      return cv;
    }

    auto cast_to_real = [&]() -> ConstValue {
      if (const auto dv = ConstValueToDoubleElab(cv); dv.has_value()) {
        return ConstValue{*dv};
      }
      if (const auto* sv = std::get_if<std::string>(&cv); sv != nullptr) {
        char* end = nullptr;
        const double parsed = std::strtod(sv->c_str(), &end);
        if (end != nullptr && end != sv->c_str() && *end == '\0') {
          return ConstValue{parsed};
        }
      }
      return cv;
    };

    if (param.type.kind == BaseTypeKind::kReal) {
      return cast_to_real();
    }

    if (param.type.kind == BaseTypeKind::kLogic && param.type.packed_dims.empty()) {
      if (param.type.is_signed || param.type.explicit_unsigned) {
        if (auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
          return ConstValue{lv->Resize(lv->Width(), param.type.is_signed)};
        }
      }
      return cv;
    }

    if (auto rt = ResolveType(param.type, env); rt.has_value()) {
      if (rt->kind == BaseTypeKind::kString) {
        if (const auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
          return ConstValue{detail::UnpackLogic4ToStringElab(*lv)};
        }
        return cv;
      }
      if (rt->kind == BaseTypeKind::kReal) {
        return cast_to_real();
      }
      if (!param.type.packed_dims.empty() || !rt->packed_dims.empty() ||
          !rt->struct_fields.empty() || rt->packed_elem_width > 0u ||
          rt->kind == BaseTypeKind::kEnum || rt->kind == BaseTypeKind::kNamed ||
          !rt->unpacked_dims.empty()) {
        env.ParamTypes().insert_or_assign(param.name, *rt);
      }
      if (rt->is_packed && rt->width > 0u) {
        if (const auto* dv = std::get_if<double>(&cv); dv != nullptr) {
          int64_t rounded = 0;
          if (std::isfinite(*dv)) {
            constexpr double kMinI64 = static_cast<double>(std::numeric_limits<int64_t>::min());
            constexpr double kMaxI64 = static_cast<double>(std::numeric_limits<int64_t>::max());
            if (*dv >= kMinI64 && *dv < kMaxI64) {
              rounded = static_cast<int64_t>(std::llround(*dv));
            } else if (*dv < kMinI64) {
              rounded = std::numeric_limits<int64_t>::min();
            } else {
              rounded = std::numeric_limits<int64_t>::max();
            }
          }
          cv = Logic4::FromI64(rt->width, rounded, rt->is_signed);
        }
        if (const auto* sv = std::get_if<std::string>(&cv); sv != nullptr) {
          cv = PackStringLiteralToLogic4Elab(*sv);
        }
        if (auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
          Logic4 sized = lv->Resize(rt->width, lv->IsSigned()).Resize(rt->width, rt->is_signed);
          if (!rt->four_state) {
            sized = sized.ToTwoState();
          }
          cv = std::move(sized);
        }
      }
    }
    return cv;
  }

  void InsertDefparamIfNotCliOverridden(const std::string& inst_path, const std::string& param_name,
                                        const ConstValue& value) {
    if (cli_hier_override_keys_.contains(sv::Format("{}.{}", inst_path, param_name))) {
      return;
    }
    defparams_by_inst_[inst_path].insert_or_assign(param_name, value);
  }

  void RegisterDefparam(const CanonicalDefparam& dp, const std::string& enclosing_full_path,
                        const std::vector<CanonicalChildSpec>& sibling_specs) {
    if (Recovering()) {
      const uint64_t loc_key = (static_cast<uint64_t>(dp.loc.file) << 40u) ^
                               (static_cast<uint64_t>(dp.loc.line) << 16u) ^
                               static_cast<uint64_t>(dp.loc.column);
      if (emitted_defparam_locs_.insert(loc_key).second) {
        RecordElabWarning(
            DiagnosticCode::kWarnDefparamDeprecated,
            sv::Format("'defparam' statement targeting '{}' is deprecated; use parameter value "
                       "assignment '#(...)' instead (IEEE 1800-2023 §23.10.1)",
                       dp.target_path),
            dp.loc, static_cast<uint32_t>(dp.target_path.size()));
      }
    }
    const size_t last_dot = dp.target_path.rfind('.');
    if (last_dot == std::string::npos || last_dot + 1u >= dp.target_path.size()) {
      return;
    }
    const std::string target_inst_raw = dp.target_path.substr(0, last_dot);
    const std::string param_name = dp.target_path.substr(last_dot + 1u);

    const size_t first_dot = target_inst_raw.find('.');
    std::string_view first_seg = (first_dot == std::string::npos)
                                     ? std::string_view(target_inst_raw)
                                     : std::string_view(target_inst_raw).substr(0, first_dot);
    if (const size_t br = first_seg.find('['); br != std::string_view::npos) {
      first_seg = first_seg.substr(0, br);
    }

    if (root_names_.contains(std::string(first_seg))) {
      InsertDefparamIfNotCliOverridden(target_inst_raw, param_name, dp.value);
      return;
    }

    if (!dp.gen_prefix.empty()) {
      // Walk from `dp.gen_prefix` outward through enclosing generate scopes so a `defparam`
      // inside a nested child generate block (`g_lane[1].g_ov`) resolves sibling targets
      // in an enclosing generate scope (`g_lane[1].u_lane`).
      std::string_view gp = dp.gen_prefix;
      for (;;) {
        const std::string gen_rel_prefix =
            gp.empty() ? target_inst_raw : (std::string(gp) + "." + target_inst_raw);
        bool matches_gen_child = false;
        for (const CanonicalChildSpec& sp : sibling_specs) {
          if (sp.inst_name == gen_rel_prefix ||
              (!gp.empty() && sp.inst_name.size() > gp.size() + 1u &&
               sp.inst_name.starts_with(std::string(gp) + "."))) {
            const std::string_view after_gen =
                gp.empty() ? std::string_view(sp.inst_name)
                           : std::string_view(sp.inst_name).substr(gp.size() + 1u);
            if (after_gen == first_seg || after_gen.starts_with(std::string(first_seg) + ".") ||
                after_gen.starts_with(std::string(first_seg) + "[")) {
              matches_gen_child = true;
              break;
            }
          }
        }
        if (matches_gen_child) {
          InsertDefparamIfNotCliOverridden(enclosing_full_path + "." + gen_rel_prefix, param_name,
                                           dp.value);
          return;
        }
        if (gp.empty()) {
          break;
        }
        const size_t dot = gp.rfind('.');
        gp = (dot == std::string_view::npos) ? std::string_view{} : gp.substr(0, dot);
      }
    }
    InsertDefparamIfNotCliOverridden(enclosing_full_path + "." + target_inst_raw, param_name,
                                     dp.value);
  }

  // ===========================================================================
  // Compile-Time Constant Evaluator (delegated to elab_eval.cpp)
  // ===========================================================================

  Result<int64_t> EvalConstI64(const Expr& e, const ScopeEnv& env) const {
    return detail::EvalElabConstI64(e, env, pkg_envs_);
  }

  Status BindCovergroupTransitionBins(const CovergroupDecl& cg, const ScopeEnv& env,
                                      std::vector<BoundTransitionBin>& out) {
    for (const AstCoverpointDecl& cp : cg.coverpoints) {
      for (const AstBinDecl& bd : cp.bins) {
        // IEEE 1800-2023 §19.5.2 transition bins: kind 6..10 (`kTransition`, `kTransitionArray`,
        // `kIgnoreTransition`, `kIllegalTransition`, `kDefaultSequence`).
        const bool is_transition_bin =
            (bd.kind == 6u || bd.kind == 7u || bd.kind == 8u || bd.kind == 9u || bd.kind == 10u) ||
            !bd.transitions.empty();
        if (!is_transition_bin) {
          continue;
        }

        BoundTransitionBin bound;
        bound.covergroup_name = cg.name;
        bound.coverpoint_name = cp.name;
        bound.bin_name = bd.name;
        bound.bin_kind = bd.kind;
        bound.is_wildcard = bd.is_wildcard;
        bound.loc = bd.loc;

        if (bd.fixed_count != nullptr) {
          if (auto cnt = EvalConstI64(*bd.fixed_count, env); cnt.has_value()) {
            if (*cnt <= 0) {
              SV_RETURN_IF_ERROR(
                  EmitTier2Error(sv::Format("transition bin array '{}' size ({}) must be positive "
                                            "(IEEE 1800-2023 §19.5.2)",
                                            bd.name, *cnt),
                                 bd.loc));
            } else {
              bound.fixed_array_size = static_cast<uint32_t>(*cnt);
            }
          }
        }

        bound.sequences.reserve(bd.transitions.size());
        for (const std::vector<AstTransStep>& seq : bd.transitions) {
          std::vector<BoundTransStep> bound_seq;
          bound_seq.reserve(seq.size());
          for (const AstTransStep& step : seq) {
            BoundTransStep bstep;
            switch (step.repeat_kind) {
              case 1u:
                bstep.repeat_kind = TransRepeatKind::kConsecutive;
                break;
              case 2u:
                bstep.repeat_kind = TransRepeatKind::kGoto;
                break;
              case 3u:
                bstep.repeat_kind = TransRepeatKind::kNonConsecutive;
                break;
              default:
                bstep.repeat_kind = TransRepeatKind::kNone;
                break;
            }

            if (bstep.repeat_kind != TransRepeatKind::kNone) {
              if (step.min_rep == nullptr) {
                SV_RETURN_IF_ERROR(
                    EmitTier2Error(sv::Format("missing repetition count in transition bin '{}' "
                                              "(IEEE 1800-2023 §19.5.2)",
                                              bd.name),
                                   bd.loc));
              } else {
                auto min_v = EvalConstI64(*step.min_rep, env);
                if (min_v.has_value()) {
                  if (*min_v <= 0) {
                    SV_RETURN_IF_ERROR(EmitTier2Error(
                        sv::Format("transition bin '{}' repetition count ({}) must be >= 1 "
                                   "(IEEE 1800-2023 §19.5.2)",
                                   bd.name, *min_v),
                        bd.loc));
                  } else {
                    bstep.min_repeat = static_cast<uint32_t>(*min_v);
                    bstep.max_repeat = bstep.min_repeat;
                  }
                } else {
                  bstep.is_const_repeat = false;
                }
              }
              if (step.max_rep != nullptr) {
                auto max_v = EvalConstI64(*step.max_rep, env);
                if (max_v.has_value()) {
                  if (*max_v <= 0) {
                    SV_RETURN_IF_ERROR(EmitTier2Error(
                        sv::Format("transition bin '{}' repetition upper bound ({}) must be >= 1 "
                                   "(IEEE 1800-2023 §19.5.2)",
                                   bd.name, *max_v),
                        bd.loc));
                  } else if (bstep.is_const_repeat &&
                             static_cast<uint32_t>(*max_v) < bstep.min_repeat) {
                    SV_RETURN_IF_ERROR(EmitTier2Error(
                        sv::Format("transition bin '{}' repetition range [{}:{}] has upper bound "
                                   "< lower bound (IEEE 1800-2023 §19.5.2)",
                                   bd.name, bstep.min_repeat, *max_v),
                        bd.loc));
                  } else {
                    bstep.max_repeat = static_cast<uint32_t>(*max_v);
                  }
                } else {
                  bstep.is_const_repeat = false;
                }
              }
            }

            bstep.values.reserve(step.values.size());
            for (const AstBinRange& r : step.values) {
              BoundBinRange br;
              br.is_range = r.is_range;
              br.is_open_low = r.is_open_low;
              br.is_open_high = r.is_open_high;
              br.low_expr = r.low.get();
              br.high_expr = r.high.get();

              bool low_ok = r.is_open_low;
              if (!r.is_open_low && r.low != nullptr) {
                if (auto lv = EvalConstI64(*r.low, env); lv.has_value()) {
                  br.low = *lv;
                  low_ok = true;
                }
              }
              bool high_ok = !r.is_range || r.is_open_high;
              if (r.is_range && !r.is_open_high && r.high != nullptr) {
                if (auto hv = EvalConstI64(*r.high, env); hv.has_value()) {
                  br.high = *hv;
                  high_ok = true;
                }
              } else if (!r.is_range) {
                br.high = br.low;
              }
              br.is_const = low_ok && high_ok;
              bstep.values.push_back(br);
            }
            bound_seq.push_back(std::move(bstep));
          }
          bound.sequences.push_back(std::move(bound_seq));
        }
        out.push_back(std::move(bound));
      }
    }
    return OkStatus();
  }

  Result<ConstValue> EvalConst(const Expr& e, const ScopeEnv& env) const {
    return detail::EvalElabConst(e, env, pkg_envs_);
  }

  [[nodiscard]] static std::shared_ptr<GenerateContext> MakeChildGenerateContext(
      std::string prefix, const std::shared_ptr<GenerateContext>& parent, size_t extra_params = 0) {
    auto child = std::make_shared<GenerateContext>();
    child->prefix = std::move(prefix);
    if (parent != nullptr) {
      if (!parent->params.empty()) {
        child->params.reserve(parent->params.size() + extra_params);
        child->params.insert(parent->params.begin(), parent->params.end());
      } else if (extra_params > 0) {
        child->params.reserve(extra_params);
      }
      if (!parent->array_params.empty()) {
        child->array_params = parent->array_params;
      }
      if (!parent->aggregate_params.empty()) {
        child->aggregate_params = parent->aggregate_params;
      }
      if (!parent->param_types.empty()) {
        child->param_types = parent->param_types;
      }
    } else if (extra_params > 0) {
      child->params.reserve(extra_params);
    }
    return child;
  }

  // ===========================================================================
  // Dedicated ClassConstTable + Scoped Const Aliases (IEEE 1800-2023 §8.23, §26.3)
  // ===========================================================================

  std::shared_ptr<ScopeEnv> MakeStandaloneClassConstSnapshot(const ScopeEnv& src) {
    auto snap = std::make_shared<ScopeEnv>();
    snap->parent = nullptr;
    snap->class_const_table = &class_const_table_;
    snap->params = src.params;
    if (const auto* r = src.RareOrNull(); r != nullptr) {
      if (!r->array_params.empty()) {
        snap->ArrayParams() = r->array_params;
      }
      if (!r->aggregate_params.empty()) {
        snap->AggregateParams() = r->aggregate_params;
      }
      if (!r->param_types.empty()) {
        snap->ParamTypes() = r->param_types;
      }
      if (!r->typedefs.empty()) {
        snap->Typedefs() = r->typedefs;
      }
      if (!r->enums.empty()) {
        snap->Enums() = r->enums;
      }
      if (!r->scoped_const_aliases.empty()) {
        snap->ScopedConstAliases() = r->scoped_const_aliases;
      }
    }
    return snap;
  }

  const ScopeEnv* PopulateClassConstBody(const ClassDecl& cls, std::string_view canonical_key,
                                         ScopeEnv& eval_cls_env, uint32_t depth = 0u) {
    if (depth > kMaxNestedClassDepth || resolve_type_depth_ >= 32u) {
      return nullptr;
    }
    const std::string pop_key(canonical_key);
    if (!populating_class_const_keys_.insert(pop_key).second) {
      return nullptr;
    }
    struct PopulateGuard {
      std::unordered_set<std::string>& set;
      const std::string& key;
      ~PopulateGuard() { set.erase(key); }
    } pguard{populating_class_const_keys_, pop_key};

    std::string owner_pkg_name;
    if (const auto pnit = all_class_pkg_names_.find(&cls); pnit != all_class_pkg_names_.end()) {
      owner_pkg_name = pnit->second;
    }
    struct ScopedOwnerPkg {
      std::string& slot;
      std::string saved;
      ScopedOwnerPkg(std::string& s, std::string next) noexcept : slot(s), saved(std::move(s)) {
        slot = std::move(next);
      }
      ~ScopedOwnerPkg() noexcept { slot = std::move(saved); }
      ScopedOwnerPkg(const ScopedOwnerPkg&) = delete;
      ScopedOwnerPkg& operator=(const ScopedOwnerPkg&) = delete;
    } pkg_guard(active_pkg_name_, owner_pkg_name);

    // Seed inherited base-class compile-time constants before evaluating derived members.
    if (!cls.base_name.empty()) {
      std::vector<detail::ScopeSegmentView> base_segs;
      std::string_view rem = cls.base_name;
      for (;;) {
        const size_t sep = rem.find("::");
        if (sep == std::string_view::npos) {
          base_segs.push_back(detail::ScopeSegmentView{
              .name = rem,
              .param_args = std::span<const ClassParamArg>(cls.base_param_args.data(),
                                                           cls.base_param_args.size()),
          });
          break;
        }
        base_segs.push_back(detail::ScopeSegmentView{.name = rem.substr(0, sep), .param_args = {}});
        rem.remove_prefix(sep + 2u);
      }
      if (const ScopeEnv* base_env = ResolveClassConstChain(base_segs, eval_cls_env);
          base_env != nullptr) {
        // Seed base members only if not already set (e.g. derived class params take precedence).
        for (const auto& [k, v] : base_env->params) {
          eval_cls_env.params.try_emplace(k, v);
        }
        if (const auto* br = base_env->RareOrNull(); br != nullptr) {
          for (const auto& [k, v] : br->array_params) {
            eval_cls_env.ArrayParams().try_emplace(k, v);
          }
          for (const auto& [k, v] : br->aggregate_params) {
            eval_cls_env.AggregateParams().try_emplace(k, v);
          }
          for (const auto& [k, v] : br->param_types) {
            eval_cls_env.ParamTypes().try_emplace(k, v);
          }
          for (const auto& [k, v] : br->typedefs) {
            eval_cls_env.Typedefs().try_emplace(k, v);
          }
          for (const auto& [k, v] : br->enums) {
            eval_cls_env.Enums().try_emplace(k, v);
          }
          for (const auto& [k, v] : br->scoped_const_aliases) {
            eval_cls_env.ScopedConstAliases().try_emplace(k, v);
          }
        }
      }
    }

    // Evaluate own members against `eval_cls_env` (whose `parent` provides package/$unit
    // visibility without leaking into the cached standalone snapshot).
    eval_cls_env.class_const_table = &class_const_table_;
    for (const ImportDecl& imp : cls.imports) {
      (void)ApplyImport(imp, eval_cls_env);
    }

    std::vector<const ParamDecl*> unresolved_local_params;
    for (const ParamDecl& lp : cls.local_params) {
      if (!detail::BindParamDeclElab(lp, eval_cls_env, nullptr, pkg_envs_,
                                     [this, &eval_cls_env](const DataType& fdt) {
                                       return ResolveType(fdt, eval_cls_env);
                                     })
               .has_value()) {
        unresolved_local_params.push_back(&lp);
      } else if (lp.is_type_param) {
        if (const ResolvedType* trt = eval_cls_env.FindTypedef(lp.name); trt != nullptr) {
          MaybeRecordScopedConstAliasForTypedef(lp.name, lp.type, *trt, eval_cls_env, eval_cls_env);
        }
      }
    }
    for (const TypedefDecl& td : cls.typedefs) {
      std::vector<std::pair<std::string, Logic4>> inline_enums;
      if (auto trt = ResolveType(td.type, eval_cls_env, &inline_enums); trt.has_value()) {
        (void)ResolveTypedefUnpackedDims(td, eval_cls_env, *trt);
        if (td.type.kind == BaseTypeKind::kEnum) {
          for (const auto& [ename, eval] : inline_enums) {
            eval_cls_env.Enums().insert_or_assign(ename, eval);
          }
        }
        MaybeRecordScopedConstAliasForTypedef(td.name, td.type, *trt, eval_cls_env, eval_cls_env);
        eval_cls_env.Typedefs().insert_or_assign(td.name, std::move(*trt));
      }
    }
    for (const VarDecl& f : cls.fields) {
      if (f.type.kind == BaseTypeKind::kEnum) {
        std::vector<std::pair<std::string, Logic4>> inline_enums;
        if (auto frt = ResolveType(f.type, eval_cls_env, &inline_enums); frt.has_value()) {
          for (const auto& [ename, eval] : inline_enums) {
            eval_cls_env.Enums().insert_or_assign(ename, eval);
          }
        }
      } else if (f.is_const && f.is_static && f.init != nullptr) {
        if (auto cv = EvalConst(*f.init, eval_cls_env); cv.has_value()) {
          eval_cls_env.params.insert_or_assign(f.name, std::move(*cv));
        }
      }
    }
    for (const ParamDecl* lp : unresolved_local_params) {
      if (detail::BindParamDeclElab(
              *lp, eval_cls_env, nullptr, pkg_envs_,
              [this, &eval_cls_env](const DataType& fdt) { return ResolveType(fdt, eval_cls_env); })
              .has_value() &&
          lp->is_type_param) {
        if (const ResolvedType* trt = eval_cls_env.FindTypedef(lp->name); trt != nullptr) {
          MaybeRecordScopedConstAliasForTypedef(lp->name, lp->type, *trt, eval_cls_env,
                                                eval_cls_env);
        }
      }
    }

    // Register nested classes inside this class scope.
    for (const ClassDecl& nested : cls.nested_classes) {
      const std::string nested_key = std::string(canonical_key) + "::" + nested.name;
      eval_cls_env.ScopedConstAliases().insert_or_assign(
          nested.name, detail::ScopedConstAlias{nested_key, /*is_wildcard=*/false});
      class_const_decls_.insert_or_assign(nested_key, &nested);
      if (cls.params.empty()) {
        class_decl_to_const_key_.insert_or_assign(&nested, nested_key);
      }
      if (nested.params.empty() && depth < kMaxNestedClassDepth) {
        ScopeEnv nested_env;
        nested_env.parent = &eval_cls_env;
        (void)PopulateClassConstBody(nested, nested_key, nested_env, depth + 1u);
      }
    }

    auto snap = MakeStandaloneClassConstSnapshot(eval_cls_env);
    class_const_decls_.insert_or_assign(std::string(canonical_key), &cls);
    return class_const_table_.Insert(std::string(canonical_key), std::move(snap));
  }

  void RegisterClassConstDecl(const ClassDecl& cls, std::string canonical_key,
                              const ScopeEnv* owner_env, ScopeEnv& target_env,
                              ScopeEnv* also_export_env = nullptr) {
    target_env.ScopedConstAliases().insert_or_assign(
        cls.name, detail::ScopedConstAlias{canonical_key, /*is_wildcard=*/false});
    if (also_export_env != nullptr) {
      also_export_env->ScopedConstAliases().insert_or_assign(
          cls.name, detail::ScopedConstAlias{canonical_key, /*is_wildcard=*/false});
    }
    class_const_decls_.insert_or_assign(canonical_key, &cls);
    class_decl_to_const_key_.insert_or_assign(&cls, canonical_key);
    if (cls.params.empty()) {
      ScopeEnv eval_cls_env;
      eval_cls_env.parent = owner_env;
      (void)PopulateClassConstBody(cls, canonical_key, eval_cls_env, 0u);
    }
  }

  const ScopeEnv* ResolveClassConstChain(std::span<const detail::ScopeSegmentView> raw_segs,
                                         const ScopeEnv& env, std::string* out_key = nullptr,
                                         const ClassDecl** out_decl = nullptr) {
    if (raw_segs.empty() || resolve_type_depth_ >= 32u) {
      return nullptr;
    }
    struct DepthGuard {
      uint32_t& depth;
      explicit DepthGuard(uint32_t& d) noexcept : depth(d) { ++depth; }
      ~DepthGuard() noexcept { --depth; }
    } depth_guard{resolve_type_depth_};

    std::string_view pkg_qual;
    if (raw_segs.size() >= 2u && raw_segs[0].param_args.empty()) {
      const bool shadowed_by_direct_alias =
          env.FindScopedConstAlias(raw_segs[0].name, /*include_wildcard=*/false) != nullptr;
      if (!shadowed_by_direct_alias &&
          (raw_segs[0].name == "$unit" || pkg_envs_.contains(std::string(raw_segs[0].name)) ||
           IsKnownPackageName(raw_segs[0].name))) {
        pkg_qual = raw_segs[0].name;
        raw_segs = raw_segs.subspan(1u);
      }
    }
    if (raw_segs.empty()) {
      return nullptr;
    }

    const ScopeEnv* prev_env = nullptr;
    const ClassDecl* prev_cls = nullptr;
    std::string cur_key;
    std::string cur_qual;

    for (size_t si = 0; si < raw_segs.size(); ++si) {
      const detail::ScopeSegmentView& seg = raw_segs[si];

      // 1. Check `scoped_const_aliases` for unparameterized class or typedef-alias segments.
      if (seg.param_args.empty()) {
        const detail::ScopedConstAlias* alias = nullptr;
        if (si == 0u) {
          if (pkg_qual.empty()) {
            alias = env.FindScopedConstAlias(seg.name, /*include_wildcard=*/true);
          } else if (pkg_qual == "$unit") {
            alias = unit_scope_.FindScopedConstAlias(seg.name, /*include_wildcard=*/true);
          } else if (const auto pit = pkg_envs_.find(std::string(pkg_qual));
                     pit != pkg_envs_.end()) {
            alias = pit->second.FindScopedConstAlias(seg.name, /*include_wildcard=*/true);
          }
        } else if (prev_env != nullptr) {
          if (const auto* pr = prev_env->RareOrNull(); pr != nullptr) {
            if (const auto ait = pr->scoped_const_aliases.find(std::string(seg.name));
                ait != pr->scoped_const_aliases.end()) {
              alias = &ait->second;
            }
          }
        }
        if (alias != nullptr) {
          const ScopeEnv* cached = class_const_table_.Find(alias->target_key);
          const auto dit = class_const_decls_.find(alias->target_key);
          const ClassDecl* alias_decl = (dit != class_const_decls_.end()) ? dit->second : nullptr;
          if (cached != nullptr) {
            prev_env = cached;
            prev_cls = alias_decl;
            cur_key = alias->target_key;
            if (alias_decl != nullptr) {
              cur_qual = cur_qual.empty() ? alias_decl->name : (cur_qual + "::" + alias_decl->name);
            } else {
              cur_qual = cur_qual.empty() ? std::string(seg.name)
                                          : (cur_qual + "::" + std::string(seg.name));
            }
            continue;
          }
          if (alias_decl != nullptr && alias_decl->params.empty()) {
            ScopeEnv eval_cls_env;
            if (prev_env != nullptr) {
              eval_cls_env.parent = prev_env;
            } else if (const auto oit = all_class_owner_envs_.find(alias_decl);
                       oit != all_class_owner_envs_.end() && oit->second != nullptr) {
              eval_cls_env.parent = oit->second;
            } else {
              eval_cls_env.parent = &env;
            }
            prev_env = PopulateClassConstBody(*alias_decl, alias->target_key, eval_cls_env);
            if (prev_env == nullptr) {
              return nullptr;
            }
            prev_cls = alias_decl;
            cur_key = alias->target_key;
            cur_qual = cur_qual.empty() ? alias_decl->name : (cur_qual + "::" + alias_decl->name);
            continue;
          }
        }
      }

      if (!cur_qual.empty()) {
        cur_qual.append("::");
      }
      cur_qual.append(seg.name);

      // 2. Locate the `ClassDecl` (nested inside `prev_cls` or via `FindClassDeclInElab`).
      const ClassDecl* cls_decl = nullptr;
      std::string base_key;
      std::string alias_key_prefix;
      if (si == 0u && pkg_qual.empty()) {
        // Check if `seg.name` itself is an explicit/imported alias to a parameterized class decl.
        if (const detail::ScopedConstAlias* alias =
                env.FindScopedConstAlias(seg.name, /*include_wildcard=*/true);
            alias != nullptr) {
          if (const auto dit = class_const_decls_.find(alias->target_key);
              dit != class_const_decls_.end() && dit->second != nullptr) {
            cls_decl = dit->second;
            const auto pnit = all_class_pkg_names_.find(cls_decl);
            const std::string_view opkg = (pnit != all_class_pkg_names_.end())
                                              ? std::string_view(pnit->second)
                                              : std::string_view{};
            base_key = CanonicalClassKey(opkg, cls_decl->name);
            if (alias->target_key.starts_with("@local_cls_")) {
              alias_key_prefix = alias->target_key;
            }
          }
        }
      } else if (si == 0u && !pkg_qual.empty() && pkg_qual != "$unit") {
        if (const auto pit = pkg_envs_.find(std::string(pkg_qual)); pit != pkg_envs_.end()) {
          if (const detail::ScopedConstAlias* alias =
                  pit->second.FindScopedConstAlias(seg.name, /*include_wildcard=*/true);
              alias != nullptr) {
            if (const auto dit = class_const_decls_.find(alias->target_key);
                dit != class_const_decls_.end() && dit->second != nullptr) {
              cls_decl = dit->second;
              const auto pnit = all_class_pkg_names_.find(cls_decl);
              const std::string_view opkg = (pnit != all_class_pkg_names_.end())
                                                ? std::string_view(pnit->second)
                                                : std::string_view{};
              base_key = CanonicalClassKey(opkg, cls_decl->name);
            }
          }
        }
      }
      if (cls_decl == nullptr && prev_cls != nullptr) {
        for (const ClassDecl& nested : prev_cls->nested_classes) {
          if (nested.name == seg.name) {
            cls_decl = &nested;
            base_key = FindClassDeclInElab(cur_qual, pkg_qual, &env).first;
            break;
          }
        }
      }
      if (cls_decl == nullptr) {
        auto [fk, fd] = FindClassDeclInElab(cur_qual, pkg_qual, &env);
        base_key = std::move(fk);
        cls_decl = fd;
      }
      if (cls_decl == nullptr) {
        return nullptr;
      }

      // 3. Specialize (if parameterized) or evaluate non-parameterized class scope.
      ScopeEnv eval_cls_env;
      std::string seg_key;
      if (!cls_decl->params.empty()) {
        // Attach owner env as parent of `prev_env` when evaluating nested class inside an outer
        // cached snapshot (whose `parent == nullptr`), so package/$unit symbols remain visible.
        ScopeEnv bridged_enc;
        const ScopeEnv* enc_for_spec = prev_env;
        if (prev_env != nullptr) {
          bridged_enc = *prev_env;
          if (const auto oit = all_class_owner_envs_.find(cls_decl);
              oit != all_class_owner_envs_.end() && oit->second != nullptr) {
            bridged_enc.parent = oit->second;
          } else {
            bridged_enc.parent = &env;
          }
          enc_for_spec = &bridged_enc;
        }
        std::string mangled;
        auto spec_res = SpecializeClassInElab(base_key, cls_decl, seg.param_args, env,
                                              cls_decl->loc, eval_cls_env, mangled, enc_for_spec);
        if (!spec_res.has_value() || !(*spec_res)) {
          return nullptr;
        }
        if (prev_env != nullptr && !cur_key.empty() && !mangled.starts_with(cur_key + "::")) {
          seg_key = cur_key + "::" + mangled;
        } else if (!alias_key_prefix.empty()) {
          seg_key = alias_key_prefix + "::" + mangled;
        } else {
          seg_key = std::move(mangled);
        }
        if (const ScopeEnv* hit = class_const_table_.Find(seg_key); hit != nullptr) {
          prev_env = hit;
          prev_cls = cls_decl;
          cur_key = std::move(seg_key);
          continue;
        }
        // Populate body constants on top of specialized params in `eval_cls_env`.
        prev_env = PopulateClassConstBody(*cls_decl, seg_key, eval_cls_env);
        if (prev_env == nullptr) {
          return nullptr;
        }
        prev_cls = cls_decl;
        cur_key = std::move(seg_key);
      } else {
        if (!seg.param_args.empty()) {
          return nullptr;
        }
        if (prev_env != nullptr && !cur_key.empty()) {
          seg_key = cur_key + "::" + cls_decl->name;
        } else if (!pkg_qual.empty()) {
          seg_key = std::string(pkg_qual) + "::" + cls_decl->name;
        } else if (const auto pnit = all_class_pkg_names_.find(cls_decl);
                   pnit != all_class_pkg_names_.end() && !pnit->second.empty()) {
          seg_key = pnit->second + "::" + cls_decl->name;
        } else {
          seg_key = "$unit::" + cls_decl->name;
        }
        if (const ScopeEnv* hit = class_const_table_.Find(seg_key); hit != nullptr) {
          prev_env = hit;
          prev_cls = cls_decl;
          cur_key = std::move(seg_key);
          continue;
        }
        ScopeEnv bridged_enc;
        if (prev_env != nullptr) {
          bridged_enc = *prev_env;
          if (const auto oit = all_class_owner_envs_.find(cls_decl);
              oit != all_class_owner_envs_.end() && oit->second != nullptr) {
            bridged_enc.parent = oit->second;
          } else {
            bridged_enc.parent = &env;
          }
          eval_cls_env.parent = &bridged_enc;
        } else if (const auto oit = all_class_owner_envs_.find(cls_decl);
                   oit != all_class_owner_envs_.end() && oit->second != nullptr) {
          eval_cls_env.parent = oit->second;
        } else {
          eval_cls_env.parent = &env;
        }
        prev_env = PopulateClassConstBody(*cls_decl, seg_key, eval_cls_env);
        if (prev_env == nullptr) {
          return nullptr;
        }
        prev_cls = cls_decl;
        cur_key = std::move(seg_key);
      }
    }

    if (out_key != nullptr) {
      *out_key = cur_key;
    }
    if (out_decl != nullptr) {
      *out_decl = prev_cls;
    }
    return prev_env;
  }

  void MaybeRecordScopedConstAliasForType(const std::string& alias_name, const ResolvedType& rt,
                                          ScopeEnv& target_env,
                                          ScopeEnv* also_export_env = nullptr) {
    if (rt.kind != BaseTypeKind::kNamed || rt.type_name.empty()) {
      return;
    }
    std::string target_key;
    if (class_const_table_.Find(rt.type_name) != nullptr ||
        class_const_decls_.contains(rt.type_name) ||
        populating_class_const_keys_.contains(rt.type_name)) {
      target_key = rt.type_name;
    } else if (const auto* alias =
                   target_env.FindScopedConstAlias(rt.type_name, /*include_wildcard=*/true);
               alias != nullptr) {
      target_key = alias->target_key;
    } else if (auto [base_key, cdecl] = FindClassDeclInElab(rt.type_name, "", &target_env);
               cdecl != nullptr) {
      if (const auto kit = class_decl_to_const_key_.find(cdecl);
          kit != class_decl_to_const_key_.end()) {
        target_key = kit->second;
      } else {
        return;
      }
    } else {
      return;
    }
    target_env.ScopedConstAliases().insert_or_assign(
        alias_name, detail::ScopedConstAlias{target_key, /*is_wildcard=*/false});
    if (also_export_env != nullptr) {
      also_export_env->ScopedConstAliases().insert_or_assign(
          alias_name, detail::ScopedConstAlias{std::move(target_key), /*is_wildcard=*/false});
    }
  }

  void MaybeRecordScopedConstAliasForSegments(const std::string& alias_name,
                                              std::span<const detail::ScopeSegmentView> segs,
                                              const ResolvedType& rt, const ScopeEnv& lookup_env,
                                              ScopeEnv& target_env,
                                              ScopeEnv* also_export_env = nullptr) {
    if (!segs.empty()) {
      std::string resolved_key;
      if (const ScopeEnv* cenv = ResolveClassConstChain(segs, lookup_env, &resolved_key);
          cenv != nullptr && !resolved_key.empty()) {
        target_env.ScopedConstAliases().insert_or_assign(
            alias_name, detail::ScopedConstAlias{resolved_key, /*is_wildcard=*/false});
        if (also_export_env != nullptr) {
          also_export_env->ScopedConstAliases().insert_or_assign(
              alias_name, detail::ScopedConstAlias{std::move(resolved_key), /*is_wildcard=*/false});
        }
        return;
      }
    }
    MaybeRecordScopedConstAliasForType(alias_name, rt, target_env, also_export_env);
  }

  void MaybeRecordScopedConstAliasForIdent(const std::string& alias_name, const IdentExpr& id,
                                           const ResolvedType& rt, const ScopeEnv& lookup_env,
                                           ScopeEnv& target_env,
                                           ScopeEnv* also_export_env = nullptr) {
    std::vector<detail::ScopeSegmentView> segs;
    segs.reserve(id.scope_chain.size() + 2u);
    if (!id.package_scope.empty() &&
        (id.scope_chain.empty() || id.scope_chain[0].name != id.package_scope ||
         !id.scope_chain[0].param_args.empty())) {
      segs.push_back(detail::ScopeSegmentView{.name = id.package_scope, .param_args = {}});
    }
    for (const ScopeSegment& s : id.scope_chain) {
      segs.push_back(detail::ScopeSegmentView{
          .name = s.name,
          .param_args = std::span<const ClassParamArg>(s.param_args.data(), s.param_args.size()),
      });
    }
    segs.push_back(detail::ScopeSegmentView{.name = id.name, .param_args = {}});
    MaybeRecordScopedConstAliasForSegments(alias_name, segs, rt, lookup_env, target_env,
                                           also_export_env);
  }

  void MaybeRecordScopedConstAliasForTypedef(const std::string& alias_name, const DataType& dt,
                                             const ResolvedType& rt, const ScopeEnv& lookup_env,
                                             ScopeEnv& target_env,
                                             ScopeEnv* also_export_env = nullptr) {
    if (dt.kind == BaseTypeKind::kNamed) {
      std::vector<detail::ScopeSegmentView> segs;
      segs.reserve(dt.scope_segments.size() + 2u);
      if (!dt.package_name.empty() &&
          (dt.scope_segments.empty() || dt.scope_segments[0].name != dt.package_name ||
           !dt.scope_segments[0].param_args.empty())) {
        segs.push_back(detail::ScopeSegmentView{.name = dt.package_name, .param_args = {}});
      }
      for (const ScopeSegment& s : dt.scope_segments) {
        segs.push_back(detail::ScopeSegmentView{
            .name = s.name,
            .param_args = std::span<const ClassParamArg>(s.param_args.data(), s.param_args.size()),
        });
      }
      segs.push_back(detail::ScopeSegmentView{
          .name = dt.type_name,
          .param_args = std::span<const ClassParamArg>(dt.class_param_args.data(),
                                                       dt.class_param_args.size()),
      });
      MaybeRecordScopedConstAliasForSegments(alias_name, segs, rt, lookup_env, target_env,
                                             also_export_env);
      return;
    }
    MaybeRecordScopedConstAliasForType(alias_name, rt, target_env, also_export_env);
  }

  // ===========================================================================
  // Cycle-Checked Lazy Hierarchical Type Resolution (IEEE 1800-2023 §20.6.2)
  // ===========================================================================

  std::shared_ptr<const CanonicalInstanceBody> GetOrElaborateCanonicalBody(
      const ModuleDecl& mod, std::string_view full_path,
      const std::unordered_map<std::string, ConstValue>& overrides,
      const std::unordered_map<std::string, std::vector<ConstValue>>* array_overrides = nullptr,
      const std::unordered_map<std::string, ResolvedType>* type_overrides = nullptr,
      const std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>>*
          aggregate_overrides = nullptr) {
    BodyCacheKey cache_key = BodyCacheKey::Make(&mod, unit_.timescale, overrides, type_overrides,
                                                array_overrides, aggregate_overrides);
    if (auto hit = body_cache_.Find(cache_key); hit != nullptr) {
      return hit;
    }
    const std::string path_key(full_path);
    if (!hier_visiting_insts_.insert(path_key).second) {
      return nullptr;
    }
    struct VisitGuard {
      std::unordered_set<std::string>& set;
      const std::string& key;
      ~VisitGuard() { set.erase(key); }
    } vguard{hier_visiting_insts_, path_key};

    const size_t body_diags_before =
        (opts_.diagnostics != nullptr) ? opts_.diagnostics->Diagnostics().size() : 0u;
    const size_t errs_before =
        (opts_.diagnostics != nullptr) ? opts_.diagnostics->ErrorCount() : 0u;
    bool used_hier = false;
    auto body_res = ElaborateCanonicalBody(mod, full_path, overrides, array_overrides,
                                           type_overrides, aggregate_overrides, &used_hier);
    if (!body_res.has_value()) {
      return nullptr;
    }
    auto body = std::make_shared<const CanonicalInstanceBody>(std::move(*body_res));
    if (opts_.diagnostics != nullptr &&
        opts_.diagnostics->Diagnostics().size() != body_diags_before) {
      bodies_with_diags_.insert(body.get());
    }
    if (!used_hier &&
        (opts_.diagnostics == nullptr || opts_.diagnostics->ErrorCount() == errs_before)) {
      body_cache_.Insert(std::move(cache_key), body);
    }
    return body;
  }

  static std::optional<detail::InferredExprTypeElab> LookupSignalOrParamInBody(
      const CanonicalInstanceBody& body, std::string_view name) {
    for (const ElaboratedSignal& p : body.ports) {
      if (p.name == name) {
        return detail::InferredExprTypeElab{.type = p.type, .unpacked_dims = p.unpacked_dims};
      }
    }
    for (const ElaboratedSignal& s : body.signals) {
      if (s.name == name) {
        return detail::InferredExprTypeElab{.type = s.type, .unpacked_dims = s.unpacked_dims};
      }
    }
    const std::string key(name);
    if (const auto ptit = body.param_types.find(key); ptit != body.param_types.end()) {
      return detail::InferredExprTypeElab{.type = ptit->second, .unpacked_dims = {}};
    }
    if (const auto pit = body.params.find(key); pit != body.params.end()) {
      if (const auto* lv = std::get_if<Logic4>(&pit->second); lv != nullptr) {
        ResolvedType rt;
        rt.kind = BaseTypeKind::kLogic;
        rt.width = std::max<uint32_t>(1u, lv->Width());
        rt.msb = static_cast<int32_t>(rt.width - 1u);
        rt.lsb = 0;
        rt.is_signed = lv->IsSigned();
        rt.is_packed = true;
        rt.four_state = true;
        return detail::InferredExprTypeElab{.type = std::move(rt), .unpacked_dims = {}};
      }
    }
    return std::nullopt;
  }

  std::optional<detail::InferredExprTypeElab> WalkHierTypeFromBody(
      std::string_view cur_path, const CanonicalInstanceBody& body,
      const std::vector<ElaboratedInstance>* children, const ModuleDecl* forward_mod,
      const ScopeEnv* forward_env, std::string_view rem, uint32_t depth = 0u) {
    if (rem.empty() || depth > opts_.max_hierarchy_depth) {
      return std::nullopt;
    }
    if (auto direct = LookupSignalOrParamInBody(body, rem); direct.has_value()) {
      return direct;
    }

    auto match_inst_name = [&](std::string_view cname, std::string_view& out_tail) -> bool {
      if (rem.size() <= cname.size() || !rem.starts_with(cname) || rem[cname.size()] != '.') {
        return false;
      }
      out_tail = rem.substr(cname.size() + 1u);
      return !out_tail.empty();
    };

    // 1. Check already-elaborated child instances first.
    if (children != nullptr) {
      for (const ElaboratedInstance& ch : *children) {
        std::string_view tail;
        if (match_inst_name(ch.inst_name, tail)) {
          return WalkHierTypeFromBody(ch.full_path, ch.Body(), &ch.children, nullptr, nullptr, tail,
                                      depth + 1u);
        }
      }
    }

    // 2. Check unrolled `child_specs` on `body` and lazily elaborate the child body.
    for (const CanonicalChildSpec& spec : body.child_specs) {
      std::string_view tail;
      if (spec.child_mod != nullptr && match_inst_name(spec.inst_name, tail)) {
        const std::string cpath = std::string(cur_path) + "." + spec.inst_name;
        if (hier_visiting_insts_.contains(cpath)) {
          return std::nullopt;
        }
        std::unordered_map<std::string, ConstValue> merged_ov = spec.overrides;
        if (const auto dpit = defparams_by_inst_.find(cpath);
            dpit != defparams_by_inst_.end() && !dpit->second.empty()) {
          for (const auto& [pname, pval] : dpit->second) {
            merged_ov.insert_or_assign(pname, pval);
          }
        }
        auto child_body = GetOrElaborateCanonicalBody(
            *spec.child_mod, cpath, merged_ov,
            spec.array_overrides.empty() ? nullptr : &spec.array_overrides,
            spec.type_overrides.empty() ? nullptr : &spec.type_overrides,
            spec.aggregate_overrides.empty() ? nullptr : &spec.aggregate_overrides);
        if (child_body == nullptr) {
          return std::nullopt;
        }
        return WalkHierTypeFromBody(cpath, *child_body, nullptr, nullptr, nullptr, tail,
                                    depth + 1u);
      }
    }

    // 3. Forward-reference fallback inside the currently elaborating module body (when a child
    //    instance declaration appears after `$bits(u_sub.sig)` in source order).
    if (forward_mod != nullptr && forward_env != nullptr) {
      const size_t dot = rem.find('.');
      if (dot != std::string_view::npos) {
        const std::string_view seg = rem.substr(0, dot);
        const std::string_view tail = rem.substr(dot + 1u);
        for (const ModuleItem& item : forward_mod->items) {
          const auto* inst_decl = std::get_if<ModuleInstDecl>(&item.node);
          if (inst_decl == nullptr || inst_decl->inst_name != seg) {
            continue;
          }
          const auto mit = modules_.find(inst_decl->module_type);
          if (mit == modules_.end() || mit->second == nullptr) {
            continue;
          }
          const std::string cpath = std::string(cur_path) + "." + inst_decl->inst_name;
          if (hier_visiting_insts_.contains(cpath)) {
            return std::nullopt;
          }
          auto po_res = BindParamOverrides(*mit->second, *inst_decl, *forward_env,
                                           /*is_bind=*/false);
          if (!po_res.has_value()) {
            return std::nullopt;
          }
          if (const auto dpit = defparams_by_inst_.find(cpath);
              dpit != defparams_by_inst_.end() && !dpit->second.empty()) {
            for (const auto& [pname, pval] : dpit->second) {
              po_res->overrides.insert_or_assign(pname, pval);
            }
          }
          auto child_body = GetOrElaborateCanonicalBody(
              *mit->second, cpath, po_res->overrides,
              po_res->array_overrides.empty() ? nullptr : &po_res->array_overrides,
              po_res->type_overrides.empty() ? nullptr : &po_res->type_overrides,
              po_res->aggregate_overrides.empty() ? nullptr : &po_res->aggregate_overrides);
          if (child_body == nullptr) {
            return std::nullopt;
          }
          return WalkHierTypeFromBody(cpath, *child_body, nullptr, nullptr, nullptr, tail,
                                      depth + 1u);
        }
      }
    }
    return std::nullopt;
  }

  std::optional<detail::InferredExprTypeElab> ResolveHierarchicalType(std::string_view raw_path) {
    if (!active_body_stack_.empty()) {
      active_body_stack_.back()->used_hier_type_lookup = true;
    }
    if (raw_path.empty()) {
      return std::nullopt;
    }
    std::string_view path = raw_path;
    if (path.starts_with("$root.")) {
      path.remove_prefix(6u);
    }
    if (path.empty()) {
      return std::nullopt;
    }

    const std::string cur_prefix =
        !active_body_stack_.empty() ? active_body_stack_.back()->full_path : std::string{};
    const std::string visit_key = cur_prefix + "@" + std::string(path);
    if (!hier_visiting_paths_.insert(visit_key).second) {
      return std::nullopt;
    }
    struct PathVisitGuard {
      std::unordered_set<std::string>& set;
      const std::string& key;
      ~PathVisitGuard() { set.erase(key); }
    } guard{hier_visiting_paths_, visit_key};

    // 1. Relative to the currently elaborating module body.
    if (!active_body_stack_.empty()) {
      const ActiveBodyFrame* top_bf = active_body_stack_.back();
      if (top_bf->out != nullptr) {
        if (auto res = WalkHierTypeFromBody(top_bf->full_path, *top_bf->out, nullptr, top_bf->mod,
                                            top_bf->env, path);
            res.has_value()) {
          return res;
        }
      }
    }

    // 2. Relative upward search through enclosing ancestor / sibling scopes.
    for (auto it = active_inst_stack_.rbegin(); it != active_inst_stack_.rend(); ++it) {
      if (it->body != nullptr) {
        if (auto res = WalkHierTypeFromBody(it->full_path, *it->body, it->children, nullptr,
                                            nullptr, path);
            res.has_value()) {
          return res;
        }
      }
    }

    // 3. Absolute path from `design.roots`, active root frames, or unelaborated sibling roots.
    const size_t first_dot = path.find('.');
    if (first_dot != std::string_view::npos) {
      const std::string_view root_seg = path.substr(0, first_dot);
      const std::string_view tail = path.substr(first_dot + 1u);

      if (active_roots_ != nullptr) {
        for (const ElaboratedInstance& root : *active_roots_) {
          if (root.full_path == root_seg) {
            if (auto res = WalkHierTypeFromBody(root.full_path, root.Body(), &root.children,
                                                nullptr, nullptr, tail);
                res.has_value()) {
              return res;
            }
          }
        }
      }
      for (const ActiveInstFrame& frame : active_inst_stack_) {
        if (frame.full_path == root_seg && frame.body != nullptr) {
          if (auto res = WalkHierTypeFromBody(frame.full_path, *frame.body, frame.children, nullptr,
                                              nullptr, tail);
              res.has_value()) {
            return res;
          }
        }
      }
      const size_t body_count = active_body_stack_.size();
      for (size_t bi = 0; bi < body_count; ++bi) {
        const ActiveBodyFrame* bf = active_body_stack_[bi];
        if (bf != nullptr && bf->full_path == root_seg && bf->out != nullptr) {
          if (auto res =
                  WalkHierTypeFromBody(bf->full_path, *bf->out, nullptr, bf->mod, bf->env, tail);
              res.has_value()) {
            return res;
          }
        }
      }
      for (const ModuleDecl* rmod : root_decls_) {
        if (rmod != nullptr && rmod->name == root_seg &&
            !hier_visiting_insts_.contains(rmod->name)) {
          std::unordered_map<std::string, ConstValue> rov = root_top_overrides_;
          if (const auto dpit = defparams_by_inst_.find(rmod->name);
              dpit != defparams_by_inst_.end() && !dpit->second.empty()) {
            for (const auto& [pname, pval] : dpit->second) {
              rov.insert_or_assign(pname, pval);
            }
          }
          if (auto rbody = GetOrElaborateCanonicalBody(*rmod, rmod->name, rov); rbody != nullptr) {
            if (auto res =
                    WalkHierTypeFromBody(rmod->name, *rbody, nullptr, nullptr, nullptr, tail);
                res.has_value()) {
              return res;
            }
          }
        }
      }
    }

    return std::nullopt;
  }

  struct ActiveInstFrame {
    std::string full_path;
    const ModuleDecl* mod = nullptr;
    std::shared_ptr<const CanonicalInstanceBody> body;
    const std::vector<ElaboratedInstance>* children = nullptr;
  };

  struct ActiveBodyFrame {
    std::string full_path;
    const ModuleDecl* mod = nullptr;
    const ScopeEnv* env = nullptr;
    const CanonicalInstanceBody* out = nullptr;
    bool used_hier_type_lookup = false;
  };

  const CompilationUnit& unit_;
  const ElaborateOptions& opts_;
  // Declared before `unit_scope_` and `pkg_envs_` so `class_const_table_` outlives all scopes
  // holding non-owning pointers to it.
  detail::ClassConstTable class_const_table_;
  std::unordered_map<std::string, const ClassDecl*> class_const_decls_;
  std::unordered_map<const ClassDecl*, std::string> class_decl_to_const_key_;
  std::unordered_set<std::string> populating_class_const_keys_;
  uint64_t next_local_class_const_id_ = 1u;
  const std::vector<ElaboratedInstance>* active_roots_ = nullptr;
  std::vector<const ModuleDecl*> root_decls_;
  std::unordered_map<std::string, ConstValue> root_top_overrides_;
  std::vector<ActiveInstFrame> active_inst_stack_;
  std::vector<ActiveBodyFrame*> active_body_stack_;
  std::unordered_set<std::string> hier_visiting_paths_;
  std::unordered_set<std::string> hier_visiting_insts_;
  ScopeEnv unit_scope_;
  std::vector<ScopeEnv> isolated_unit_scopes_;
  std::shared_ptr<const UnitScopeTables> unit_scope_tables_;
  std::vector<std::shared_ptr<const UnitScopeTables>> isolated_unit_tables_;
  std::unordered_map<std::string, const PackageDecl*> packages_;
  std::unordered_map<std::string, ScopeEnv> pkg_envs_;
  std::unordered_map<std::string, ScopeEnv> pkg_internal_envs_;
  std::unordered_map<std::string, bool> exported_packages_;
  std::unordered_map<std::string, const ModuleDecl*> modules_;
  std::unordered_map<std::string, const ModuleDecl*> modules_by_lib_;
  std::unordered_map<std::string, const ClassDecl*> all_classes_;
  std::unordered_map<std::string, std::unordered_map<std::string, const ClassDecl*>> pkg_classes_;
  std::unordered_map<std::string, std::unordered_set<std::string>> pkg_top_level_classes_;
  std::unordered_map<std::string, std::string> bare_class_owners_;
  std::unordered_set<std::string> colliding_class_names_;
  std::unordered_set<std::string> known_pkg_names_;
  std::string active_pkg_name_;
  std::unordered_set<std::string> all_top_level_classes_;
  std::unordered_set<std::string> unit_top_level_classes_;
  std::unordered_map<const ClassDecl*, const ScopeEnv*> all_class_owner_envs_;
  std::unordered_map<const ClassDecl*, std::string> all_class_pkg_names_;
  struct BindingLocalKey {
    const ClassDecl* cls = nullptr;
    std::string spec_key;

    bool operator==(const BindingLocalKey&) const noexcept = default;
  };
  struct BindingLocalKeyHash {
    [[nodiscard]] size_t operator()(const BindingLocalKey& k) const noexcept {
      size_t h = std::hash<const ClassDecl*>{}(k.cls);
      h ^=
          std::hash<std::string_view>{}(k.spec_key) + 0x9e3779b97f4a7c15ULL + (h << 6u) + (h >> 2u);
      return h;
    }
  };
  mutable std::unordered_set<const ClassDecl*> resolving_class_defaults_;
  mutable std::unordered_set<BindingLocalKey, BindingLocalKeyHash> binding_class_locals_;
  uint32_t resolve_type_depth_ = 0u;
  const ConfigDecl* active_config_ = nullptr;
  std::vector<std::string> default_liblist_;
  std::vector<std::vector<std::string>> liblist_stack_;
  std::unordered_map<std::string, const ConfigRuleDecl*> instance_use_rules_;
  std::unordered_map<std::string, const ConfigRuleDecl*> instance_liblist_rules_;
  std::unordered_map<std::string, const ConfigRuleDecl*> cell_use_rules_;
  std::unordered_map<std::string, const ConfigRuleDecl*> cell_liblist_rules_;
  std::unordered_set<const ConfigRuleDecl*> reported_config_rules_;
  std::unordered_set<std::string> root_names_;
  std::unordered_map<std::string, std::unordered_map<std::string, ConstValue>> defparams_by_inst_;
  std::unordered_set<std::string> cli_hier_override_keys_;
  std::unordered_set<uint64_t> emitted_defparam_locs_;
  InstanceBodyCache body_cache_;
  std::unordered_set<const CanonicalInstanceBody*> bodies_with_diags_;
  size_t partition_hits_ = 0;
  size_t partition_body_hits_ = 0;
  size_t partition_disk_hits_ = 0;
  size_t partition_misses_ = 0;
  size_t partition_invalidations_ = 0;
  std::vector<std::shared_ptr<const void>> retained_ast_owners_;
  std::unordered_set<const void*> retained_ast_owner_ptrs_;
  mutable std::unordered_map<std::string, ClassSpecialization> class_specializations_;
  mutable std::unordered_map<TypeGUID, TypeGUID> unpacked_array_elem_guid_;
};

size_t CountInstances(const ElaboratedInstance& inst) noexcept {
  size_t n = 1;
  for (const ElaboratedInstance& c : inst.children) {
    n += CountInstances(c);
  }
  return n;
}

size_t CountSignals(const ElaboratedInstance& inst) noexcept {
  size_t n = inst.Ports().size() + inst.Signals().size();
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

namespace {

bool CollectAncestorChain(const ElaboratedInstance& cur, const ElaboratedInstance* target,
                          std::vector<const ElaboratedInstance*>& chain) {
  chain.push_back(&cur);
  if (&cur == target) {
    return true;
  }
  for (const ElaboratedInstance& ch : cur.children) {
    if (CollectAncestorChain(ch, target, chain)) {
      return true;
    }
  }
  chain.pop_back();
  return false;
}

const ElaboratedInstance* FindInstanceByFullPath(const ElaboratedInstance& cur,
                                                 std::string_view path) {
  if (cur.full_path == path) {
    return &cur;
  }
  for (const ElaboratedInstance& ch : cur.children) {
    if (const ElaboratedInstance* f = FindInstanceByFullPath(ch, path); f != nullptr) {
      return f;
    }
  }
  return nullptr;
}

const ElaboratedInstance* FindInstanceAcrossRoots(const std::vector<ElaboratedInstance>& roots,
                                                  std::string_view path) {
  for (const ElaboratedInstance& r : roots) {
    if (const ElaboratedInstance* f = FindInstanceByFullPath(r, path); f != nullptr) {
      return f;
    }
  }
  return nullptr;
}

const ElaboratedSignal* FindSignalByFullPath(const std::vector<ElaboratedInstance>& roots,
                                             std::string_view full_path) {
  size_t split = full_path.size();
  for (;;) {
    const size_t dot = full_path.rfind('.', split == full_path.size() ? split : split - 1u);
    if (dot == std::string_view::npos) {
      break;
    }
    const std::string_view inst_part = full_path.substr(0, dot);
    const std::string_view sig_part = full_path.substr(dot + 1u);
    if (const ElaboratedInstance* inst = FindInstanceAcrossRoots(roots, inst_part);
        inst != nullptr) {
      for (const ElaboratedSignal& s : inst->Signals()) {
        if (s.name == sig_part) {
          return &s;
        }
      }
      for (const ElaboratedSignal& p : inst->Ports()) {
        if (p.name == sig_part) {
          return &p;
        }
      }
    }
    split = dot;
    if (split == 0) {
      break;
    }
  }
  return nullptr;
}

const SubprogramDecl* FindSubprogramInScopePath(const std::vector<ElaboratedInstance>& roots,
                                                std::string_view scope_path,
                                                std::string_view fn_name) {
  if (const ElaboratedInstance* inst = FindInstanceAcrossRoots(roots, scope_path);
      inst != nullptr) {
    for (const SubprogramDecl* sub : inst->Subprograms()) {
      if (sub != nullptr && sub->name == fn_name) {
        return sub;
      }
    }
  }
  return nullptr;
}

}  // namespace

const ElaboratedSignal* ElaboratedDesign::ResolveHierarchicalSignal(
    const ElaboratedInstance& from_inst, std::string_view scope_prefix,
    std::string_view raw_path) const {
  if (raw_path.starts_with("$root.")) {
    return FindSignalByFullPath(roots, raw_path.substr(6u));
  }
  const std::string_view clean = raw_path;

  // 1. Relative to `from_inst`, walking `scope_prefix` outward.
  std::string_view pfx = scope_prefix;
  for (;;) {
    if (!pfx.empty()) {
      const size_t ldot = pfx.rfind('.');
      const std::string_view leaf = (ldot == std::string_view::npos) ? pfx : pfx.substr(ldot + 1u);
      if (clean.size() > leaf.size() + 1u && clean.starts_with(leaf) && clean[leaf.size()] == '.') {
        const std::string cand = from_inst.full_path + "." + std::string(pfx) + "." +
                                 std::string(clean.substr(leaf.size() + 1u));
        if (const auto* s = FindSignalByFullPath(roots, cand); s != nullptr) {
          return s;
        }
      }
    }
    const std::string full =
        pfx.empty() ? (from_inst.full_path + "." + std::string(clean))
                    : (from_inst.full_path + "." + std::string(pfx) + "." + std::string(clean));
    if (const auto* s = FindSignalByFullPath(roots, full); s != nullptr) {
      return s;
    }
    if (pfx.empty()) {
      break;
    }
    const size_t dot = pfx.rfind('.');
    pfx = (dot == std::string_view::npos) ? std::string_view{} : pfx.substr(0, dot);
  }

  // 2. Walk ancestor instances & enclosing generate scopes upward (IEEE 1800-2023 §23.8).
  std::vector<const ElaboratedInstance*> chain;
  for (const ElaboratedInstance& r : roots) {
    if (CollectAncestorChain(r, &from_inst, chain)) {
      break;
    }
  }
  for (size_t idx = chain.size(); idx-- > 0;) {
    const ElaboratedInstance* c = chain[idx];
    const std::string inst_dot = c->inst_name + ".";
    const std::string mod_dot = c->module_name + ".";
    if (clean.starts_with(inst_dot)) {
      if (const auto* s = FindSignalByFullPath(
              roots, c->full_path + "." + std::string(clean.substr(inst_dot.size())));
          s != nullptr) {
        return s;
      }
    }
    if (clean.starts_with(mod_dot)) {
      if (const auto* s = FindSignalByFullPath(
              roots, c->full_path + "." + std::string(clean.substr(mod_dot.size())));
          s != nullptr) {
        return s;
      }
    }
    if (const auto* s = FindSignalByFullPath(roots, c->full_path + "." + std::string(clean));
        s != nullptr) {
      return s;
    }
    // Check enclosing generate scopes recorded in `c->inst_name` (e.g. `g_outer[0].inner.u_leaf`).
    if (idx > 0 && c->inst_name.find('.') != std::string::npos) {
      const ElaboratedInstance* parent = chain[idx - 1u];
      std::string_view gp = std::string_view(c->inst_name);
      gp = gp.substr(0, gp.rfind('.'));
      for (;;) {
        const size_t ldot = gp.rfind('.');
        const std::string_view leaf = (ldot == std::string_view::npos) ? gp : gp.substr(ldot + 1u);
        if (clean.size() > leaf.size() + 1u && clean.starts_with(leaf) &&
            clean[leaf.size()] == '.') {
          const std::string cand = parent->full_path + "." + std::string(gp) + "." +
                                   std::string(clean.substr(leaf.size() + 1u));
          if (const auto* s = FindSignalByFullPath(roots, cand); s != nullptr) {
            return s;
          }
        }
        const std::string cand =
            parent->full_path + "." + std::string(gp) + "." + std::string(clean);
        if (const auto* s = FindSignalByFullPath(roots, cand); s != nullptr) {
          return s;
        }
        if (ldot == std::string_view::npos) {
          break;
        }
        gp = gp.substr(0, ldot);
      }
    }
  }

  // 3. Rooted at a top-level instance (`top.u0.sig`).
  return FindSignalByFullPath(roots, clean);
}

const SubprogramDecl* ElaboratedDesign::ResolveHierarchicalSubprogram(
    const ElaboratedInstance& from_inst, std::string_view scope_prefix,
    std::string_view raw_path) const {
  if (const size_t sc = raw_path.find("::"); sc != std::string_view::npos) {
    const std::string_view pkg = raw_path.substr(0, sc);
    const std::string_view fn = raw_path.substr(sc + 2u);
    if (pkg == "$unit") {
      if (const auto it = unit_subprograms.find(std::string(fn)); it != unit_subprograms.end()) {
        return it->second;
      }
      return nullptr;
    }
    if (const auto pit = packages.find(std::string(pkg));
        pit != packages.end() && pit->second != nullptr) {
      for (const ModuleItem& item : pit->second->items) {
        if (const auto* sub = std::get_if<SubprogramDecl>(&item.node);
            sub != nullptr && sub->name == fn) {
          return sub;
        }
      }
    }
    return nullptr;
  }

  const size_t last_dot = raw_path.rfind('.');
  if (last_dot == std::string_view::npos) {
    for (const SubprogramDecl* sub : from_inst.Subprograms()) {
      if (sub != nullptr && sub->name == raw_path) {
        return sub;
      }
    }
    if (const auto it = unit_subprograms.find(std::string(raw_path));
        it != unit_subprograms.end()) {
      return it->second;
    }
    return nullptr;
  }

  const std::string_view scope_part = raw_path.substr(0, last_dot);
  const std::string_view fn_name = raw_path.substr(last_dot + 1u);
  if (scope_part.starts_with("$root.")) {
    return FindSubprogramInScopePath(roots, scope_part.substr(6u), fn_name);
  }
  if (scope_part == "$root") {
    return nullptr;
  }

  // 1. Relative to `from_inst` (walking `scope_prefix` outward).
  std::string_view pfx = scope_prefix;
  for (;;) {
    const std::string cand =
        pfx.empty()
            ? (from_inst.full_path + "." + std::string(scope_part))
            : (from_inst.full_path + "." + std::string(pfx) + "." + std::string(scope_part));
    if (const auto* s = FindSubprogramInScopePath(roots, cand, fn_name); s != nullptr) {
      return s;
    }
    if (pfx.empty()) {
      break;
    }
    const size_t dot = pfx.rfind('.');
    pfx = (dot == std::string_view::npos) ? std::string_view{} : pfx.substr(0, dot);
  }

  // 2. Upward through ancestor instances (by instance name or module definition name).
  std::vector<const ElaboratedInstance*> chain;
  for (const ElaboratedInstance& r : roots) {
    if (CollectAncestorChain(r, &from_inst, chain)) {
      break;
    }
  }
  for (size_t idx = chain.size(); idx-- > 0;) {
    const ElaboratedInstance* c = chain[idx];
    if (scope_part == c->inst_name || scope_part == c->module_name) {
      if (const auto* s = FindSubprogramInScopePath(roots, c->full_path, fn_name); s != nullptr) {
        return s;
      }
    }
    const std::string inst_dot = c->inst_name + ".";
    const std::string mod_dot = c->module_name + ".";
    if (scope_part.starts_with(inst_dot)) {
      if (const auto* s = FindSubprogramInScopePath(
              roots, c->full_path + "." + std::string(scope_part.substr(inst_dot.size())), fn_name);
          s != nullptr) {
        return s;
      }
    }
    if (scope_part.starts_with(mod_dot)) {
      if (const auto* s = FindSubprogramInScopePath(
              roots, c->full_path + "." + std::string(scope_part.substr(mod_dot.size())), fn_name);
          s != nullptr) {
        return s;
      }
    }
    if (const auto* s =
            FindSubprogramInScopePath(roots, c->full_path + "." + std::string(scope_part), fn_name);
        s != nullptr) {
      return s;
    }
  }

  // 3. Rooted at a top-level instance.
  return FindSubprogramInScopePath(roots, scope_part, fn_name);
}

Result<ElaboratedDesign> Elaborate(const CompilationUnit& unit, const ElaborateOptions& options) {
  Elaborator elab(unit, options);
  return elab.Run();
}

Result<ElaboratedDesign> Elaborate(const std::shared_ptr<const CompilationUnit>& unit,
                                   const ElaborateOptions& options) {
  if (unit == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "null CompilationUnit"));
  }
  ElaborateOptions eff = options;
  if (eff.ast_owner == nullptr) {
    eff.ast_owner = unit;
  }
  return Elaborate(*unit, eff);
}

}  // namespace sv::sema
