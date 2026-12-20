/// @file
/// @brief Lexical, package-import, and class-inheritance symbol lookup routines for `DesignIndex`.
///
/// Invariant: cycle-safe inheritance traversal prevents infinite loops on malformed class
/// hierarchies.

#include <deque>
#include <unordered_set>

#include "sv/sema/design_index.hpp"

namespace sv::sema {

namespace {

ScopedSymbolResult ClassMemberToScoped(const ClassMemberResult& mr) {
  switch (mr.kind) {
    case ClassMemberResult::Kind::kField:
      if (mr.field != nullptr) {
        return {.kind = ScopedSymbolResult::Kind::kVar,
                .symbol_id = mr.field->id,
                .owner_kind = mr.field->owner_kind,
                .owner_id = mr.field->owner_id,
                .var_sym = mr.field};
      }
      break;
    case ClassMemberResult::Kind::kMethod:
      if (mr.method != nullptr) {
        return {.kind = ScopedSymbolResult::Kind::kSubprogram,
                .symbol_id = mr.method->id,
                .owner_kind = mr.method->owner_kind,
                .owner_id = mr.method->owner_id,
                .subprogram_sym = mr.method};
      }
      break;
    case ClassMemberResult::Kind::kParam:
      if (mr.param != nullptr) {
        return {.kind = ScopedSymbolResult::Kind::kParam,
                .symbol_id = mr.param->id,
                .owner_kind = mr.param->owner_kind,
                .owner_id = mr.param->owner_id,
                .param_sym = mr.param};
      }
      break;
    case ClassMemberResult::Kind::kTypedef:
      if (mr.typedef_sym != nullptr) {
        return {.kind = ScopedSymbolResult::Kind::kTypedef,
                .symbol_id = mr.typedef_sym->id,
                .owner_kind = mr.typedef_sym->owner_kind,
                .owner_id = mr.typedef_sym->owner_id,
                .typedef_sym = mr.typedef_sym};
      }
      break;
    case ClassMemberResult::Kind::kEnumConst:
      if (mr.enum_const != nullptr) {
        return {.kind = ScopedSymbolResult::Kind::kEnumConst,
                .symbol_id = mr.enum_const->id,
                .owner_kind = mr.enum_const->owner_kind,
                .owner_id = mr.enum_const->owner_id,
                .enum_const = mr.enum_const};
      }
      break;
    case ClassMemberResult::Kind::kNestedClass:
      if (mr.nested_class != nullptr) {
        return {.kind = ScopedSymbolResult::Kind::kClass,
                .symbol_id = mr.nested_class->id,
                .owner_kind = mr.nested_class->enclosing_kind,
                .owner_id = mr.nested_class->enclosing_id,
                .class_sym = mr.nested_class};
      }
      break;
    case ClassMemberResult::Kind::kNone:
      break;
  }
  return {};
}

template <typename ScopeLike>
ScopedSymbolResult LookupInScopeLike(const DesignIndex& idx, const ScopeLike& scope,
                                     std::string_view name) {
  const std::string key(name);
  if (const auto it = scope.classes_by_name.find(key); it != scope.classes_by_name.end()) {
    if (const ClassSymbol* cls = idx.GetClass(it->second); cls != nullptr) {
      return {.kind = ScopedSymbolResult::Kind::kClass,
              .symbol_id = cls->id,
              .owner_kind = cls->enclosing_kind,
              .owner_id = cls->enclosing_id,
              .class_sym = cls};
    }
  }
  if (const auto it = scope.typedefs_by_name.find(key); it != scope.typedefs_by_name.end()) {
    if (const TypedefSymbol* td = idx.GetTypedef(it->second); td != nullptr) {
      return {.kind = ScopedSymbolResult::Kind::kTypedef,
              .symbol_id = td->id,
              .owner_kind = td->owner_kind,
              .owner_id = td->owner_id,
              .typedef_sym = td};
    }
  }
  if (const auto it = scope.enum_consts_by_name.find(key); it != scope.enum_consts_by_name.end()) {
    if (const EnumConstSymbol* ec = idx.GetEnumConst(it->second); ec != nullptr) {
      return {.kind = ScopedSymbolResult::Kind::kEnumConst,
              .symbol_id = ec->id,
              .owner_kind = ec->owner_kind,
              .owner_id = ec->owner_id,
              .enum_const = ec};
    }
  }
  if (const auto it = scope.params_by_name.find(key); it != scope.params_by_name.end()) {
    if (const ParamSymbol* p = idx.GetParam(it->second); p != nullptr) {
      return {.kind = ScopedSymbolResult::Kind::kParam,
              .symbol_id = p->id,
              .owner_kind = p->owner_kind,
              .owner_id = p->owner_id,
              .param_sym = p};
    }
  }
  if (const auto it = scope.vars_by_name.find(key); it != scope.vars_by_name.end()) {
    if (const VarSymbol* v = idx.GetVar(it->second); v != nullptr) {
      return {.kind = ScopedSymbolResult::Kind::kVar,
              .symbol_id = v->id,
              .owner_kind = v->owner_kind,
              .owner_id = v->owner_id,
              .var_sym = v};
    }
  }
  if (const auto it = scope.subprograms_by_name.find(key); it != scope.subprograms_by_name.end()) {
    if (const SubprogramSymbol* s = idx.GetSubprogram(it->second); s != nullptr) {
      return {.kind = ScopedSymbolResult::Kind::kSubprogram,
              .symbol_id = s->id,
              .owner_kind = s->owner_kind,
              .owner_id = s->owner_id,
              .subprogram_sym = s};
    }
  }
  return {};
}

}  // namespace

const PackageSymbol* DesignIndex::GetPackage(uint32_t id) const noexcept {
  return id < packages_.size() ? &packages_[id] : nullptr;
}
const ModuleSymbol* DesignIndex::GetModule(uint32_t id) const noexcept {
  return id < modules_.size() ? &modules_[id] : nullptr;
}
const ClassSymbol* DesignIndex::GetClass(uint32_t id) const noexcept {
  return id < classes_.size() ? &classes_[id] : nullptr;
}
const SubprogramSymbol* DesignIndex::GetSubprogram(uint32_t id) const noexcept {
  return id < subprograms_.size() ? &subprograms_[id] : nullptr;
}
const VarSymbol* DesignIndex::GetVar(uint32_t id) const noexcept {
  return id < vars_.size() ? &vars_[id] : nullptr;
}
const TypedefSymbol* DesignIndex::GetTypedef(uint32_t id) const noexcept {
  return id < typedefs_.size() ? &typedefs_[id] : nullptr;
}
const ParamSymbol* DesignIndex::GetParam(uint32_t id) const noexcept {
  return id < params_.size() ? &params_[id] : nullptr;
}
const EnumConstSymbol* DesignIndex::GetEnumConst(uint32_t id) const noexcept {
  return id < enum_consts_.size() ? &enum_consts_[id] : nullptr;
}

const PackageSymbol* DesignIndex::FindPackage(std::string_view name) const {
  const auto it = packages_by_name_.find(std::string(name));
  return it != packages_by_name_.end() ? GetPackage(it->second) : nullptr;
}

const ModuleSymbol* DesignIndex::FindModule(std::string_view name) const {
  const auto it = modules_by_name_.find(std::string(name));
  return it != modules_by_name_.end() ? GetModule(it->second) : nullptr;
}

const ClassSymbol* DesignIndex::FindClass(std::string_view name_or_qualified,
                                          const ScopeContext& ctx) const {
  const uint32_t cid =
      ResolveClassNameInScope(name_or_qualified, ctx, /*allow_unique_fallback=*/false);
  return cid != kInvalidSymbolId ? GetClass(cid) : nullptr;
}

std::vector<uint32_t> DesignIndex::DirectBaseClasses(uint32_t class_id) const {
  std::vector<uint32_t> out;
  const ClassSymbol* cls = GetClass(class_id);
  if (cls == nullptr) {
    return out;
  }
  if (cls->base_class_id != kInvalidSymbolId) {
    out.push_back(cls->base_class_id);
  }
  for (const uint32_t eid : cls->extra_base_ids) {
    if (eid != kInvalidSymbolId) {
      out.push_back(eid);
    }
  }
  return out;
}

std::vector<uint32_t> DesignIndex::BaseClasses(uint32_t class_id) const {
  std::vector<uint32_t> out;
  std::unordered_set<uint32_t> visited{class_id};
  std::deque<uint32_t> queue;
  for (const uint32_t b : DirectBaseClasses(class_id)) {
    if (visited.insert(b).second) {
      queue.push_back(b);
    }
  }
  while (!queue.empty()) {
    const uint32_t cur = queue.front();
    queue.pop_front();
    out.push_back(cur);
    for (const uint32_t b : DirectBaseClasses(cur)) {
      if (visited.insert(b).second) {
        queue.push_back(b);
      }
    }
  }
  return out;
}

std::vector<uint32_t> DesignIndex::DirectImplementedInterfaces(uint32_t class_id) const {
  const ClassSymbol* cls = GetClass(class_id);
  return cls != nullptr ? cls->implements_ids : std::vector<uint32_t>{};
}

std::vector<uint32_t> DesignIndex::ImplementedInterfaces(uint32_t class_id) const {
  std::vector<uint32_t> out;
  std::unordered_set<uint32_t> visited_ifaces;
  std::deque<uint32_t> iface_queue;

  auto push_class_ifaces = [&](uint32_t cid) {
    if (const ClassSymbol* c = GetClass(cid); c != nullptr) {
      for (const uint32_t iid : c->implements_ids) {
        if (visited_ifaces.insert(iid).second) {
          iface_queue.push_back(iid);
        }
      }
    }
  };

  push_class_ifaces(class_id);
  for (const uint32_t base_id : BaseClasses(class_id)) {
    push_class_ifaces(base_id);
  }

  while (!iface_queue.empty()) {
    const uint32_t cur = iface_queue.front();
    iface_queue.pop_front();
    out.push_back(cur);
    for (const uint32_t parent_iface : DirectBaseClasses(cur)) {
      if (visited_ifaces.insert(parent_iface).second) {
        iface_queue.push_back(parent_iface);
      }
    }
  }
  return out;
}

bool DesignIndex::InheritsFrom(uint32_t derived_id, uint32_t base_or_iface_id) const {
  if (derived_id == kInvalidSymbolId || base_or_iface_id == kInvalidSymbolId ||
      derived_id == base_or_iface_id) {
    return false;
  }
  for (const uint32_t b : BaseClasses(derived_id)) {
    if (b == base_or_iface_id) {
      return true;
    }
  }
  for (const uint32_t i : ImplementedInterfaces(derived_id)) {
    if (i == base_or_iface_id) {
      return true;
    }
  }
  return false;
}

ClassMemberResult DesignIndex::FindMember(uint32_t class_id, std::string_view name,
                                          bool include_inherited) const {
  auto find_in_single = [&](uint32_t cid) -> ClassMemberResult {
    const ClassSymbol* cls = GetClass(cid);
    if (cls == nullptr) {
      return {};
    }
    const std::string key(name);
    if (const auto fit = cls->fields_by_name.find(key); fit != cls->fields_by_name.end()) {
      return {.kind = ClassMemberResult::Kind::kField,
              .symbol_id = fit->second,
              .owner_class_id = cid,
              .field = GetVar(fit->second)};
    }
    if (const auto mit = cls->methods_by_name.find(key); mit != cls->methods_by_name.end()) {
      return {.kind = ClassMemberResult::Kind::kMethod,
              .symbol_id = mit->second,
              .owner_class_id = cid,
              .method = GetSubprogram(mit->second)};
    }
    if (const auto pit = cls->params_by_name.find(key); pit != cls->params_by_name.end()) {
      return {.kind = ClassMemberResult::Kind::kParam,
              .symbol_id = pit->second,
              .owner_class_id = cid,
              .param = GetParam(pit->second)};
    }
    if (const auto tit = cls->typedefs_by_name.find(key); tit != cls->typedefs_by_name.end()) {
      return {.kind = ClassMemberResult::Kind::kTypedef,
              .symbol_id = tit->second,
              .owner_class_id = cid,
              .typedef_sym = GetTypedef(tit->second)};
    }
    if (const auto eit = cls->enum_consts_by_name.find(key);
        eit != cls->enum_consts_by_name.end()) {
      return {.kind = ClassMemberResult::Kind::kEnumConst,
              .symbol_id = eit->second,
              .owner_class_id = cid,
              .enum_const = GetEnumConst(eit->second)};
    }
    if (const auto ncit = cls->nested_classes_by_name.find(key);
        ncit != cls->nested_classes_by_name.end()) {
      return {.kind = ClassMemberResult::Kind::kNestedClass,
              .symbol_id = ncit->second,
              .owner_class_id = cid,
              .nested_class = GetClass(ncit->second)};
    }
    return {};
  };

  if (ClassMemberResult direct = find_in_single(class_id); direct) {
    return direct;
  }
  if (!include_inherited) {
    return {};
  }
  for (const uint32_t base_id : BaseClasses(class_id)) {
    if (ClassMemberResult res = find_in_single(base_id); res) {
      return res;
    }
  }
  for (const uint32_t iface_id : ImplementedInterfaces(class_id)) {
    if (ClassMemberResult res = find_in_single(iface_id); res) {
      return res;
    }
  }
  return {};
}

const SubprogramSymbol* DesignIndex::FindMethodOverrideBase(uint32_t class_id,
                                                            std::string_view method_name) const {
  if (method_name == "new") {
    return nullptr;
  }
  const std::string key(method_name);
  auto check_class = [&](uint32_t cid) -> const SubprogramSymbol* {
    const ClassSymbol* cls = GetClass(cid);
    if (cls == nullptr) {
      return nullptr;
    }
    const auto mit = cls->methods_by_name.find(key);
    if (mit == cls->methods_by_name.end()) {
      return nullptr;
    }
    const SubprogramSymbol* ms = GetSubprogram(mit->second);
    if (ms != nullptr && (ms->IsVirtual() || cls->is_interface_class || ms->is_pure)) {
      return ms;
    }
    return nullptr;
  };

  for (const uint32_t base_id : BaseClasses(class_id)) {
    if (const SubprogramSymbol* hit = check_class(base_id); hit != nullptr) {
      return hit;
    }
  }
  for (const uint32_t iface_id : ImplementedInterfaces(class_id)) {
    if (const SubprogramSymbol* hit = check_class(iface_id); hit != nullptr) {
      return hit;
    }
  }
  return nullptr;
}

ScopedSymbolResult DesignIndex::LookupDirectInPackageRec(uint32_t package_id, std::string_view name,
                                                         std::vector<uint32_t>& visited) const {
  const PackageSymbol* pkg = GetPackage(package_id);
  if (pkg == nullptr) {
    return {};
  }
  for (const uint32_t seen_id : visited) {
    if (seen_id == package_id) {
      return {};
    }
  }
  visited.push_back(package_id);
  if (ScopedSymbolResult direct = LookupInScopeLike(*this, *pkg, name); direct) {
    return direct;
  }
  // IEEE 1800-2009 §26.6 package export resolution (`export pkg::sym;`, `export pkg::*;`,
  // `export *::*;`).
  for (const syntax::PackageExportDecl& exp : pkg->export_decls) {
    if (exp.package_name == "*" && exp.symbol_name == "*") {
      for (const syntax::ImportDecl& imp : pkg->imports) {
        if (imp.symbol_name == "*" || imp.symbol_name == name) {
          if (const PackageSymbol* imp_pkg = FindPackage(imp.package_name); imp_pkg != nullptr) {
            if (ScopedSymbolResult r = LookupDirectInPackageRec(imp_pkg->id, name, visited); r) {
              return r;
            }
          }
        }
      }
    } else if (exp.symbol_name == "*" || exp.symbol_name == name) {
      if (const PackageSymbol* exp_pkg = FindPackage(exp.package_name); exp_pkg != nullptr) {
        if (ScopedSymbolResult r = LookupDirectInPackageRec(exp_pkg->id, name, visited); r) {
          return r;
        }
      }
    }
  }
  return {};
}

ScopedSymbolResult DesignIndex::LookupDirectInPackage(uint32_t package_id,
                                                      std::string_view name) const {
  std::vector<uint32_t> visited;
  return LookupDirectInPackageRec(package_id, name, visited);
}

ScopedSymbolResult DesignIndex::LookupDirectInModule(uint32_t module_id,
                                                     std::string_view name) const {
  const ModuleSymbol* mod = GetModule(module_id);
  return mod != nullptr ? LookupInScopeLike(*this, *mod, name) : ScopedSymbolResult{};
}

ScopedSymbolResult DesignIndex::LookupDirectInUnit(std::string_view name) const {
  return LookupInScopeLike(*this, unit_, name);
}

ScopedSymbolResult DesignIndex::LookupViaImports(std::span<const syntax::ImportDecl> imports,
                                                 std::string_view name) const {
  for (const syntax::ImportDecl& imp : imports) {
    if (imp.symbol_name == name) {
      if (const PackageSymbol* pkg = FindPackage(imp.package_name); pkg != nullptr) {
        if (ScopedSymbolResult r = LookupDirectInPackage(pkg->id, name); r) {
          return r;
        }
      }
    }
  }
  for (const syntax::ImportDecl& imp : imports) {
    if (imp.symbol_name == "*") {
      if (const PackageSymbol* pkg = FindPackage(imp.package_name); pkg != nullptr) {
        if (ScopedSymbolResult r = LookupDirectInPackage(pkg->id, name); r) {
          return r;
        }
      }
    }
  }
  return {};
}

ScopedSymbolResult DesignIndex::LookupScopedSymbol(std::string_view pkg_or_scope,
                                                   std::string_view name) const {
  if (pkg_or_scope.empty() || pkg_or_scope == "$unit") {
    return LookupDirectInUnit(name);
  }
  if (const PackageSymbol* pkg = FindPackage(pkg_or_scope); pkg != nullptr) {
    return LookupDirectInPackage(pkg->id, name);
  }
  if (const auto qit = classes_by_qual_name_.find(std::string(pkg_or_scope));
      qit != classes_by_qual_name_.end()) {
    return ClassMemberToScoped(FindMember(qit->second, name, /*include_inherited=*/true));
  }
  if (const ModuleSymbol* mod = FindModule(pkg_or_scope); mod != nullptr) {
    return LookupDirectInModule(mod->id, name);
  }
  if (const size_t sep = pkg_or_scope.rfind("::"); sep != std::string_view::npos) {
    const ScopedSymbolResult parent =
        LookupScopedSymbol(pkg_or_scope.substr(0, sep), pkg_or_scope.substr(sep + 2u));
    if (parent.kind == ScopedSymbolResult::Kind::kClass && parent.class_sym != nullptr) {
      return LookupScopedSymbol(parent.class_sym->qualified_name, name);
    }
  }
  return {};
}

ScopedSymbolResult DesignIndex::LookupVisibleSymbol(std::string_view name,
                                                    const ScopeContext& ctx) const {
  uint32_t cur_cid = ctx.class_id;
  while (cur_cid < classes_.size()) {
    if (const ClassMemberResult mr = FindMember(cur_cid, name, /*include_inherited=*/true); mr) {
      return ClassMemberToScoped(mr);
    }
    if (ScopedSymbolResult r = LookupViaImports(classes_[cur_cid].imports, name); r) {
      return r;
    }
    if (classes_[cur_cid].enclosing_kind != ScopeKind::kClass) {
      break;
    }
    cur_cid = classes_[cur_cid].enclosing_id;
  }

  if (!ctx.extra_imports.empty()) {
    if (ScopedSymbolResult r = LookupViaImports(ctx.extra_imports, name); r) {
      return r;
    }
  }

  uint32_t eff_pkg_id = ctx.package_id;
  uint32_t eff_mod_id = ctx.module_id;
  if (eff_pkg_id == kInvalidSymbolId && eff_mod_id == kInvalidSymbolId &&
      cur_cid < classes_.size()) {
    if (classes_[cur_cid].enclosing_kind == ScopeKind::kPackage) {
      eff_pkg_id = classes_[cur_cid].enclosing_id;
    } else if (classes_[cur_cid].enclosing_kind == ScopeKind::kModule) {
      eff_mod_id = classes_[cur_cid].enclosing_id;
    }
  }

  if (const PackageSymbol* pkg = GetPackage(eff_pkg_id); pkg != nullptr) {
    if (ScopedSymbolResult r = LookupDirectInPackage(pkg->id, name); r) {
      return r;
    }
    if (ScopedSymbolResult r = LookupViaImports(pkg->imports, name); r) {
      return r;
    }
  }
  if (const ModuleSymbol* mod = GetModule(eff_mod_id); mod != nullptr) {
    if (ScopedSymbolResult r = LookupDirectInModule(mod->id, name); r) {
      return r;
    }
    if (ScopedSymbolResult r = LookupViaImports(mod->imports, name); r) {
      return r;
    }
  }
  if (ScopedSymbolResult r = LookupDirectInUnit(name); r) {
    return r;
  }
  if (ScopedSymbolResult r = LookupViaImports(unit_imports_, name); r) {
    return r;
  }
  if (const PackageSymbol* pkg = FindPackage(name); pkg != nullptr) {
    return {.kind = ScopedSymbolResult::Kind::kPackage, .symbol_id = pkg->id, .package_sym = pkg};
  }
  if (const ModuleSymbol* mod = FindModule(name); mod != nullptr) {
    return {.kind = ScopedSymbolResult::Kind::kModule, .symbol_id = mod->id, .module_sym = mod};
  }
  // IEEE 1800-2023 §26.7: built-in `std` package classes are implicitly visible unless shadowed.
  if (name == "process" || name == "semaphore" || name == "mailbox" || name == "weak_reference") {
    if (const PackageSymbol* std_pkg = FindPackage("std"); std_pkg != nullptr) {
      if (ScopedSymbolResult r = LookupDirectInPackage(std_pkg->id, name); r) {
        return r;
      }
    }
  }
  return {};
}

uint32_t DesignIndex::ResolveClassNameInScope(std::string_view ref_name, const ScopeContext& ctx,
                                              bool allow_unique_fallback) const {
  if (ref_name.empty()) {
    return kInvalidSymbolId;
  }
  if (const auto qit = classes_by_qual_name_.find(std::string(ref_name));
      qit != classes_by_qual_name_.end()) {
    return qit->second;
  }
  if (const size_t first_sep = ref_name.find("::"); first_sep != std::string_view::npos) {
    ScopedSymbolResult cur = LookupVisibleSymbol(ref_name.substr(0, first_sep), ctx);
    std::string_view rem = ref_name.substr(first_sep + 2u);
    while (cur && !rem.empty()) {
      const size_t next_sep = rem.find("::");
      const std::string_view seg =
          (next_sep == std::string_view::npos) ? rem : rem.substr(0, next_sep);
      if (cur.kind == ScopedSymbolResult::Kind::kPackage && cur.package_sym != nullptr) {
        cur = LookupDirectInPackage(cur.package_sym->id, seg);
      } else if (cur.kind == ScopedSymbolResult::Kind::kModule && cur.module_sym != nullptr) {
        cur = LookupDirectInModule(cur.module_sym->id, seg);
      } else if (cur.kind == ScopedSymbolResult::Kind::kClass && cur.class_sym != nullptr) {
        cur = LookupScopedSymbol(cur.class_sym->qualified_name, seg);
      } else {
        cur = {};
      }
      if (next_sep == std::string_view::npos) {
        break;
      }
      rem = rem.substr(next_sep + 2u);
    }
    if (cur.kind == ScopedSymbolResult::Kind::kClass && cur.class_sym != nullptr) {
      return cur.class_sym->id;
    }
    return kInvalidSymbolId;
  }
  if (const ScopedSymbolResult r = LookupVisibleSymbol(ref_name, ctx);
      r.kind == ScopedSymbolResult::Kind::kClass && r.class_sym != nullptr) {
    return r.class_sym->id;
  }
  if (allow_unique_fallback) {
    if (const auto sit = classes_by_short_name_.find(std::string(ref_name));
        sit != classes_by_short_name_.end() && sit->second.size() == 1u) {
      return sit->second.front();
    }
  }
  return kInvalidSymbolId;
}

std::optional<SourceSpan> DesignIndex::FindDefinitionSpan(std::string_view qualified_name) const {
  if (const auto it = def_spans_by_qual_name_.find(std::string(qualified_name));
      it != def_spans_by_qual_name_.end()) {
    return it->second;
  }
  return std::nullopt;
}

std::optional<SourceSpan> DesignIndex::FindDefinitionSpan(ScopeKind kind,
                                                          uint32_t symbol_id) const {
  switch (kind) {
    case ScopeKind::kPackage:
      return GetPackage(symbol_id) != nullptr
                 ? std::optional<SourceSpan>(GetPackage(symbol_id)->span)
                 : std::nullopt;
    case ScopeKind::kModule:
      return GetModule(symbol_id) != nullptr ? std::optional<SourceSpan>(GetModule(symbol_id)->span)
                                             : std::nullopt;
    case ScopeKind::kClass:
      return GetClass(symbol_id) != nullptr ? std::optional<SourceSpan>(GetClass(symbol_id)->span)
                                            : std::nullopt;
    case ScopeKind::kSubprogram:
      return GetSubprogram(symbol_id) != nullptr
                 ? std::optional<SourceSpan>(GetSubprogram(symbol_id)->span)
                 : std::nullopt;
    case ScopeKind::kVar:
      return GetVar(symbol_id) != nullptr ? std::optional<SourceSpan>(GetVar(symbol_id)->span)
                                          : std::nullopt;
    case ScopeKind::kTypedef:
      return GetTypedef(symbol_id) != nullptr
                 ? std::optional<SourceSpan>(GetTypedef(symbol_id)->span)
                 : std::nullopt;
    case ScopeKind::kParam:
      return GetParam(symbol_id) != nullptr ? std::optional<SourceSpan>(GetParam(symbol_id)->span)
                                            : std::nullopt;
    case ScopeKind::kEnumConst:
      return GetEnumConst(symbol_id) != nullptr
                 ? std::optional<SourceSpan>(GetEnumConst(symbol_id)->span)
                 : std::nullopt;
    case ScopeKind::kUnit:
      return std::nullopt;
  }
  return std::nullopt;
}

}  // namespace sv::sema
