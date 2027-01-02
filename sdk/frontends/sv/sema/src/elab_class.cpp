/// @file
/// @brief Parameterized class specialization discovery and method/property elaboration helpers.
///
/// Invariant: canonicalizes class parameter argument keys to deduplicate identical specializations.

#include "elab_class.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <limits>
#include <memory>
#include <unordered_set>
#include <vector>

#include "elab_clocking_bind.hpp"
#include "sv/base/format.hpp"
#include "sv/base/range_span.hpp"
#include "sv/sema/type_guid.hpp"

namespace sv::sema {

using namespace sv::syntax;
using sv::syntax::NetKind;

namespace {

std::string FormatAggregateMangledRec(const AggregateConstValue& val, uint32_t depth) {
  if (depth > 32u) {
    return "...";
  }
  switch (val.GetKind()) {
    case AggregateConstValue::Kind::kLogic: {
      const Logic4* lv = val.AsLogic();
      if (lv == nullptr) {
        return "0";
      }
      if (lv->Width() > 64u) {
        return sv::Format("W{}_{}", lv->Width(), lv->FormatCompactSv());
      }
      if (lv->IsKnown()) {
        const auto v = static_cast<int64_t>(lv->Resize(64, true).ToU64().value_or(0));
        return std::to_string(v);
      }
      return lv->FormatCompactSv();
    }
    case AggregateConstValue::Kind::kString:
      return sv::Format("S\"{}\"", val.AsString() != nullptr ? *val.AsString() : std::string{});
    case AggregateConstValue::Kind::kDouble: {
      const double raw = val.AsDouble() != nullptr ? *val.AsDouble() : 0.0;
      const double norm = (raw == 0.0) ? 0.0 : raw;
      return sv::Format("D{:.17g}", norm);
    }
    case AggregateConstValue::Kind::kUnbounded:
      return "$";
    case AggregateConstValue::Kind::kStruct: {
      const StructValue* sv = val.AsStruct();
      std::string out = "{";
      if (sv != nullptr) {
        for (size_t i = 0; i < sv->fields.size(); ++i) {
          if (i > 0u) {
            out += ',';
          }
          out += sv->fields[i].first;
          out += '=';
          out += FormatAggregateMangledRec(sv->fields[i].second, depth + 1u);
        }
      }
      out += '}';
      return out;
    }
    case AggregateConstValue::Kind::kUnion: {
      const UnionValue* uv = val.AsUnion();
      if (uv == nullptr) {
        return "U{}";
      }
      return "U{" + uv->active_field + "=" + FormatAggregateMangledRec(uv->value, depth + 1u) + "}";
    }
    case AggregateConstValue::Kind::kArray: {
      const ArrayValue* av = val.AsArray();
      std::string out = "[";
      if (av != nullptr) {
        for (size_t i = 0; i < av->elements.size(); ++i) {
          if (i > 0u) {
            out += ',';
          }
          out += FormatAggregateMangledRec(av->elements[i], depth + 1u);
        }
      }
      out += ']';
      return out;
    }
    case AggregateConstValue::Kind::kAssoc: {
      const AssocValue* mv = val.AsAssoc();
      std::string out = "M{";
      if (mv != nullptr) {
        bool first = true;
        for (const auto& [k, v] : mv->entries) {
          if (!first) {
            out += ',';
          }
          first = false;
          out += '"';
          for (const char ch : k) {
            if (ch == '\\' || ch == '"') {
              out += '\\';
              out += ch;
            } else if (ch == '(') {
              out += "\\x28";
            } else if (ch == ')') {
              out += "\\x29";
            } else {
              out += ch;
            }
          }
          out += "\"=";
          out += FormatAggregateMangledRec(v, depth + 1u);
        }
      }
      out += '}';
      return out;
    }
  }
  return "0";
}

[[nodiscard]] std::optional<int64_t> RoundDoubleToI64Class(double d) noexcept {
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

[[nodiscard]] bool HasExplicitParamType(const DataType& dt) noexcept {
  return !(dt.kind == BaseTypeKind::kLogic && dt.packed_dims.empty() && !dt.is_signed &&
           !dt.explicit_unsigned);
}

}  // namespace

std::string FormatAggregateMangled(const AggregateConstValue& val) {
  return FormatAggregateMangledRec(val, 0u);
}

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
      const bool is_anon_nominal = a.type_val.type_name.empty() && !a.type_val.type_guid.IsZero() &&
                                   (a.type_val.kind == BaseTypeKind::kEnum ||
                                    a.type_val.kind == BaseTypeKind::kStructPacked ||
                                    a.type_val.kind == BaseTypeKind::kUnionPacked ||
                                    a.type_val.kind == BaseTypeKind::kUnionTagged);
      const std::string tlabel =
          is_anon_nominal ? a.type_val.type_guid.ToHex() : a.type_val.type_name;
      mangled += sv::Format("T{}_{}_{}_{}", static_cast<int>(a.type_val.kind), a.type_val.width,
                            a.type_val.is_signed ? "s" : "u", tlabel);
    } else if (a.is_string) {
      mangled += sv::Format("S\"{}\"", a.string_val);
    } else if (a.is_aggregate && a.aggregate_val != nullptr) {
      mangled += 'A';
      mangled += FormatAggregateMangled(*a.aggregate_val);
    } else if (a.value_val.Width() > 64u) {
      mangled += sv::Format("W{}_{}", a.value_val.Width(), a.value_val.FormatCompactSv());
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

constexpr uint32_t kMaxNestedClassDepth = 32u;

struct SubstEnv {
  /// Incremental `ElabScopeEnv` overlay holding local class/scope bindings (`params` for
  /// value/string params, `AggregateParams()`, `ParamTypes()`, and `Typedefs()` for type params).
  /// `overlay.parent` stays `nullptr` at rest and is wired transiently via RAII to the cached
  /// base `ElabScopeEnv` during constant evaluation, avoiding map copies on every eval call.
  mutable ElabScopeEnv overlay;
  std::vector<const ElabScopeEnv*> imported_pkgs;
  std::vector<std::string> wildcard_imported_pkg_names;
  std::unordered_map<std::string, std::string> explicit_imported_sym_pkgs;

  SubstEnv() = default;
  SubstEnv(const SubstEnv& other)
      : overlay(other.overlay),
        imported_pkgs(other.imported_pkgs),
        wildcard_imported_pkg_names(other.wildcard_imported_pkg_names),
        explicit_imported_sym_pkgs(other.explicit_imported_sym_pkgs) {
    overlay.parent = nullptr;
  }
  SubstEnv& operator=(const SubstEnv& other) {
    if (this != &other) {
      overlay = other.overlay;
      overlay.parent = nullptr;
      imported_pkgs = other.imported_pkgs;
      wildcard_imported_pkg_names = other.wildcard_imported_pkg_names;
      explicit_imported_sym_pkgs = other.explicit_imported_sym_pkgs;
    }
    return *this;
  }
  SubstEnv(SubstEnv&& other) noexcept
      : overlay(std::move(other.overlay)),
        imported_pkgs(std::move(other.imported_pkgs)),
        wildcard_imported_pkg_names(std::move(other.wildcard_imported_pkg_names)),
        explicit_imported_sym_pkgs(std::move(other.explicit_imported_sym_pkgs)) {
    overlay.parent = nullptr;
  }
  SubstEnv& operator=(SubstEnv&& other) noexcept {
    if (this != &other) {
      overlay = std::move(other.overlay);
      overlay.parent = nullptr;
      imported_pkgs = std::move(other.imported_pkgs);
      wildcard_imported_pkg_names = std::move(other.wildcard_imported_pkg_names);
      explicit_imported_sym_pkgs = std::move(other.explicit_imported_sym_pkgs);
    }
    return *this;
  }

  void SetTypeParam(const std::string& name, ResolvedType rt) {
    overlay.Typedefs().insert_or_assign(name, std::move(rt));
  }
  void SetValParam(const std::string& name, Logic4 val) {
    overlay.params.insert_or_assign(name, ConstValue{std::move(val)});
  }
  void SetStrParam(const std::string& name, std::string val) {
    overlay.params.insert_or_assign(name, ConstValue{std::move(val)});
  }
  void SetAggParam(const std::string& name, AggregateConstValue val) {
    overlay.AggregateParams().insert_or_assign(name, std::move(val));
  }
  void SetParamType(const std::string& name, ResolvedType rt) {
    overlay.ParamTypes().insert_or_assign(name, std::move(rt));
  }

  [[nodiscard]] const ResolvedType* FindTypeParam(const std::string& name) const noexcept {
    const auto* r = overlay.RareOrNull();
    if (r == nullptr || r->typedefs.empty()) {
      return nullptr;
    }
    const auto it = r->typedefs.find(name);
    return (it != r->typedefs.end()) ? &it->second : nullptr;
  }
  [[nodiscard]] bool HasTypeParam(const std::string& name) const noexcept {
    return FindTypeParam(name) != nullptr;
  }
  [[nodiscard]] const std::string* FindStrParam(const std::string& name) const noexcept {
    const auto it = overlay.params.find(name);
    return (it != overlay.params.end()) ? std::get_if<std::string>(&it->second) : nullptr;
  }
  [[nodiscard]] bool HasLocalBindings() const noexcept {
    if (!overlay.params.empty()) {
      return true;
    }
    const auto* r = overlay.RareOrNull();
    return r != nullptr &&
           (!r->aggregate_params.empty() || !r->param_types.empty() || !r->typedefs.empty());
  }
};

class SpecDiscoverer {
 public:
  SpecDiscoverer(const CompilationUnit& unit,
                 const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                 const std::unordered_map<std::string, ElabScopeEnv>& pkg_internal_envs,
                 const ElabScopeEnv& unit_scope,
                 const std::vector<ElabScopeEnv>& isolated_unit_scopes,
                 std::unordered_map<std::string, ClassSpecialization>& specs)
      : unit_(unit),
        pkg_envs_(pkg_envs),
        pkg_internal_envs_(pkg_internal_envs),
        unit_scope_(unit_scope),
        isolated_unit_scopes_(isolated_unit_scopes),
        specs_(specs) {}

  void Run() {
    // 1. Index every ModuleDecl/InterfaceDecl and ClassDecl (+ nested classes & out-of-block
    //    methods) across packages, $unit, isolated `-sfcu` compilation units, and modules.
    known_pkg_names_.insert("std");
    known_pkg_names_.insert("UPF");
    for (const auto& [pname, _] : pkg_envs_) {
      known_pkg_names_.insert(pname);
    }
    for (const PackageDecl& pkg : unit_.packages) {
      known_pkg_names_.insert(pkg.name);
    }
    for (const ModuleDecl& mod : unit_.modules) {
      modules_.emplace(mod.name, &mod);
    }
    for (const PackageDecl& pkg : unit_.packages) {
      const ElabScopeEnv* penv = nullptr;
      if (const auto iit = pkg_internal_envs_.find(pkg.name); iit != pkg_internal_envs_.end()) {
        penv = &iit->second;
      } else if (const auto pit = pkg_envs_.find(pkg.name); pit != pkg_envs_.end()) {
        penv = &pit->second;
      }
      auto [pkg_imports, pkg_wildcard_names, pkg_explicit_imports] = CollectScopeImports(pkg.items);
      IndexClassesAndOobMethods(pkg.items, pkg.name, penv, pkg_imports, pkg_wildcard_names,
                                pkg_explicit_imports, /*is_module_scope=*/false);
    }
    IndexClassesAndOobMethods(unit_.unit_items, "", nullptr, {}, {}, {}, /*is_module_scope=*/false);
    for (size_t idx = 0; idx < unit_.isolated_unit_items.size(); ++idx) {
      const ElabScopeEnv* iso_env =
          (idx < isolated_unit_scopes_.size()) ? &isolated_unit_scopes_[idx] : nullptr;
      auto [iso_imports, iso_wildcard_names, iso_explicit_imports] =
          CollectScopeImports(unit_.isolated_unit_items[idx]);
      IndexClassesAndOobMethods(unit_.isolated_unit_items[idx], "", iso_env, iso_imports,
                                iso_wildcard_names, iso_explicit_imports,
                                /*is_module_scope=*/false);
    }
    for (const ModuleDecl& mod : unit_.modules) {
      IndexClassesAndOobMethods(mod.items, "", nullptr, {}, {}, {}, /*is_module_scope=*/true);
    }

    // Seed worklist with any specializations already recorded during module elaboration.
    for (const auto& [mangled, _] : specs_) {
      Enqueue(mangled);
    }

    // 2. Scan all non-parameterized classes in packages/$unit/isolated-units and all
    //    module/package/unit/isolated-unit items.
    //    (Module-local classes are scanned inside `ScanModuleItems` with module params in scope.)
    const SubstEnv empty_env;
    std::unordered_set<const ClassDecl*> scanned_nonparam;
    for (const ClassDecl* cls : all_indexed_classes_) {
      if (cls != nullptr && cls->params.empty() && !module_local_classes_.contains(cls) &&
          scanned_nonparam.insert(cls).second) {
        const ElabScopeEnv* prev_pkg = active_pkg_env_;
        std::string prev_pkg_name = active_pkg_name_;
        if (const auto pit = class_pkg_envs_.find(cls); pit != class_pkg_envs_.end()) {
          active_pkg_env_ = pit->second;
        }
        if (const auto pnit = class_pkg_names_.find(cls); pnit != class_pkg_names_.end()) {
          active_pkg_name_ = pnit->second;
        } else {
          active_pkg_name_.clear();
        }
        if (enclosing_class_.contains(cls)) {
          SubstEnv init_env = empty_env;
          SeedEnclosingClassEnv(*cls, init_env);
          ScanClassBody(*cls, init_env);
        } else {
          ScanClassBody(*cls, empty_env);
        }
        active_pkg_env_ = prev_pkg;
        active_pkg_name_ = std::move(prev_pkg_name);
      }
    }
    for (const PackageDecl& pkg : unit_.packages) {
      const ElabScopeEnv* prev_pkg = active_pkg_env_;
      std::string prev_pkg_name = active_pkg_name_;
      if (const auto iit = pkg_internal_envs_.find(pkg.name); iit != pkg_internal_envs_.end()) {
        active_pkg_env_ = &iit->second;
      } else if (const auto pit = pkg_envs_.find(pkg.name); pit != pkg_envs_.end()) {
        active_pkg_env_ = &pit->second;
      }
      active_pkg_name_ = pkg.name;
      ScanModuleItems(pkg.items, empty_env);
      active_pkg_env_ = prev_pkg;
      active_pkg_name_ = std::move(prev_pkg_name);
    }
    ScanModuleItems(unit_.unit_items, empty_env);
    for (size_t idx = 0; idx < unit_.isolated_unit_items.size(); ++idx) {
      const ElabScopeEnv* prev_pkg = active_pkg_env_;
      std::string prev_pkg_name = active_pkg_name_;
      if (idx < isolated_unit_scopes_.size()) {
        active_pkg_env_ = &isolated_unit_scopes_[idx];
      }
      active_pkg_name_.clear();
      ScanModuleItems(unit_.isolated_unit_items[idx], empty_env);
      active_pkg_env_ = prev_pkg;
      active_pkg_name_ = std::move(prev_pkg_name);
    }
    for (const ModuleDecl& mod : unit_.modules) {
      const ElabScopeEnv* prev_pkg = active_pkg_env_;
      std::string prev_pkg_name = active_pkg_name_;
      if (mod.compilation_unit_id > 0u && mod.compilation_unit_id <= isolated_unit_scopes_.size()) {
        active_pkg_env_ = &isolated_unit_scopes_[mod.compilation_unit_id - 1u];
      }
      active_pkg_name_.clear();
      SubstEnv mod_env = empty_env;
      for (const ParamDecl& p : mod.params) {
        BindParamToSubstEnv(p, mod_env);
      }
      ScanModuleItems(mod.items, mod_env);
      active_pkg_env_ = prev_pkg;
      active_pkg_name_ = std::move(prev_pkg_name);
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
      std::string prev_pkg_name = active_pkg_name_;
      if (const auto pit = class_pkg_envs_.find(&cls); pit != class_pkg_envs_.end()) {
        active_pkg_env_ = pit->second;
      }
      if (const auto pnit = class_pkg_names_.find(&cls); pnit != class_pkg_names_.end()) {
        active_pkg_name_ = pnit->second;
      } else {
        active_pkg_name_.clear();
      }
      const SubstEnv senv = BuildSubstEnv(cls, sit->second);
      ScanClassBody(cls, senv, 0u, mangled);
      active_pkg_env_ = prev_pkg;
      active_pkg_name_ = std::move(prev_pkg_name);
    }
  }

 private:
  struct CollectedImports {
    std::vector<const ElabScopeEnv*> envs;
    std::vector<std::string> wildcard_pkg_names;
    std::unordered_map<std::string, std::string> explicit_sym_pkgs;
  };

  CollectedImports CollectScopeImports(const std::vector<ModuleItem>& items) const {
    CollectedImports out;
    for (const ModuleItem& item : items) {
      if (const auto* imp = std::get_if<ImportDecl>(&item.node); imp != nullptr) {
        if (imp->symbol_name == "*") {
          if (const auto pit = pkg_envs_.find(imp->package_name); pit != pkg_envs_.end()) {
            out.envs.push_back(&pit->second);
          }
          out.wildcard_pkg_names.push_back(imp->package_name);
        } else {
          out.explicit_sym_pkgs.insert_or_assign(imp->symbol_name, imp->package_name);
        }
      }
    }
    return out;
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
      classes_.insert_or_assign(qual_key, &cls);
    } else {
      classes_.try_emplace(qual_key, &cls);
    }

    if (const auto oit = bare_class_owners_.find(local_key); oit != bare_class_owners_.end()) {
      if (oit->second != owner_key) {
        colliding_class_names_.insert(local_key);
        classes_.erase(local_key);
      } else if (!colliding_class_names_.contains(local_key)) {
        if (!is_bare_nested_alias) {
          classes_.insert_or_assign(local_key, &cls);
        } else if (!top_level_classes_.contains(local_key)) {
          classes_.try_emplace(local_key, &cls);
        }
      }
    } else {
      bare_class_owners_.emplace(local_key, owner_key);
      if (!colliding_class_names_.contains(local_key)) {
        if (!is_bare_nested_alias) {
          classes_.insert_or_assign(local_key, &cls);
        } else if (!top_level_classes_.contains(local_key)) {
          classes_.try_emplace(local_key, &cls);
        }
      }
    }
    if (!is_bare_nested_alias) {
      top_level_classes_.insert(local_key);
    }
  }

  void IndexClassDeclRec(
      const ClassDecl& cls, std::string_view pkg_name, std::string_view prefix,
      const ElabScopeEnv* owner_pkg_env, const std::vector<const ElabScopeEnv*>& owner_pkg_imports,
      const std::vector<std::string>& owner_pkg_wildcard_names,
      const std::unordered_map<std::string, std::string>& owner_pkg_explicit_imports,
      bool is_module_scope, std::unordered_map<std::string, const ClassDecl*>& local_classes,
      std::unordered_set<std::string>& local_top_level, uint32_t depth = 0u) {
    if (depth > kMaxNestedClassDepth) {
      return;
    }
    all_indexed_classes_.push_back(&cls);
    std::string qual;
    if (prefix.empty()) {
      RegisterClassKey(cls.name, pkg_name, cls, /*is_bare_nested_alias=*/false);
      if (local_top_level.insert(cls.name).second) {
        local_classes.insert_or_assign(cls.name, &cls);
      }
    } else {
      qual = std::string(prefix) + "::" + cls.name;
      RegisterClassKey(qual, pkg_name, cls, /*is_bare_nested_alias=*/false);
      RegisterClassKey(cls.name, pkg_name, cls, /*is_bare_nested_alias=*/true);
      local_classes.emplace(qual, &cls);
      local_classes.try_emplace(cls.name, &cls);
    }
    if (!pkg_name.empty()) {
      class_pkg_names_.insert_or_assign(&cls, std::string(pkg_name));
    }
    if (owner_pkg_env != nullptr) {
      class_pkg_envs_.emplace(&cls, owner_pkg_env);
    }
    if (!owner_pkg_imports.empty()) {
      class_pkg_imports_.emplace(&cls, owner_pkg_imports);
    }
    if (!owner_pkg_wildcard_names.empty()) {
      class_pkg_wildcard_names_.emplace(&cls, owner_pkg_wildcard_names);
    }
    if (!owner_pkg_explicit_imports.empty()) {
      class_pkg_explicit_imports_.emplace(&cls, owner_pkg_explicit_imports);
    }
    if (is_module_scope) {
      module_local_classes_.insert(&cls);
    }
    const std::string_view next_prefix = prefix.empty() ? std::string_view(cls.name) : qual;
    for (const ClassDecl& nested : cls.nested_classes) {
      enclosing_class_.insert_or_assign(&nested, &cls);
      IndexClassDeclRec(nested, pkg_name, next_prefix, owner_pkg_env, owner_pkg_imports,
                        owner_pkg_wildcard_names, owner_pkg_explicit_imports, is_module_scope,
                        local_classes, local_top_level, depth + 1u);
    }
  }

  void IndexClassesAndOobMethods(
      const std::vector<ModuleItem>& items, std::string_view pkg_name,
      const ElabScopeEnv* owner_pkg_env, const std::vector<const ElabScopeEnv*>& owner_pkg_imports,
      const std::vector<std::string>& owner_pkg_wildcard_names,
      const std::unordered_map<std::string, std::string>& owner_pkg_explicit_imports,
      bool is_module_scope) {
    std::unordered_map<std::string, const ClassDecl*> local_classes;
    std::unordered_set<std::string> local_top_level;
    for (const ModuleItem& item : items) {
      if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
        IndexClassDeclRec(*cls, pkg_name, "", owner_pkg_env, owner_pkg_imports,
                          owner_pkg_wildcard_names, owner_pkg_explicit_imports, is_module_scope,
                          local_classes, local_top_level, 0u);
      }
    }
    for (const ModuleItem& item : items) {
      if (const auto* sub = std::get_if<SubprogramDecl>(&item.node); sub != nullptr) {
        const size_t sep = sub->name.rfind("::");
        if (sep != std::string::npos) {
          const std::string cls_name = sub->name.substr(0, sep);
          if (const auto it = local_classes.find(cls_name); it != local_classes.end()) {
            out_of_block_methods_[it->second].push_back(sub);
            if (!it->second->params.empty()) {
              param_class_oob_methods_.insert(sub);
            }
          }
        }
      } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
        IndexClassesAndOobMethods(gif->then_items, pkg_name, owner_pkg_env, owner_pkg_imports,
                                  owner_pkg_wildcard_names, owner_pkg_explicit_imports,
                                  is_module_scope);
        IndexClassesAndOobMethods(gif->else_items, pkg_name, owner_pkg_env, owner_pkg_imports,
                                  owner_pkg_wildcard_names, owner_pkg_explicit_imports,
                                  is_module_scope);
      } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
        IndexClassesAndOobMethods(gfor->body_items, pkg_name, owner_pkg_env, owner_pkg_imports,
                                  owner_pkg_wildcard_names, owner_pkg_explicit_imports,
                                  is_module_scope);
      }
    }
  }

  struct BaseEvalEnvKey {
    const ElabScopeEnv* active_pkg_env = nullptr;
    std::vector<const ElabScopeEnv*> imported_pkgs;
    std::vector<std::pair<std::string, std::string>> explicit_sym_pkgs;

    bool operator==(const BaseEvalEnvKey&) const noexcept = default;
  };

  struct BaseEvalEnvKeyHash {
    [[nodiscard]] size_t operator()(const BaseEvalEnvKey& k) const noexcept {
      auto hash_combine = [](size_t& h, size_t v) noexcept {
        h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6u) + (h >> 2u);
      };
      size_t h = std::hash<const ElabScopeEnv*>{}(k.active_pkg_env);
      for (const ElabScopeEnv* p : k.imported_pkgs) {
        hash_combine(h, std::hash<const ElabScopeEnv*>{}(p));
      }
      for (const auto& [sym, pname] : k.explicit_sym_pkgs) {
        hash_combine(h, std::hash<std::string_view>{}(sym));
        hash_combine(h, std::hash<std::string_view>{}(pname));
      }
      return h;
    }
  };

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

  [[nodiscard]] bool MatchesBaseKey(const BaseEvalEnvKey& key,
                                    const SubstEnv& senv) const noexcept {
    if (key.active_pkg_env != active_pkg_env_ ||
        key.imported_pkgs.size() != senv.imported_pkgs.size() ||
        key.explicit_sym_pkgs.size() != senv.explicit_imported_sym_pkgs.size()) {
      return false;
    }
    if (key.imported_pkgs != senv.imported_pkgs) {
      return false;
    }
    for (const auto& [sym, pname] : key.explicit_sym_pkgs) {
      const auto it = senv.explicit_imported_sym_pkgs.find(sym);
      if (it == senv.explicit_imported_sym_pkgs.end() || it->second != pname) {
        return false;
      }
    }
    return true;
  }

  [[nodiscard]] const ElabScopeEnv* GetBaseEvalEnv(const SubstEnv& senv) const {
    if (active_pkg_env_ == nullptr && senv.imported_pkgs.empty() &&
        senv.explicit_imported_sym_pkgs.empty()) {
      return &unit_scope_;
    }
    if (last_base_key_ != nullptr && MatchesBaseKey(*last_base_key_, senv)) {
      return last_base_env_;
    }

    BaseEvalEnvKey key;
    key.active_pkg_env = active_pkg_env_;
    key.imported_pkgs = senv.imported_pkgs;
    if (!senv.explicit_imported_sym_pkgs.empty()) {
      key.explicit_sym_pkgs.reserve(senv.explicit_imported_sym_pkgs.size());
      for (const auto& [sym, pname] : senv.explicit_imported_sym_pkgs) {
        key.explicit_sym_pkgs.emplace_back(sym, pname);
      }
      std::ranges::sort(key.explicit_sym_pkgs);
    }

    if (const auto it = base_eval_env_cache_.find(key); it != base_eval_env_cache_.end()) {
      last_base_key_ = &it->first;
      last_base_env_ = it->second.get();
      return last_base_env_;
    }

    auto env = std::make_unique<ElabScopeEnv>();
    env->parent = &unit_scope_;
    auto merge_scope = [&](const ElabScopeEnv* scope, bool as_wildcard_alias) {
      if (scope == nullptr) {
        return;
      }
      for (const auto& [k, v] : scope->params) {
        env->params.insert_or_assign(k, v);
      }
      if (const auto* sr = scope->RareOrNull(); sr != nullptr) {
        for (const auto& [k, v] : sr->array_params) {
          env->ArrayParams().insert_or_assign(k, v);
        }
        for (const auto& [k, v] : sr->aggregate_params) {
          env->AggregateParams().insert_or_assign(k, v);
        }
        for (const auto& [k, v] : sr->param_types) {
          env->ParamTypes().insert_or_assign(k, v);
        }
        for (const auto& [k, v] : sr->typedefs) {
          env->Typedefs().insert_or_assign(k, v);
        }
        for (const auto& [k, v] : sr->enums) {
          env->Enums().insert_or_assign(k, v);
        }
        for (const auto& [k, v] : sr->functions) {
          env->Functions().insert_or_assign(k, v);
        }
        for (const auto& [k, v] : sr->scoped_const_aliases) {
          auto& dst = env->ScopedConstAliases();
          if (as_wildcard_alias) {
            const auto existing = dst.find(k);
            if (existing == dst.end() || existing->second.is_wildcard) {
              dst.insert_or_assign(k, ScopedConstAlias{v.target_key, /*is_wildcard=*/true});
            }
          } else {
            dst.insert_or_assign(k, v);
          }
        }
      }
    };
    for (const ElabScopeEnv* imp : senv.imported_pkgs) {
      merge_scope(imp, /*as_wildcard_alias=*/true);
    }
    for (const auto& [sym, pname] : key.explicit_sym_pkgs) {
      if (const auto pit = pkg_envs_.find(pname); pit != pkg_envs_.end()) {
        if (const ScopedConstAlias* alias = pit->second.FindScopedConstAlias(sym);
            alias != nullptr) {
          env->ScopedConstAliases().insert_or_assign(
              sym, ScopedConstAlias{alias->target_key, /*is_wildcard=*/false});
        }
      }
    }
    merge_scope(active_pkg_env_, /*as_wildcard_alias=*/false);

    auto [ins_it, _] = base_eval_env_cache_.emplace(std::move(key), std::move(env));
    last_base_key_ = &ins_it->first;
    last_base_env_ = ins_it->second.get();
    return last_base_env_;
  }

  template <typename Fn>
  decltype(auto) WithFullEvalEnv(const SubstEnv& senv, Fn&& fn) const {
    const ElabScopeEnv* base_env = GetBaseEvalEnv(senv);
    if (!senv.HasLocalBindings()) {
      return fn(*base_env);
    }
    struct ScopedOverlayParent {
      const ElabScopeEnv*& slot;
      const ElabScopeEnv* saved;
      ScopedOverlayParent(const ElabScopeEnv*& s, const ElabScopeEnv* next) noexcept
          : slot(s), saved(s) {
        slot = next;
      }
      ~ScopedOverlayParent() noexcept { slot = saved; }
      ScopedOverlayParent(const ScopedOverlayParent&) = delete;
      ScopedOverlayParent& operator=(const ScopedOverlayParent&) = delete;
    } overlay_guard(senv.overlay.parent, base_env);
    return fn(senv.overlay);
  }

  Result<int64_t> EvalConstI64(const Expr& e, const SubstEnv& senv) const {
    return WithFullEvalEnv(senv, [&](const ElabScopeEnv& env) -> Result<int64_t> {
      return EvalElabConstI64(e, env, pkg_envs_);
    });
  }

  Result<ConstValue> EvalConstVal(const Expr& e, const SubstEnv& senv,
                                  const ResolvedType* target_rt = nullptr) const {
    Result<ConstValue> res =
        WithFullEvalEnv(senv, [&](const ElabScopeEnv& full_env) -> Result<ConstValue> {
          if (const auto* pat = std::get_if<AssignPatternExpr>(&e.node); pat != nullptr) {
            return EvalElabAssignPattern(*pat, target_rt, full_env, pkg_envs_, e.loc);
          }
          const std::optional<uint32_t> ctx_w =
              (target_rt != nullptr && target_rt->is_packed && target_rt->width > 0u)
                  ? std::optional<uint32_t>{target_rt->width}
                  : std::nullopt;
          return EvalElabConst(e, full_env, pkg_envs_, ctx_w, std::nullopt);
        });
    if (!res.has_value()) {
      return res;
    }
    if (target_rt != nullptr && target_rt->kind != BaseTypeKind::kReal &&
        target_rt->kind != BaseTypeKind::kString && target_rt->is_packed && target_rt->width > 0u) {
      if (const auto* dv = std::get_if<double>(&(*res)); dv != nullptr) {
        if (const auto rounded = RoundDoubleToI64Class(*dv); rounded.has_value()) {
          *res = Logic4::FromI64(target_rt->width, *rounded, target_rt->is_signed);
        }
      } else if (auto* lv = std::get_if<Logic4>(&(*res)); lv != nullptr) {
        Logic4 sized = lv->Resize(target_rt->width, lv->IsSigned())
                           .Resize(target_rt->width, target_rt->is_signed);
        if (!target_rt->four_state) {
          sized = sized.ToTwoState();
        }
        *res = std::move(sized);
      }
    }
    return res;
  }

  Result<AggregateConstValue> EvalAggregateVal(
      const Expr& e, const SubstEnv& senv, const ResolvedType* target_rt = nullptr,
      const std::vector<ResolvedUnpackedDim>* target_dims = nullptr) const {
    return WithFullEvalEnv(senv, [&](const ElabScopeEnv& full_env) -> Result<AggregateConstValue> {
      return EvalElabAggregateConst(e, full_env, pkg_envs_, target_rt, target_dims);
    });
  }

  bool BindParamToSubstEnv(const ParamDecl& pd, SubstEnv& local_env, uint32_t depth = 0u) {
    if (depth > 32u) {
      return false;
    }
    if (pd.is_type_param) {
      if (pd.has_default_type) {
        local_env.SetTypeParam(pd.name, ResolveSimpleType(pd.type, local_env, depth));
        return true;
      }
      return false;
    }
    if (pd.default_value == nullptr) {
      return false;
    }
    const bool has_explicit_type = HasExplicitParamType(pd.type);
    ResolvedType prt = ResolveSimpleType(pd.type, local_env, depth);
    std::vector<ResolvedUnpackedDim> udims;
    if (!pd.unpacked_dims.empty()) {
      auto ur = WithFullEvalEnv(local_env, [&](const ElabScopeEnv& full_env) {
        return ResolveUnpackedDimsElab(pd.unpacked_dims, full_env, pkg_envs_);
      });
      if (ur.has_value()) {
        udims = std::move(*ur);
      }
    }
    if (!prt.unpacked_dims.empty()) {
      udims.insert(udims.end(), prt.unpacked_dims.begin(), prt.unpacked_dims.end());
      prt.unpacked_dims.clear();
    }
    const bool is_unpacked_agg = !udims.empty() || (!prt.is_packed && !prt.struct_fields.empty());
    if (is_unpacked_agg) {
      if (auto agg = EvalAggregateVal(*pd.default_value, local_env, &prt,
                                      udims.empty() ? nullptr : &udims);
          agg.has_value()) {
        local_env.SetAggParam(pd.name, std::move(*agg));
        local_env.SetParamType(pd.name, std::move(prt));
        return true;
      }
      return false;
    }
    if (const auto* sl = std::get_if<StringLiteralExpr>(&pd.default_value->node); sl != nullptr) {
      local_env.SetStrParam(pd.name, sl->value);
      return true;
    }
    if (!has_explicit_type) {
      if (auto agg = EvalAggregateVal(*pd.default_value, local_env, nullptr, nullptr);
          agg.has_value() && !agg->IsScalar()) {
        local_env.SetAggParam(pd.name, std::move(*agg));
        return true;
      }
    }
    if (auto cv = EvalConstVal(*pd.default_value, local_env, has_explicit_type ? &prt : nullptr);
        cv.has_value()) {
      if (const auto* sv = std::get_if<std::string>(&(*cv)); sv != nullptr) {
        local_env.SetStrParam(pd.name, *sv);
        return true;
      }
      if (const auto* lv = std::get_if<Logic4>(&(*cv)); lv != nullptr) {
        local_env.SetValParam(pd.name, *lv);
        if (has_explicit_type) {
          local_env.SetParamType(pd.name, std::move(prt));
        }
        return true;
      }
    }
    return false;
  }

  void BindEnumMembersToSubstEnv(const DataType& dt, SubstEnv& local_env) {
    if (dt.kind != BaseTypeKind::kEnum) {
      return;
    }
    uint32_t width = 32u;
    bool is_signed = true;
    if (dt.enum_base != nullptr) {
      const ResolvedType brt = ResolveSimpleType(*dt.enum_base, local_env);
      width = (brt.width > 0u) ? brt.width : 32u;
      is_signed = brt.is_signed;
    }
    int64_t next_val = 0;
    for (const EnumMemberDecl& em : dt.enum_members) {
      std::vector<std::string> names;
      if (em.range_start != nullptr) {
        auto first_n = EvalConstI64(*em.range_start, local_env);
        if (!first_n.has_value()) {
          continue;
        }
        int64_t lo = 0;
        int64_t hi = 0;
        if (em.range_end != nullptr) {
          auto hi_res = EvalConstI64(*em.range_end, local_env);
          if (!hi_res.has_value()) {
            continue;
          }
          lo = *first_n;
          hi = *hi_res;
        } else {
          if (*first_n <= 0) {
            continue;
          }
          lo = 0;
          hi = *first_n - 1;
        }
        const int64_t span = (lo <= hi) ? (hi - lo) : (lo - hi);
        if (span > 65536) {
          continue;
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

      int64_t cur_val = next_val;
      std::optional<Logic4> explicit_lv;
      if (em.value != nullptr) {
        if (auto cv = EvalConstVal(*em.value, local_env); cv.has_value()) {
          if (const auto* lv = std::get_if<Logic4>(&(*cv)); lv != nullptr) {
            explicit_lv = lv->Resize(width, lv->IsSigned()).Resize(width, is_signed);
            if (const auto u = lv->Resize(64u, lv->IsSigned()).ToU64(); u.has_value()) {
              cur_val = static_cast<int64_t>(*u);
            }
          }
        }
      }
      for (size_t i = 0; i < names.size(); ++i) {
        Logic4 elem_lv = (i == 0u && explicit_lv.has_value())
                             ? *explicit_lv
                             : Logic4::FromI64(width, cur_val, is_signed);
        local_env.SetValParam(names[i], std::move(elem_lv));
        ++cur_val;
      }
      next_val = cur_val;
    }
  }

  void BindClassLocalMembers(const ClassDecl& cls, SubstEnv& local_env, uint32_t depth = 0u,
                             std::string_view spec_key = {}) {
    if (depth > 32u) {
      return;
    }
    const BindingLocalKey key{.cls = &cls, .spec_key = std::string(spec_key)};
    if (!binding_locals_.insert(key).second) {
      return;
    }
    struct BindingLocalGuard {
      std::unordered_set<BindingLocalKey, BindingLocalKeyHash>& set;
      const BindingLocalKey& key;
      ~BindingLocalGuard() { set.erase(key); }
    } bl_guard{binding_locals_, key};

    std::vector<const ParamDecl*> unresolved_local_params;
    for (const ParamDecl& lp : cls.local_params) {
      if (!BindParamToSubstEnv(lp, local_env, depth)) {
        unresolved_local_params.push_back(&lp);
      }
    }
    for (const TypedefDecl& td : cls.typedefs) {
      ResolvedType trt = ResolveSimpleType(td.type, local_env, depth);
      if (!td.unpacked_dims.empty()) {
        auto ur = WithFullEvalEnv(local_env, [&](const ElabScopeEnv& fenv) {
          return ResolveUnpackedDimsElab(td.unpacked_dims, fenv, pkg_envs_);
        });
        if (ur.has_value()) {
          trt.unpacked_dims.insert(trt.unpacked_dims.end(), ur->begin(), ur->end());
        }
      }
      if (td.type.kind == BaseTypeKind::kEnum) {
        BindEnumMembersToSubstEnv(td.type, local_env);
      }
      local_env.SetTypeParam(td.name, std::move(trt));
    }
    for (const VarDecl& f : cls.fields) {
      if (f.type.kind == BaseTypeKind::kEnum) {
        BindEnumMembersToSubstEnv(f.type, local_env);
      }
    }
    // Second pass for `localparam`s that reference enum literals declared in `typedefs`/`fields`.
    for (const ParamDecl* lp : unresolved_local_params) {
      (void)BindParamToSubstEnv(*lp, local_env, depth);
    }
  }

  void MergeClassImportsIntoEnv(const ClassDecl& cls, SubstEnv& senv) const {
    if (const auto imp_it = class_pkg_imports_.find(&cls); imp_it != class_pkg_imports_.end()) {
      for (const ElabScopeEnv* p : imp_it->second) {
        if (std::ranges::find(senv.imported_pkgs, p) == senv.imported_pkgs.end()) {
          senv.imported_pkgs.push_back(p);
        }
      }
    }
    if (const auto wn_it = class_pkg_wildcard_names_.find(&cls);
        wn_it != class_pkg_wildcard_names_.end()) {
      for (const std::string& pn : wn_it->second) {
        if (std::ranges::find(senv.wildcard_imported_pkg_names, pn) ==
            senv.wildcard_imported_pkg_names.end()) {
          senv.wildcard_imported_pkg_names.push_back(pn);
        }
      }
    }
    if (const auto ei_it = class_pkg_explicit_imports_.find(&cls);
        ei_it != class_pkg_explicit_imports_.end()) {
      for (const auto& [sym, pn] : ei_it->second) {
        senv.explicit_imported_sym_pkgs.try_emplace(sym, pn);
      }
    }
    for (const ImportDecl& imp : cls.imports) {
      if (const auto pit = pkg_envs_.find(imp.package_name); pit != pkg_envs_.end()) {
        if (std::ranges::find(senv.imported_pkgs, &pit->second) == senv.imported_pkgs.end()) {
          senv.imported_pkgs.push_back(&pit->second);
        }
      }
      if (imp.symbol_name == "*") {
        senv.wildcard_imported_pkg_names.push_back(imp.package_name);
      } else {
        senv.explicit_imported_sym_pkgs.insert_or_assign(imp.symbol_name, imp.package_name);
      }
    }
  }

  void SeedEnclosingClassEnv(const ClassDecl& cls, SubstEnv& senv) {
    std::vector<const ClassDecl*> chain;
    std::unordered_set<const ClassDecl*> visited;
    visited.insert(&cls);
    const ClassDecl* cur = &cls;
    while (chain.size() < kMaxNestedClassDepth) {
      const auto it = enclosing_class_.find(cur);
      if (it == enclosing_class_.end() || it->second == nullptr ||
          !visited.insert(it->second).second) {
        break;
      }
      chain.push_back(it->second);
      cur = it->second;
    }
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
      const ClassDecl* enc = *it;
      MergeClassImportsIntoEnv(*enc, senv);
      for (const ParamDecl& p : enc->params) {
        (void)BindParamToSubstEnv(p, senv);
      }
      BindClassLocalMembers(*enc, senv);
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
    return known_pkg_names_.contains(key) || pkg_envs_.contains(key) ||
           pkg_internal_envs_.contains(key);
  }

  [[nodiscard]] std::pair<std::string, const ClassDecl*> FindClassDeclWithKey(
      std::string_view name, std::string_view qualifier, const SubstEnv* senv = nullptr) const {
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
      if (senv != nullptr) {
        if (const auto sit = senv->explicit_imported_sym_pkgs.find(qstr);
            sit != senv->explicit_imported_sym_pkgs.end()) {
          if (const auto pit = pkg_classes_.find(sit->second); pit != pkg_classes_.end()) {
            if (const auto cit = pit->second.find(qual); cit != pit->second.end()) {
              return {CanonicalClassKey(sit->second, qual), cit->second};
            }
          }
        }
        for (auto it = senv->wildcard_imported_pkg_names.rbegin();
             it != senv->wildcard_imported_pkg_names.rend(); ++it) {
          if (const auto pit = pkg_classes_.find(*it); pit != pkg_classes_.end()) {
            if (const auto cit = pit->second.find(qual); cit != pit->second.end()) {
              return {CanonicalClassKey(*it, qual), cit->second};
            }
          }
        }
      }
      if (const auto it = classes_.find(qual); it != classes_.end()) {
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
    if (senv != nullptr) {
      if (const auto sit = senv->explicit_imported_sym_pkgs.find(local_name);
          sit != senv->explicit_imported_sym_pkgs.end()) {
        if (const auto pit = pkg_classes_.find(sit->second); pit != pkg_classes_.end()) {
          if (const auto cit = pit->second.find(local_name); cit != pit->second.end()) {
            return {CanonicalClassKey(sit->second, local_name), cit->second};
          }
        }
      }
      for (auto it = senv->wildcard_imported_pkg_names.rbegin();
           it != senv->wildcard_imported_pkg_names.rend(); ++it) {
        if (const auto pit = pkg_classes_.find(*it); pit != pkg_classes_.end()) {
          if (const auto cit = pit->second.find(local_name); cit != pit->second.end()) {
            return {CanonicalClassKey(*it, local_name), cit->second};
          }
        }
      }
    }

    // 4. Bare unambiguous class lookup (with `$unit` fallback).
    if (const auto it = classes_.find(local_name); it != classes_.end()) {
      return {it->first, it->second};
    }
    if (const auto pit = pkg_classes_.find(""); pit != pkg_classes_.end()) {
      if (const auto cit = pit->second.find(local_name); cit != pit->second.end()) {
        return {CanonicalClassKey("", local_name), cit->second};
      }
    }
    return {local_name, nullptr};
  }

  [[nodiscard]] const ClassDecl* FindClassDecl(std::string_view name, std::string_view qualifier,
                                               const SubstEnv* senv = nullptr) const {
    return FindClassDeclWithKey(name, qualifier, senv).second;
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
    const size_t added_dims = new_packed_dims.size();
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
    if (dt.kind == BaseTypeKind::kLogic || dt.kind == BaseTypeKind::kBit) {
      rt.packed_elem_signed_mask = 0;
    } else {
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
    const std::string key(name);
    if (senv.HasTypeParam(key)) {
      return true;
    }
    if (classes_.contains(key) || colliding_class_names_.contains(key)) {
      return true;
    }
    if (active_pkg_env_ != nullptr && active_pkg_env_->FindTypedef(key) != nullptr) {
      return true;
    }
    if (unit_scope_.FindTypedef(key) != nullptr) {
      return true;
    }
    for (const auto& [pname, penv] : pkg_envs_) {
      (void)pname;
      if (penv.FindTypedef(key) != nullptr) {
        return true;
      }
    }
    return false;
  }

  struct ScopedChainResult {
    std::string_view pkg_qual;
    std::string cur_qual;
    SubstEnv env;
    const ClassDecl* last_cls = nullptr;
    bool has_env = false;
  };

  ScopedChainResult WalkScopedClassChain(std::string_view raw_pkg_name,
                                         std::span<const ScopeSegment> raw_segments,
                                         const SubstEnv& senv, uint32_t depth) {
    ScopedChainResult res;
    if (depth >= 32u) {
      return res;
    }
    struct SegRef {
      std::string_view name;
      const std::vector<ClassParamArg>* args = nullptr;
    };
    static const std::vector<ClassParamArg> kEmptyArgs;
    std::vector<SegRef> segs;
    segs.reserve(raw_segments.size() + 1u);
    if (!raw_pkg_name.empty()) {
      if (IsKnownPackageName(raw_pkg_name) || raw_pkg_name == "$unit") {
        res.pkg_qual = raw_pkg_name;
      } else {
        segs.push_back(SegRef{.name = raw_pkg_name, .args = &kEmptyArgs});
      }
    }
    for (const ScopeSegment& s : raw_segments) {
      const std::vector<ClassParamArg>& sargs = s.param_args;
      segs.push_back(SegRef{.name = s.name, .args = &sargs});
    }
    if (segs.empty()) {
      return res;
    }

    std::string cur_spec_key;
    for (size_t si = 0; si < segs.size(); ++si) {
      if (!res.cur_qual.empty()) {
        res.cur_qual.append("::");
      }
      res.cur_qual.append(segs[si].name);
      const SubstEnv* enc_ptr = res.has_env ? &res.env : nullptr;
      const ClassDecl* scls = FindClassDecl(res.cur_qual, res.pkg_qual, &senv);
      if (scls == nullptr && res.last_cls != nullptr) {
        for (const ClassDecl& nested : res.last_cls->nested_classes) {
          if (nested.name == segs[si].name) {
            scls = &nested;
            break;
          }
        }
      }
      if (scls == nullptr) {
        if (!segs[si].args->empty()) {
          (void)RegisterSpec(res.cur_qual, *segs[si].args, senv, res.pkg_qual, enc_ptr);
        }
        res.last_cls = nullptr;
        return res;
      }
      SubstEnv next_env;
      if (!scls->params.empty()) {
        const std::string mangled =
            RegisterSpec(res.cur_qual, *segs[si].args, senv, res.pkg_qual, enc_ptr);
        cur_spec_key = mangled;
        if (const auto sit = specs_.find(mangled); sit != specs_.end()) {
          next_env = BuildSubstEnv(*scls, sit->second, enc_ptr);
        } else {
          if (enc_ptr != nullptr) {
            next_env = *enc_ptr;
          } else {
            SeedEnclosingClassEnv(*scls, next_env);
          }
          MergeClassImportsIntoEnv(*scls, next_env);
          if (!resolving_defaults_.contains(scls)) {
            for (const ParamDecl& p : scls->params) {
              (void)BindParamToSubstEnv(p, next_env, depth + 1u);
            }
          }
        }
      } else {
        if (enc_ptr != nullptr) {
          next_env = *enc_ptr;
        } else {
          SeedEnclosingClassEnv(*scls, next_env);
        }
        MergeClassImportsIntoEnv(*scls, next_env);
      }

      const ElabScopeEnv* prev_pkg = active_pkg_env_;
      std::string prev_pkg_name = active_pkg_name_;
      if (const auto pit = class_pkg_envs_.find(scls); pit != class_pkg_envs_.end()) {
        active_pkg_env_ = pit->second;
      }
      if (const auto pnit = class_pkg_names_.find(scls); pnit != class_pkg_names_.end()) {
        active_pkg_name_ = pnit->second;
      } else {
        active_pkg_name_.clear();
      }
      struct PkgRestore {
        const ElabScopeEnv*& env_slot;
        std::string& name_slot;
        const ElabScopeEnv* prev_env;
        std::string prev_name;
        ~PkgRestore() noexcept {
          env_slot = prev_env;
          name_slot = std::move(prev_name);
        }
      } restore{active_pkg_env_, active_pkg_name_, prev_pkg, std::move(prev_pkg_name)};

      BindClassLocalMembers(*scls, next_env, depth + 1u, cur_spec_key);
      res.env = std::move(next_env);
      res.last_cls = scls;
      res.has_env = true;
    }
    return res;
  }

  std::optional<ResolvedType> ResolveClassScopedChain(std::string_view raw_pkg_name,
                                                      std::span<const ScopeSegment> raw_segments,
                                                      std::string_view member_name,
                                                      const SubstEnv& senv, uint32_t depth) {
    ScopedChainResult chain = WalkScopedClassChain(raw_pkg_name, raw_segments, senv, depth);
    if (chain.last_cls == nullptr) {
      return std::nullopt;
    }
    bool is_own_type_member = false;
    for (const ParamDecl& p : chain.last_cls->params) {
      if (p.is_type_param && p.name == member_name) {
        is_own_type_member = true;
        break;
      }
    }
    if (!is_own_type_member) {
      for (const ParamDecl& lp : chain.last_cls->local_params) {
        if (lp.is_type_param && lp.name == member_name) {
          is_own_type_member = true;
          break;
        }
      }
    }
    if (!is_own_type_member) {
      for (const TypedefDecl& td : chain.last_cls->typedefs) {
        if (td.name == member_name) {
          is_own_type_member = true;
          break;
        }
      }
    }
    if (!is_own_type_member) {
      return std::nullopt;
    }
    if (const ResolvedType* rt = chain.env.FindTypeParam(std::string(member_name)); rt != nullptr) {
      return *rt;
    }
    return std::nullopt;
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
      if (!dt.scope_segments.empty()) {
        if (auto resolved = ResolveClassScopedChain(dt.package_name, dt.scope_segments,
                                                    dt.type_name, senv, depth);
            resolved.has_value()) {
          return finalize_named(std::move(*resolved));
        }
      } else if (!dt.package_name.empty()) {
        if (const auto pit = pkg_envs_.find(dt.package_name); pit != pkg_envs_.end()) {
          if (const auto* t = pit->second.FindTypedef(dt.type_name); t != nullptr) {
            return finalize_named(*t);
          }
        }
        if (!IsKnownPackageName(dt.package_name) && dt.package_name != "$unit") {
          if (auto resolved =
                  ResolveClassScopedChain(dt.package_name, {}, dt.type_name, senv, depth);
              resolved.has_value()) {
            return finalize_named(std::move(*resolved));
          }
        }
      } else {
        if (const ResolvedType* rt = senv.FindTypeParam(dt.type_name); rt != nullptr) {
          return finalize_named(*rt);
        }
        if (active_pkg_env_ != nullptr) {
          if (const auto* t = active_pkg_env_->FindTypedef(dt.type_name); t != nullptr) {
            return finalize_named(*t);
          }
        }
        if (const auto* ut = unit_scope_.FindTypedef(dt.type_name); ut != nullptr) {
          return finalize_named(*ut);
        }
        for (auto it = senv.imported_pkgs.rbegin(); it != senv.imported_pkgs.rend(); ++it) {
          if (*it != nullptr) {
            if (const auto* t = (*it)->FindTypedef(dt.type_name); t != nullptr) {
              return finalize_named(*t);
            }
          }
        }
        for (const auto& [pname, penv] : pkg_envs_) {
          (void)pname;
          if (const auto* pt = penv.FindTypedef(dt.type_name); pt != nullptr) {
            return finalize_named(*pt);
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

    if (dt.kind == BaseTypeKind::kNamed) {
      if (!dt.scope_segments.empty()) {
        rt.type_name = ResolveScopedNestedClassHandle(
            dt.package_name, dt.scope_segments, dt.type_name, dt.class_param_args, senv, depth);
      } else if (!dt.class_param_args.empty()) {
        rt.type_name = RegisterSpec(dt.type_name, dt.class_param_args, senv, dt.package_name);
      } else if (!dt.package_name.empty() || !senv.HasTypeParam(dt.type_name)) {
        auto [base_key, cls] = FindClassDeclWithKey(dt.type_name, dt.package_name, &senv);
        if (cls != nullptr) {
          if (!cls->params.empty()) {
            rt.type_name = RegisterSpec(dt.type_name, {}, senv, dt.package_name);
          } else if (base_key != dt.type_name) {
            rt.type_name = std::move(base_key);
          }
        }
      }
    } else if (dt.kind == BaseTypeKind::kVirtualInterface && !dt.class_param_args.empty()) {
      rt.type_name = WithFullEvalEnv(senv, [&](const ElabScopeEnv& eval_env) {
        return FormatVirtualInterfaceTypeName(dt.type_name, dt.class_param_args, modules_, eval_env,
                                              pkg_envs_);
      });
    }
    return rt;
  }

  std::string ResolveScopedNestedClassHandle(std::string_view raw_pkg_name,
                                             std::span<const ScopeSegment> raw_segments,
                                             std::string_view member_name,
                                             const std::vector<ClassParamArg>& member_args,
                                             const SubstEnv& senv, uint32_t depth = 0u) {
    ScopedChainResult chain = WalkScopedClassChain(raw_pkg_name, raw_segments, senv, depth);
    const std::string nested_name = chain.cur_qual.empty()
                                        ? std::string(member_name)
                                        : (chain.cur_qual + "::" + std::string(member_name));
    const SubstEnv* enc_ptr = chain.has_env ? &chain.env : nullptr;
    if (!member_args.empty()) {
      return RegisterSpec(nested_name, member_args, senv, chain.pkg_qual, enc_ptr);
    }
    auto [base_key, cls] = FindClassDeclWithKey(nested_name, chain.pkg_qual, &senv);
    if (cls != nullptr) {
      if (!cls->params.empty()) {
        return RegisterSpec(nested_name, {}, senv, chain.pkg_qual, enc_ptr);
      }
      if (base_key != member_name) {
        return std::move(base_key);
      }
    }
    return std::string(member_name);
  }

  ResolvedType ResolveIdentType(const IdentExpr& id, const SubstEnv& senv, uint32_t depth = 0) {
    if (id.scope_chain.empty()) {
      DataType ndt;
      ndt.kind = BaseTypeKind::kNamed;
      ndt.type_name = id.name;
      ndt.package_name = id.package_scope;
      return ResolveSimpleType(ndt, senv, depth);
    }
    std::string_view raw_pkg;
    std::span<const ScopeSegment> raw_segs = id.scope_chain;
    auto is_pkg_seg = [&](std::string_view name) {
      return IsKnownPackageName(name) || name == "$unit";
    };
    if (raw_segs.size() == 1u && raw_segs[0].param_args.empty() && is_pkg_seg(raw_segs[0].name)) {
      DataType ndt;
      ndt.kind = BaseTypeKind::kNamed;
      ndt.type_name = id.name;
      ndt.package_name = raw_segs[0].name;
      return ResolveSimpleType(ndt, senv, depth);
    }
    if (raw_segs[0].param_args.empty() && is_pkg_seg(raw_segs[0].name)) {
      raw_pkg = raw_segs[0].name;
      raw_segs = raw_segs.subspan(1u);
    }
    if (auto resolved = ResolveClassScopedChain(raw_pkg, raw_segs, id.name, senv, depth);
        resolved.has_value()) {
      return std::move(*resolved);
    }
    static const std::vector<ClassParamArg> kEmptyArgs;
    ResolvedType rt;
    rt.kind = BaseTypeKind::kNamed;
    rt.width = 64;
    rt.is_packed = false;
    rt.four_state = false;
    rt.type_name =
        ResolveScopedNestedClassHandle(raw_pkg, raw_segs, id.name, kEmptyArgs, senv, depth);
    return rt;
  }

  std::string RegisterSpec(const std::string& raw_base_name,
                           const std::vector<ClassParamArg>& ast_args, const SubstEnv& senv,
                           std::string_view qualifier = {},
                           const SubstEnv* enclosing_env = nullptr) {
    auto [base_name, cls_ptr] = FindClassDeclWithKey(raw_base_name, qualifier, &senv);
    if (cls_ptr == nullptr) {
      return raw_base_name;
    }
    const ClassDecl& cls = *cls_ptr;
    if (cls.params.empty()) {
      return base_name;
    }
    if (register_spec_depth_ >= 32u) {
      return base_name;
    }
    struct DepthGuard {
      uint32_t& depth;
      explicit DepthGuard(uint32_t& d) noexcept : depth(d) { ++depth; }
      ~DepthGuard() noexcept { --depth; }
    } depth_guard{register_spec_depth_};

    // Map explicitly provided arguments to `cls.params` indices (named or positional).
    std::vector<const ClassParamArg*> override_by_idx(cls.params.size(), nullptr);
    for (size_t i = 0; i < ast_args.size(); ++i) {
      const ClassParamArg& arg = ast_args[i];
      if (!arg.param_name.empty()) {
        for (size_t j = 0; j < cls.params.size(); ++j) {
          if (cls.params[j].name == arg.param_name) {
            // Empty named override `.P()` uses default value.
            if (arg.type_val != nullptr || arg.expr_val != nullptr) {
              override_by_idx[j] = &arg;
            }
            break;
          }
        }
      } else if (i < cls.params.size()) {
        override_by_idx[i] = &arg;
      }
    }

    // Phase 1: Evaluate explicit caller type arguments in the caller's environment BEFORE
    // inserting `&cls` into `resolving_defaults_`, so self-nested specializations such as
    // `Box#(Box#(logic [7:0])::elem_t)` and `Box#(Box#(logic [7:0])::elem_t)::elem_t` resolve.
    std::vector<std::optional<ResolvedType>> pre_eval_types(cls.params.size());
    for (size_t j = 0; j < cls.params.size(); ++j) {
      const ParamDecl& pdecl = cls.params[j];
      const ClassParamArg* arg = override_by_idx[j];
      if (arg == nullptr) {
        continue;
      }
      if (!pdecl.is_type_param && arg->is_type) {
        return base_name;
      }
      if (pdecl.is_type_param) {
        if (arg->is_type && arg->type_val != nullptr) {
          pre_eval_types[j] = ResolveSimpleType(*arg->type_val, senv);
        } else if (arg->expr_val != nullptr) {
          if (const auto* id = std::get_if<IdentExpr>(&arg->expr_val->node); id != nullptr) {
            pre_eval_types[j] = ResolveIdentType(*id, senv);
          } else {
            return base_name;
          }
        }
      }
    }

    // Phase 2: Guard `&cls` against self-referential default cycles before evaluating `cls`'s
    // parameter types and omitted defaults.
    if (!resolving_defaults_.insert(&cls).second) {
      return base_name;
    }
    struct Guard {
      std::unordered_set<const ClassDecl*>& set;
      const ClassDecl* ptr;
      ~Guard() { set.erase(ptr); }
    } guard{resolving_defaults_, &cls};

    // Build class-side environment for resolving `pdecl->type` and omitted defaults.
    struct ScopedActivePkgEnv {
      const ElabScopeEnv*& env_slot;
      std::string& name_slot;
      const ElabScopeEnv* saved_env;
      std::string saved_name;
      ScopedActivePkgEnv(const ElabScopeEnv*& es, std::string& ns, const ElabScopeEnv* next_env,
                         std::string next_name) noexcept
          : env_slot(es), name_slot(ns), saved_env(es), saved_name(std::move(ns)) {
        env_slot = next_env;
        name_slot = std::move(next_name);
      }
      ~ScopedActivePkgEnv() noexcept {
        env_slot = saved_env;
        name_slot = std::move(saved_name);
      }
      ScopedActivePkgEnv(const ScopedActivePkgEnv&) = delete;
      ScopedActivePkgEnv& operator=(const ScopedActivePkgEnv&) = delete;
    };

    const ElabScopeEnv* caller_pkg_env = active_pkg_env_;
    const std::string caller_pkg_name = active_pkg_name_;
    const ElabScopeEnv* owner_pkg_env = caller_pkg_env;
    std::string owner_pkg_name;
    if (const auto pit = class_pkg_envs_.find(&cls); pit != class_pkg_envs_.end()) {
      owner_pkg_env = pit->second;
    }
    if (const auto pnit = class_pkg_names_.find(&cls); pnit != class_pkg_names_.end()) {
      owner_pkg_name = pnit->second;
    }

    SubstEnv cls_param_env;
    {
      ScopedActivePkgEnv seed_scope(active_pkg_env_, active_pkg_name_, owner_pkg_env,
                                    owner_pkg_name);
      if (enclosing_env != nullptr) {
        cls_param_env = *enclosing_env;
      } else {
        SeedEnclosingClassEnv(cls, cls_param_env);
      }
      MergeClassImportsIntoEnv(cls, cls_param_env);
    }

    auto resolve_param_type_and_dims = [&](const ParamDecl& pdecl, ResolvedType& out_rt,
                                           std::vector<ResolvedUnpackedDim>& out_udims) {
      ScopedActivePkgEnv pkg_scope(active_pkg_env_, active_pkg_name_, owner_pkg_env,
                                   owner_pkg_name);
      out_rt = ResolveSimpleType(pdecl.type, cls_param_env);
      if (!pdecl.unpacked_dims.empty()) {
        auto ur = WithFullEvalEnv(cls_param_env, [&](const ElabScopeEnv& fenv) {
          return ResolveUnpackedDimsElab(pdecl.unpacked_dims, fenv, pkg_envs_);
        });
        if (ur.has_value()) {
          out_udims = std::move(*ur);
        }
      }
      if (!out_rt.unpacked_dims.empty()) {
        out_udims.insert(out_udims.end(), out_rt.unpacked_dims.begin(), out_rt.unpacked_dims.end());
        out_rt.unpacked_dims.clear();
      }
    };

    auto eval_value_expr_for_param =
        [&](const Expr& expr, const ParamDecl& pdecl, const ResolvedType& prt,
            const std::vector<ResolvedUnpackedDim>& pudims, const SubstEnv& eval_senv,
            const ElabScopeEnv* eval_pkg_env, const std::string& eval_pkg_name,
            ClassSpecArg& sa) -> bool {
      ScopedActivePkgEnv pkg_scope(active_pkg_env_, active_pkg_name_, eval_pkg_env, eval_pkg_name);
      const bool has_explicit_type = HasExplicitParamType(pdecl.type);
      const bool is_unpacked_agg =
          !pudims.empty() || (!prt.is_packed && !prt.struct_fields.empty());

      if (const auto* sl = std::get_if<StringLiteralExpr>(&expr.node); sl != nullptr) {
        sa.is_string = true;
        sa.string_val = sl->value;
        return true;
      }
      if (const auto* id = std::get_if<IdentExpr>(&expr.node); id != nullptr) {
        if (const std::string* sv = eval_senv.FindStrParam(id->name); sv != nullptr) {
          sa.is_string = true;
          sa.string_val = *sv;
          return true;
        }
      }

      if (is_unpacked_agg) {
        if (auto agg = EvalAggregateVal(expr, eval_senv, &prt, pudims.empty() ? nullptr : &pudims);
            agg.has_value()) {
          sa.is_aggregate = true;
          sa.aggregate_val = std::make_shared<const AggregateConstValue>(std::move(*agg));
          return true;
        }
        return false;
      }

      if (!has_explicit_type) {
        if (auto agg = EvalAggregateVal(expr, eval_senv, nullptr, nullptr);
            agg.has_value() && !agg->IsScalar()) {
          sa.is_aggregate = true;
          sa.aggregate_val = std::make_shared<const AggregateConstValue>(std::move(*agg));
          return true;
        }
      }

      if (auto cv = EvalConstVal(expr, eval_senv, has_explicit_type ? &prt : nullptr);
          cv.has_value()) {
        if (const auto* sv = std::get_if<std::string>(&(*cv)); sv != nullptr) {
          sa.is_string = true;
          sa.string_val = *sv;
          return true;
        }
        if (const auto* lv = std::get_if<Logic4>(&(*cv)); lv != nullptr) {
          sa.value_val = *lv;
          return true;
        }
        if (const auto* dv = std::get_if<double>(&(*cv)); dv != nullptr) {
          if (const auto rounded = RoundDoubleToI64Class(*dv); rounded.has_value()) {
            const uint32_t w = (has_explicit_type && prt.width > 0u) ? prt.width : 32u;
            const bool sg = has_explicit_type ? prt.is_signed : true;
            sa.value_val = Logic4::FromI64(w, *rounded, sg);
            return true;
          }
        }
      }
      return false;
    };

    std::vector<ClassSpecArg> resolved_args;
    resolved_args.reserve(cls.params.size());

    for (size_t j = 0; j < cls.params.size(); ++j) {
      const ParamDecl& pdecl = cls.params[j];
      ClassSpecArg sa;
      ResolvedType prt;
      std::vector<ResolvedUnpackedDim> pudims;
      if (!pdecl.is_type_param) {
        resolve_param_type_and_dims(pdecl, prt, pudims);
      }

      if (const ClassParamArg* arg = override_by_idx[j]; arg != nullptr) {
        if (pdecl.is_type_param) {
          if (!pre_eval_types[j].has_value()) {
            return base_name;
          }
          sa.is_type = true;
          sa.type_val = *pre_eval_types[j];
        } else if (arg->is_type) {
          return base_name;
        } else if (arg->expr_val != nullptr) {
          // Value parameter: NEVER fall through to `sa.is_type = true`!
          if (!eval_value_expr_for_param(*arg->expr_val, pdecl, prt, pudims, senv, caller_pkg_env,
                                         caller_pkg_name, sa)) {
            return base_name;
          }
        }
      } else {
        // Omitted parameter: evaluate default in `cls`'s scope with earlier bound params.
        if (pdecl.is_type_param) {
          if (!pdecl.has_default_type) {
            return base_name;
          }
          ScopedActivePkgEnv pkg_scope(active_pkg_env_, active_pkg_name_, owner_pkg_env,
                                       owner_pkg_name);
          sa.is_type = true;
          sa.type_val = ResolveSimpleType(pdecl.type, cls_param_env);
        } else if (pdecl.default_value != nullptr) {
          if (!eval_value_expr_for_param(*pdecl.default_value, pdecl, prt, pudims, cls_param_env,
                                         owner_pkg_env, owner_pkg_name, sa)) {
            return base_name;
          }
        } else {
          // Parameter has no default and was not supplied.
          return base_name;
        }
      }

      // Bind resolved slot into `cls_param_env` for dependent later parameters.
      if (pdecl.is_type_param || sa.is_type) {
        cls_param_env.SetTypeParam(pdecl.name, sa.type_val);
      } else if (sa.is_string) {
        cls_param_env.SetStrParam(pdecl.name, sa.string_val);
      } else if (sa.is_aggregate && sa.aggregate_val != nullptr) {
        cls_param_env.SetAggParam(pdecl.name, *sa.aggregate_val);
        cls_param_env.SetParamType(pdecl.name, prt);
      } else {
        cls_param_env.SetValParam(pdecl.name, sa.value_val);
        if (HasExplicitParamType(pdecl.type)) {
          cls_param_env.SetParamType(pdecl.name, prt);
        }
      }
      resolved_args.push_back(std::move(sa));
    }

    const std::string mangled = FormatClassSpecMangledName(base_name, resolved_args);
    if (!specs_.contains(mangled)) {
      ClassSpecialization spec{
          .mangled_name = mangled,
          .base_class_name = base_name,
          .args = std::move(resolved_args),
      };
      spec.class_guid = ComputeClassGUID(spec);
      specs_.emplace(mangled, std::move(spec));
      Enqueue(mangled);
    }
    return mangled;
  }

  SubstEnv BuildSubstEnv(const ClassDecl& cls, const ClassSpecialization& spec,
                         const SubstEnv* enclosing_env = nullptr) {
    SubstEnv senv;
    if (enclosing_env != nullptr) {
      senv = *enclosing_env;
    } else {
      SeedEnclosingClassEnv(cls, senv);
    }
    MergeClassImportsIntoEnv(cls, senv);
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
          senv.SetTypeParam(p.name, a->type_val);
        } else if (a->is_string) {
          senv.SetStrParam(p.name, a->string_val);
        } else if (a->is_aggregate && a->aggregate_val != nullptr) {
          senv.SetAggParam(p.name, *a->aggregate_val);
          if (HasExplicitParamType(p.type)) {
            senv.SetParamType(p.name, ResolveSimpleType(p.type, senv));
          }
        } else {
          senv.SetValParam(p.name, a->value_val);
          if (HasExplicitParamType(p.type)) {
            senv.SetParamType(p.name, ResolveSimpleType(p.type, senv));
          }
        }
      } else {
        BindParamToSubstEnv(p, senv);
      }
    }
    return senv;
  }

  void ScanDataType(const DataType& dt, const SubstEnv& senv) {
    if (dt.kind == BaseTypeKind::kNamed) {
      if (!dt.scope_segments.empty()) {
        ScopedChainResult chain =
            WalkScopedClassChain(dt.package_name, dt.scope_segments, senv, 0u);
        const std::string nested_name = chain.cur_qual.empty()
                                            ? std::string(dt.type_name)
                                            : (chain.cur_qual + "::" + std::string(dt.type_name));
        const SubstEnv* enc_ptr = chain.has_env ? &chain.env : nullptr;
        if (!dt.class_param_args.empty()) {
          (void)RegisterSpec(nested_name, dt.class_param_args, senv, chain.pkg_qual, enc_ptr);
        } else if (const ClassDecl* ncls = FindClassDecl(nested_name, chain.pkg_qual, &senv);
                   ncls != nullptr && !ncls->params.empty()) {
          (void)RegisterSpec(nested_name, {}, senv, chain.pkg_qual, enc_ptr);
        }
      } else if (!dt.class_param_args.empty()) {
        (void)RegisterSpec(dt.type_name, dt.class_param_args, senv, dt.package_name);
      } else if (!dt.package_name.empty() || !senv.HasTypeParam(dt.type_name)) {
        if (const ClassDecl* cls = FindClassDecl(dt.type_name, dt.package_name, &senv);
            cls != nullptr && !cls->params.empty()) {
          (void)RegisterSpec(dt.type_name, {}, senv, dt.package_name);
        }
      }
    }
    for (const ScopeSegment& seg : dt.scope_segments) {
      for (const ClassParamArg& a : seg.param_args) {
        if (a.type_val != nullptr) {
          ScanDataType(*a.type_val, senv);
        }
        if (a.expr_val != nullptr) {
          ScanExpr(a.expr_val.get(), senv);
        }
      }
    }
    for (const ClassParamArg& a : dt.class_param_args) {
      if (a.type_val != nullptr) {
        ScanDataType(*a.type_val, senv);
      }
      if (a.expr_val != nullptr) {
        ScanExpr(a.expr_val.get(), senv);
      }
    }
    for (const StructFieldDecl& sf : dt.struct_fields) {
      if (sf.type != nullptr) {
        ScanDataType(*sf.type, senv);
      }
    }
  }

  void ScanScopeChain(std::span<const ScopeSegment> scope_chain, const SubstEnv& senv) {
    if (scope_chain.empty()) {
      return;
    }
    std::string_view raw_pkg;
    std::span<const ScopeSegment> raw_segs = scope_chain;
    if (raw_segs[0].param_args.empty() &&
        (IsKnownPackageName(raw_segs[0].name) || raw_segs[0].name == "$unit")) {
      raw_pkg = raw_segs[0].name;
      raw_segs = raw_segs.subspan(1u);
    }
    if (!raw_segs.empty()) {
      (void)WalkScopedClassChain(raw_pkg, raw_segs, senv, 0u);
    }
    for (const ScopeSegment& seg : scope_chain) {
      for (const ClassParamArg& a : seg.param_args) {
        if (a.type_val != nullptr) {
          ScanDataType(*a.type_val, senv);
        }
        if (a.expr_val != nullptr) {
          ScanExpr(a.expr_val.get(), senv);
        }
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
            ScanScopeChain(node.scope_chain, senv);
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
            ScanScopeChain(node.scope_chain, senv);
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
                local_env.SetTypeParam(td->name, std::move(trt));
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
      local_env.SetTypeParam(td.name, std::move(trt));
    }
    for (const VarDecl& lv : sub.local_vars) {
      ScanDataType(lv.type, local_env);
      ScanExpr(lv.init.get(), local_env);
    }
    for (const StmtPtr& st : sub.body) {
      ScanStmt(st.get(), local_env);
    }
  }

  void ScanClassBody(const ClassDecl& cls, const SubstEnv& senv, uint32_t nested_depth = 0u,
                     std::string_view spec_key = {}) {
    if (nested_depth > kMaxNestedClassDepth) {
      return;
    }
    const ElabScopeEnv* prev_pkg = active_pkg_env_;
    std::string prev_pkg_name = active_pkg_name_;
    if (const auto pit = class_pkg_envs_.find(&cls); pit != class_pkg_envs_.end()) {
      active_pkg_env_ = pit->second;
    }
    if (const auto pnit = class_pkg_names_.find(&cls); pnit != class_pkg_names_.end()) {
      active_pkg_name_ = pnit->second;
    } else if (nested_depth == 0u) {
      active_pkg_name_.clear();
    }
    SubstEnv local_env = senv;
    MergeClassImportsIntoEnv(cls, local_env);
    if (!cls.base_name.empty()) {
      if (!cls.base_param_args.empty()) {
        (void)RegisterSpec(cls.base_name, cls.base_param_args, local_env);
      } else if (const ClassDecl* bcls = FindClassDecl(cls.base_name, "", &local_env);
                 bcls != nullptr && !bcls->params.empty()) {
        (void)RegisterSpec(cls.base_name, {}, local_env);
      }
    }
    BindClassLocalMembers(cls, local_env, 0u, spec_key);
    for (const ClassDecl& nested : cls.nested_classes) {
      if (nested.params.empty()) {
        ScanClassBody(nested, local_env, nested_depth + 1u, spec_key);
      }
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
    active_pkg_name_ = std::move(prev_pkg_name);
  }

  void ScanModuleItems(const std::vector<ModuleItem>& items, const SubstEnv& senv) {
    SubstEnv local_env = senv;
    for (const ModuleItem& item : items) {
      if (const auto* imp = std::get_if<ImportDecl>(&item.node); imp != nullptr) {
        if (const auto pit = pkg_envs_.find(imp->package_name); pit != pkg_envs_.end()) {
          local_env.imported_pkgs.push_back(&pit->second);
        }
        if (imp->symbol_name == "*") {
          local_env.wildcard_imported_pkg_names.push_back(imp->package_name);
        } else {
          local_env.explicit_imported_sym_pkgs.insert_or_assign(imp->symbol_name,
                                                                imp->package_name);
        }
      } else if (const auto* pd = std::get_if<ParamDecl>(&item.node); pd != nullptr) {
        BindParamToSubstEnv(*pd, local_env);
      } else if (const auto* vd = std::get_if<VarDecl>(&item.node); vd != nullptr) {
        ScanDataType(vd->type, local_env);
        ScanExpr(vd->init.get(), local_env);
      } else if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr) {
        ResolvedType trt = ResolveSimpleType(td->type, local_env);
        local_env.SetTypeParam(td->name, std::move(trt));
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
  const std::unordered_map<std::string, ElabScopeEnv>& pkg_internal_envs_;
  const ElabScopeEnv& unit_scope_;
  const std::vector<ElabScopeEnv>& isolated_unit_scopes_;
  std::unordered_map<std::string, ClassSpecialization>& specs_;
  std::unordered_map<std::string, const ModuleDecl*> modules_;
  std::unordered_map<std::string, const ClassDecl*> classes_;
  std::vector<const ClassDecl*> all_indexed_classes_;
  std::unordered_map<std::string, std::unordered_map<std::string, const ClassDecl*>> pkg_classes_;
  std::unordered_map<std::string, std::unordered_set<std::string>> pkg_top_level_classes_;
  std::unordered_map<std::string, std::string> bare_class_owners_;
  std::unordered_set<std::string> colliding_class_names_;
  std::unordered_set<std::string> known_pkg_names_;
  std::unordered_map<const ClassDecl*, std::string> class_pkg_names_;
  std::unordered_map<const ClassDecl*, const ClassDecl*> enclosing_class_;
  std::unordered_set<std::string> top_level_classes_;
  std::unordered_set<const ClassDecl*> module_local_classes_;
  std::unordered_map<const ClassDecl*, const ElabScopeEnv*> class_pkg_envs_;
  std::unordered_map<const ClassDecl*, std::vector<const ElabScopeEnv*>> class_pkg_imports_;
  std::unordered_map<const ClassDecl*, std::vector<std::string>> class_pkg_wildcard_names_;
  std::unordered_map<const ClassDecl*, std::unordered_map<std::string, std::string>>
      class_pkg_explicit_imports_;
  std::unordered_map<const ClassDecl*, std::vector<const SubprogramDecl*>> out_of_block_methods_;
  std::unordered_set<const SubprogramDecl*> param_class_oob_methods_;
  std::unordered_set<const ClassDecl*> resolving_defaults_;
  std::unordered_set<BindingLocalKey, BindingLocalKeyHash> binding_locals_;
  mutable std::unordered_map<BaseEvalEnvKey, std::unique_ptr<ElabScopeEnv>, BaseEvalEnvKeyHash>
      base_eval_env_cache_;
  mutable const BaseEvalEnvKey* last_base_key_ = nullptr;
  mutable const ElabScopeEnv* last_base_env_ = nullptr;
  uint32_t register_spec_depth_ = 0u;
  const ElabScopeEnv* active_pkg_env_ = nullptr;
  std::string active_pkg_name_;
  std::deque<std::string> worklist_;
  std::unordered_set<std::string> queued_;
};

}  // namespace

void DiscoverAllClassSpecializations(
    const CompilationUnit& unit, const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_internal_envs,
    const ElabScopeEnv& unit_scope, const std::vector<ElabScopeEnv>& isolated_unit_scopes,
    std::unordered_map<std::string, ClassSpecialization>& specs) {
  SpecDiscoverer disc(unit, pkg_envs, pkg_internal_envs, unit_scope, isolated_unit_scopes, specs);
  disc.Run();
}

}  // namespace detail

}  // namespace sv::sema
