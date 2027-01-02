/// @file
/// @brief IEEE 1800-2023 §23.11 `bind` directive attachment, instance-array index resolution, and
/// clocking validation.
///
/// Invariant: validates array range spans with `CheckedRangeSpan` before allocating index lists.

// =============================================================================
// elab_clocking_bind.cpp — Elaboration for §14 Clocking, §23.11 Bind, §25 Interface/Modport
// =============================================================================

#include "elab_clocking_bind.hpp"

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <unordered_set>
#include <utility>

#include "sv/base/format.hpp"
#include "sv/base/range_span.hpp"
#include "sv/sema/type_guid.hpp"

namespace sv::sema::detail {

using namespace sv::syntax;
using sv::syntax::NetKind;

namespace {

constexpr int64_t kMaxInstanceArrayElems = 4096;

struct PendingBind {
  std::string enclosing_path;
  std::string gen_prefix;
  std::string resolved_target;
  std::vector<std::string> resolved_instances;
  std::unordered_map<std::string, ConstValue> enclosing_params;
  std::unordered_map<std::string, std::vector<ConstValue>> enclosing_array_params;
  std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>>
      enclosing_aggregate_params;
  std::unordered_map<std::string, ResolvedType> enclosing_param_types;
  std::unordered_map<std::string, ResolvedType> enclosing_typedefs;
  std::unordered_map<std::string, Logic4> enclosing_enums;
  const UnitScopeTables* enclosing_unit_scope = nullptr;
  const ModuleDecl* enclosing_decl = nullptr;
  const BindDecl* decl = nullptr;
};

void CollectInstanceBinds(const ElaboratedInstance& inst, std::vector<PendingBind>& out) {
  if (!inst.ActiveBinds().empty()) {
    for (const ActiveBind& ab : inst.ActiveBinds()) {
      std::unordered_map<std::string, ConstValue> merged = inst.Params();
      for (const auto& [k, v] : ab.bind_params) {
        merged.insert_or_assign(k, v);
      }
      std::unordered_map<std::string, std::vector<ConstValue>> merged_array_params =
          inst.ArrayParams();
      for (const auto& [k, v] : ab.bind_array_params) {
        merged_array_params.insert_or_assign(k, v);
      }
      std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>>
          merged_aggregate_params = inst.AggregateParams();
      for (const auto& [k, v] : ab.bind_aggregate_params) {
        merged_aggregate_params.insert_or_assign(k, v);
      }
      std::unordered_map<std::string, ResolvedType> merged_param_types = inst.ParamTypes();
      for (const auto& [k, v] : ab.bind_param_types) {
        merged_param_types.insert_or_assign(k, v);
      }
      out.push_back(PendingBind{.enclosing_path = inst.full_path,
                                .gen_prefix = ab.gen_prefix,
                                .resolved_target = ab.resolved_target,
                                .resolved_instances = ab.resolved_instances,
                                .enclosing_params = std::move(merged),
                                .enclosing_array_params = std::move(merged_array_params),
                                .enclosing_aggregate_params = std::move(merged_aggregate_params),
                                .enclosing_param_types = std::move(merged_param_types),
                                .enclosing_typedefs = inst.Typedefs(),
                                .enclosing_enums = inst.EnumConstants(),
                                .enclosing_unit_scope = inst.UnitScope(),
                                .enclosing_decl = inst.decl,
                                .decl = ab.decl});
    }
  } else {
    for (const BindDecl* bd : inst.Binds()) {
      if (bd == nullptr) {
        continue;
      }
      out.push_back(PendingBind{.enclosing_path = inst.full_path,
                                .gen_prefix = {},
                                .resolved_target = bd->target_scope,
                                .resolved_instances = bd->target_instances,
                                .enclosing_params = inst.Params(),
                                .enclosing_array_params = inst.ArrayParams(),
                                .enclosing_aggregate_params = inst.AggregateParams(),
                                .enclosing_param_types = inst.ParamTypes(),
                                .enclosing_typedefs = inst.Typedefs(),
                                .enclosing_enums = inst.EnumConstants(),
                                .enclosing_unit_scope = inst.UnitScope(),
                                .enclosing_decl = inst.decl,
                                .decl = bd});
    }
  }
  for (const ElaboratedInstance& child : inst.children) {
    CollectInstanceBinds(child, out);
  }
}

bool MatchesRelativeBindPath(const std::string& inst_full_path, const std::string& enclosing_path,
                             const std::string& gen_prefix, const std::string& target_rel) {
  if (inst_full_path == target_rel) {
    return true;
  }
  if (enclosing_path.empty()) {
    return inst_full_path.size() > target_rel.size() && inst_full_path.ends_with("." + target_rel);
  }
  // Walk from `gen_prefix` outward to the enclosing module instance scope.
  std::string_view gp = gen_prefix;
  for (;;) {
    const std::string cand = gp.empty()
                                 ? (enclosing_path + "." + target_rel)
                                 : (enclosing_path + "." + std::string(gp) + "." + target_rel);
    if (inst_full_path == cand) {
      return true;
    }
    if (gp.empty()) {
      break;
    }
    const size_t dot = gp.rfind('.');
    gp = (dot == std::string_view::npos) ? std::string_view{} : gp.substr(0, dot);
  }
  return false;
}

void CollectMatchingTargetPaths(const ElaboratedInstance& inst, const PendingBind& pb,
                                bool is_module_target, std::vector<std::string>& out_paths) {
  bool matched = false;
  if (is_module_target) {
    if (inst.module_name == pb.resolved_target) {
      if (pb.resolved_instances.empty()) {
        matched = true;
      } else {
        for (const std::string& filter : pb.resolved_instances) {
          if (inst.inst_name == filter ||
              MatchesRelativeBindPath(inst.full_path, pb.enclosing_path, pb.gen_prefix, filter)) {
            matched = true;
            break;
          }
        }
      }
    }
  } else {
    matched = MatchesRelativeBindPath(inst.full_path, pb.enclosing_path, pb.gen_prefix,
                                      pb.resolved_target);
  }
  if (matched) {
    out_paths.push_back(inst.full_path);
  }
  for (const ElaboratedInstance& child : inst.children) {
    CollectMatchingTargetPaths(child, pb, is_module_target, out_paths);
  }
}

struct BindChildIndexCache {
  // Maps parent `full_path` -> (child `inst_name` -> index in `parent.children`).
  // Existing indices remain valid when `children.push_back(...)` appends newly bound children;
  // newly appended children are indexed incrementally when `indexed_count < children.size()`.
  struct Entry {
    std::unordered_map<std::string, size_t> by_name;
    size_t indexed_count = 0;
    bool has_dotted_names = false;
  };
  std::unordered_map<std::string, Entry> parents;

  Entry& Sync(const ElaboratedInstance& parent) {
    Entry& entry = parents[parent.full_path];
    if (entry.indexed_count < parent.children.size()) {
      entry.by_name.reserve(parent.children.size());
      for (size_t i = entry.indexed_count; i < parent.children.size(); ++i) {
        const std::string& cname = parent.children[i].inst_name;
        entry.by_name.emplace(cname, i);
        if (cname.find('.') != std::string::npos) {
          entry.has_dotted_names = true;
        }
      }
      entry.indexed_count = parent.children.size();
    }
    return entry;
  }
};

ElaboratedInstance* ResolveInstanceByPathSegments(std::vector<ElaboratedInstance>& roots,
                                                  std::string_view path,
                                                  BindChildIndexCache* cache = nullptr) {
  if (path.empty() || path.back() == '.') {
    return nullptr;
  }
  const size_t first_dot = path.find('.');
  const std::string_view root_seg =
      (first_dot == std::string_view::npos) ? path : path.substr(0, first_dot);
  ElaboratedInstance* cur = nullptr;
  for (ElaboratedInstance& root : roots) {
    if (root.full_path == root_seg) {
      cur = &root;
      break;
    }
  }
  if (cur == nullptr) {
    return nullptr;
  }
  if (first_dot == std::string_view::npos) {
    return cur;
  }

  std::string_view rem = path.substr(first_dot + 1u);
  constexpr size_t kChildIndexThreshold = 32u;
  while (!rem.empty()) {
    const size_t next_dot = rem.find('.');
    const std::string_view seg =
        (next_dot == std::string_view::npos) ? rem : rem.substr(0, next_dot);
    ElaboratedInstance* next = nullptr;
    size_t matched_len = 0;

    if (cache != nullptr && cur->children.size() >= kChildIndexThreshold) {
      BindChildIndexCache::Entry& entry = cache->Sync(*cur);
      if (const auto it = entry.by_name.find(std::string(seg)); it != entry.by_name.end()) {
        if (next_dot == std::string_view::npos) {
          return &cur->children[it->second];
        }
        next = &cur->children[it->second];
        matched_len = seg.size();
      } else if (entry.has_dotted_names && next_dot != std::string_view::npos) {
        // Generate-prefixed child instance names (e.g., `g[0].u_sub`, `g[0].u_sub[1]`) contain
        // one or more `.` separators inside `child.inst_name`.
        size_t pos = next_dot;
        for (;;) {
          const size_t next_sep = rem.find('.', pos + 1u);
          const std::string_view prefix =
              (next_sep == std::string_view::npos) ? rem : rem.substr(0, next_sep);
          if (const auto pit = entry.by_name.find(std::string(prefix));
              pit != entry.by_name.end()) {
            if (next_sep == std::string_view::npos) {
              return &cur->children[pit->second];
            }
            next = &cur->children[pit->second];
            matched_len = prefix.size();
            break;
          }
          if (next_sep == std::string_view::npos) {
            break;
          }
          pos = next_sep;
        }
      }
    } else {
      for (ElaboratedInstance& child : cur->children) {
        if (child.inst_name == seg) {
          if (next_dot == std::string_view::npos) {
            return &child;
          }
          next = &child;
          matched_len = seg.size();
          break;
        }
        // Handle generate-prefixed child instance names (e.g., `g[0].u_sub` or `g[0].u_sub[1]`)
        // where `child.inst_name` itself contains one or more `.` separators.
        if (child.inst_name.size() > seg.size() && rem.starts_with(child.inst_name)) {
          if (rem.size() == child.inst_name.size()) {
            return &child;
          }
          if (rem[child.inst_name.size()] == '.') {
            next = &child;
            matched_len = child.inst_name.size();
            break;
          }
        }
      }
    }

    if (next == nullptr) {
      return nullptr;
    }
    cur = next;
    rem.remove_prefix(matched_len + 1u);
  }
  return cur;
}

bool HasModportOnInterface(const ModuleDecl& iface, std::string_view mp_name) {
  for (const ModuleItem& item : iface.items) {
    if (const auto* mp = std::get_if<ModportDecl>(&item.node); mp != nullptr) {
      if (mp->name == mp_name) {
        return true;
      }
    }
  }
  return false;
}

std::vector<std::string_view> CollectModportNames(const ModuleDecl& iface) {
  std::vector<std::string_view> names;
  for (const ModuleItem& item : iface.items) {
    if (const auto* mp = std::get_if<ModportDecl>(&item.node); mp != nullptr) {
      names.push_back(mp->name);
    }
  }
  return names;
}

Status ValidateInstanceModportsAndClocking(
    const ElaboratedInstance& inst,
    const std::unordered_map<std::string, const ModuleDecl*>& modules) {
  auto check_sig = [&](const ElaboratedSignal& sig) -> Status {
    if (sig.type.modport_name.empty()) {
      return OkStatus();
    }
    const std::string base_iface = StripInterfaceParamSuffix(sig.type.type_name);
    const auto mit = modules.find(base_iface);
    if (mit != modules.end() && mit->second->is_interface) {
      if (!HasModportOnInterface(*mit->second, sig.type.modport_name)) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           sv::Format("unknown modport '{}' on interface '{}'",
                                                      sig.type.modport_name, base_iface),
                                           sig.loc)
                                   .WithSuggestions(DidYouMean(sig.type.modport_name,
                                                               CollectModportNames(*mit->second))));
      }
    }
    return OkStatus();
  };

  for (const ElaboratedSignal& p : inst.Ports()) {
    SV_RETURN_IF_ERROR(check_sig(p));
  }
  for (const ElaboratedSignal& s : inst.Signals()) {
    SV_RETURN_IF_ERROR(check_sig(s));
  }

  for (const ClockingDecl* cb : inst.Clockings()) {
    if (!cb->is_default_ref) {
      continue;
    }
    bool found = false;
    if (cb->default_ref_scope.empty()) {
      for (const ClockingDecl* cand : inst.Clockings()) {
        if (!cand->is_default_ref && cand->name == cb->name) {
          found = true;
          break;
        }
      }
    } else {
      for (const ElaboratedInstance& ch : inst.children) {
        if (ch.inst_name == cb->default_ref_scope) {
          for (const ClockingDecl* cand : ch.Clockings()) {
            if (!cand->is_default_ref && cand->name == cb->name) {
              found = true;
              break;
            }
          }
          break;
        }
      }
    }
    if (!found) {
      const std::string qname =
          cb->default_ref_scope.empty() ? cb->name : (cb->default_ref_scope + "." + cb->name);
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          sv::Format("default clocking target '{}' not found in scope '{}'", qname, inst.full_path),
          cb->loc));
    }
  }

  for (const ElaboratedInstance& child : inst.children) {
    SV_RETURN_IF_ERROR(ValidateInstanceModportsAndClocking(child, modules));
  }
  return OkStatus();
}

std::string FormatConstValCompact(const ConstValue& cv) {
  if (const auto* sv = std::get_if<std::string>(&cv); sv != nullptr) {
    return sv::Format("S\"{}\"", *sv);
  }
  if (const auto* dv = std::get_if<double>(&cv); dv != nullptr) {
    return std::to_string(*dv);
  }
  if (std::holds_alternative<UnboundedConst>(cv)) {
    return "$";
  }
  const auto& lv = std::get<Logic4>(cv);
  const auto v = static_cast<int64_t>(lv.Resize(64, true).ToU64().value_or(0));
  return std::to_string(v);
}

class VifSpecScanner {
 public:
  VifSpecScanner(const CompilationUnit& unit,
                 const std::unordered_map<std::string, const ModuleDecl*>& modules,
                 const ElabScopeEnv& unit_scope,
                 const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                 std::unordered_map<std::string, ClassSpecialization>& specs)
      : unit_(unit),
        modules_(modules),
        unit_scope_(unit_scope),
        pkg_envs_(pkg_envs),
        specs_(specs) {}

  void Run() {
    for (const PackageDecl& pkg : unit_.packages) {
      IndexClasses(pkg.items);
    }
    IndexClasses(unit_.unit_items);
    for (const ModuleDecl& mod : unit_.modules) {
      IndexClasses(mod.items);
    }

    // Scan top-level scopes with empty parameter substitution.
    for (const PackageDecl& pkg : unit_.packages) {
      ScanItems(pkg.items, unit_scope_);
    }
    ScanItems(unit_.unit_items, unit_scope_);
    for (const ModuleDecl& mod : unit_.modules) {
      ElabScopeEnv mod_env;
      mod_env.parent = &unit_scope_;
      for (const ParamDecl& p : mod.params) {
        if (!p.is_type_param && p.default_value != nullptr) {
          if (auto cv = EvalElabConst(*p.default_value, mod_env, pkg_envs_); cv.has_value()) {
            mod_env.params.insert_or_assign(p.name, std::move(*cv));
          }
        }
      }
      for (const ModuleItem& item : mod.items) {
        if (const auto* p = std::get_if<ParamDecl>(&item.node);
            p != nullptr && !p->is_type_param && p->default_value != nullptr) {
          if (auto cv = EvalElabConst(*p->default_value, mod_env, pkg_envs_); cv.has_value()) {
            mod_env.params.insert_or_assign(p->name, std::move(*cv));
          }
        }
      }
      ScanItems(mod.items, mod_env);
    }

    // Scan existing parameterized class specializations (e.g. `Driver#(32)` using
    // `uvm_config_db#(virtual my_if#(W))`)!
    std::vector<ClassSpecialization> existing;
    existing.reserve(specs_.size());
    for (const auto& [_, spec] : specs_) {
      existing.push_back(spec);
    }
    for (const ClassSpecialization& spec : existing) {
      const auto cit = classes_.find(spec.base_class_name);
      if (cit == classes_.end()) {
        continue;
      }
      const ClassDecl& cls = *cit->second;
      ElabScopeEnv cls_env;
      cls_env.parent = &unit_scope_;
      for (const ParamDecl& p : cls.params) {
        if (!p.is_type_param && p.default_value != nullptr) {
          if (auto cv = EvalElabConst(*p.default_value, cls_env, pkg_envs_); cv.has_value()) {
            cls_env.params.insert_or_assign(p.name, std::move(*cv));
          }
        }
      }
      for (size_t i = 0; i < spec.args.size(); ++i) {
        const ClassSpecArg& a = spec.args[i];
        const ParamDecl* pd = nullptr;
        if (!a.param_name.empty()) {
          for (const ParamDecl& p : cls.params) {
            if (p.name == a.param_name) {
              pd = &p;
              break;
            }
          }
        } else if (i < cls.params.size()) {
          pd = &cls.params[i];
        }
        if (pd != nullptr && !pd->is_type_param) {
          if (a.is_string) {
            cls_env.params.insert_or_assign(pd->name, a.string_val);
          } else if (a.is_aggregate && a.aggregate_val != nullptr) {
            cls_env.AggregateParams().insert_or_assign(pd->name, *a.aggregate_val);
          } else {
            cls_env.params.insert_or_assign(pd->name, a.value_val);
          }
        }
      }
      ScanClass(cls, cls_env);
    }
  }

 private:
  void IndexClasses(const std::vector<ModuleItem>& items) {
    for (const ModuleItem& item : items) {
      if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
        classes_.emplace(cls->name, cls);
      }
    }
  }

  void TryRecordVifSpec(std::string_view base_cls, const std::vector<ClassParamArg>& ast_args,
                        const ElabScopeEnv& env) {
    if (ast_args.empty()) {
      return;
    }
    bool has_param_vif = false;
    for (const ClassParamArg& a : ast_args) {
      if (a.is_type && a.type_val != nullptr &&
          a.type_val->kind == BaseTypeKind::kVirtualInterface &&
          !a.type_val->class_param_args.empty()) {
        has_param_vif = true;
        break;
      }
    }
    if (!has_param_vif) {
      return;
    }

    std::vector<ClassSpecArg> resolved;
    resolved.reserve(ast_args.size());
    for (const ClassParamArg& a : ast_args) {
      ClassSpecArg sa;
      sa.param_name = a.param_name;
      if (a.is_type && a.type_val != nullptr) {
        sa.is_type = true;
        sa.type_val.kind = a.type_val->kind;
        sa.type_val.width = 64;
        sa.type_val.four_state = false;
        sa.type_val.modport_name = a.type_val->modport_name;
        if (a.type_val->kind == BaseTypeKind::kVirtualInterface &&
            !a.type_val->class_param_args.empty()) {
          sa.type_val.type_name = FormatVirtualInterfaceTypeName(
              a.type_val->type_name, a.type_val->class_param_args, modules_, env, pkg_envs_);
        } else {
          sa.type_val.type_name = a.type_val->type_name;
        }
      } else if (a.expr_val != nullptr) {
        if (const auto* sl = std::get_if<StringLiteralExpr>(&a.expr_val->node); sl != nullptr) {
          sa.is_string = true;
          sa.string_val = sl->value;
        } else if (auto iv = EvalElabConstI64(*a.expr_val, env, pkg_envs_); iv.has_value()) {
          sa.value_val = Logic4::FromI64(32, *iv, true);
        }
      }
      resolved.push_back(std::move(sa));
    }

    const std::string mangled = FormatClassSpecMangledName(base_cls, resolved);
    if (!specs_.contains(mangled)) {
      ClassSpecialization spec{.mangled_name = mangled,
                               .base_class_name = std::string(base_cls),
                               .args = std::move(resolved)};
      spec.class_guid = ComputeClassGUID(spec);
      specs_.emplace(mangled, std::move(spec));
    }
  }

  void ScanDataType(const DataType& dt, const ElabScopeEnv& env) {
    for (const ScopeSegment& seg : dt.scope_segments) {
      if (!seg.param_args.empty()) {
        TryRecordVifSpec(seg.name, seg.param_args, env);
      }
      for (const ClassParamArg& a : seg.param_args) {
        if (a.type_val != nullptr) {
          ScanDataType(*a.type_val, env);
        }
        if (a.expr_val != nullptr) {
          ScanExpr(a.expr_val.get(), env);
        }
      }
    }
    if (dt.kind == BaseTypeKind::kNamed && !dt.class_param_args.empty()) {
      TryRecordVifSpec(dt.type_name, dt.class_param_args, env);
    }
    for (const ClassParamArg& a : dt.class_param_args) {
      if (a.type_val != nullptr) {
        ScanDataType(*a.type_val, env);
      }
      if (a.expr_val != nullptr) {
        ScanExpr(a.expr_val.get(), env);
      }
    }
  }

  void ScanExpr(const Expr* e, const ElabScopeEnv& env) {
    if (e == nullptr) {
      return;
    }
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, IdentExpr>) {
            for (const ScopeSegment& seg : node.scope_chain) {
              if (!seg.param_args.empty()) {
                TryRecordVifSpec(seg.name, seg.param_args, env);
              }
              for (const ClassParamArg& a : seg.param_args) {
                if (a.type_val != nullptr) {
                  ScanDataType(*a.type_val, env);
                }
                if (a.expr_val != nullptr) {
                  ScanExpr(a.expr_val.get(), env);
                }
              }
            }
          } else if constexpr (std::is_same_v<T, CallExpr>) {
            ScanExpr(node.callee.get(), env);
            for (const ExprPtr& arg : node.args) {
              ScanExpr(arg.get(), env);
            }
          } else if constexpr (std::is_same_v<T, MemberExpr>) {
            ScanExpr(node.base.get(), env);
          } else if constexpr (std::is_same_v<T, UnaryExpr>) {
            ScanExpr(node.operand.get(), env);
          } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            ScanExpr(node.lhs.get(), env);
            ScanExpr(node.rhs.get(), env);
          } else if constexpr (std::is_same_v<T, TernaryExpr>) {
            ScanExpr(node.cond.get(), env);
            ScanExpr(node.then_expr.get(), env);
            ScanExpr(node.else_expr.get(), env);
          } else if constexpr (std::is_same_v<T, IndexExpr>) {
            ScanExpr(node.base.get(), env);
            ScanExpr(node.index.get(), env);
          } else if constexpr (std::is_same_v<T, AssignExpr>) {
            ScanExpr(node.lhs.get(), env);
            ScanExpr(node.rhs.get(), env);
          }
        },
        e->node);
  }

  void ScanStmt(const Stmt* s, const ElabScopeEnv& env) {
    if (s == nullptr) {
      return;
    }
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, BlockStmt>) {
            for (const VarDecl& lv : node.local_vars) {
              ScanDataType(lv.type, env);
              ScanExpr(lv.init.get(), env);
            }
            for (const StmtPtr& sub : node.stmts) {
              ScanStmt(sub.get(), env);
            }
          } else if constexpr (std::is_same_v<T, AssignStmt>) {
            ScanExpr(node.lhs.get(), env);
            ScanExpr(node.rhs.get(), env);
          } else if constexpr (std::is_same_v<T, ExprStmt>) {
            ScanExpr(node.expr.get(), env);
          } else if constexpr (std::is_same_v<T, IfStmt>) {
            ScanExpr(node.cond.get(), env);
            ScanStmt(node.then_branch.get(), env);
            ScanStmt(node.else_branch.get(), env);
          } else if constexpr (std::is_same_v<T, ForkStmt>) {
            for (const StmtPtr& br : node.branches) {
              ScanStmt(br.get(), env);
            }
          } else if constexpr (std::is_same_v<T, ForStmt>) {
            for (const VarDecl& v : node.init_vars) {
              ScanDataType(v.type, env);
            }
            for (const StmtPtr& st : node.init_stmts) {
              ScanStmt(st.get(), env);
            }
            ScanExpr(node.cond.get(), env);
            for (const StmtPtr& st : node.step_stmts) {
              ScanStmt(st.get(), env);
            }
            ScanStmt(node.body.get(), env);
          } else if constexpr (std::is_same_v<T, ForeachStmt>) {
            ScanExpr(node.array_expr.get(), env);
            ScanStmt(node.body.get(), env);
          } else if constexpr (std::is_same_v<T, WhileStmt> || std::is_same_v<T, RepeatStmt> ||
                               std::is_same_v<T, ForeverStmt> || std::is_same_v<T, DelayStmt> ||
                               std::is_same_v<T, EventCtrlStmt> ||
                               std::is_same_v<T, CycleDelayStmt> || std::is_same_v<T, WaitStmt>) {
            ScanStmt(node.body.get(), env);
          } else if constexpr (std::is_same_v<T, WaitOrderStmt>) {
            for (const ExprPtr& ev : node.events) {
              ScanExpr(ev.get(), env);
            }
            ScanStmt(node.pass_stmt.get(), env);
            ScanStmt(node.fail_stmt.get(), env);
          } else if constexpr (std::is_same_v<T, ExpectStmt>) {
            ScanStmt(node.pass_stmt.get(), env);
            ScanStmt(node.fail_stmt.get(), env);
          } else if constexpr (std::is_same_v<T, CheckerInstStmt>) {
            for (const auto& [_, pe] : node.port_conns) {
              ScanExpr(pe.get(), env);
            }
          } else if constexpr (std::is_same_v<T, TriggerStmt>) {
            ScanExpr(node.delay.get(), env);
            ScanExpr(node.event_expr.get(), env);
          } else if constexpr (std::is_same_v<T, ReturnStmt>) {
            ScanExpr(node.value.get(), env);
          }
        },
        s->node);
  }

  void ScanClass(const ClassDecl& cls, const ElabScopeEnv& env) {
    for (const TypedefDecl& td : cls.typedefs) {
      ScanDataType(td.type, env);
    }
    for (const VarDecl& f : cls.fields) {
      ScanDataType(f.type, env);
      ScanExpr(f.init.get(), env);
    }
    for (const SubprogramDecl& m : cls.methods) {
      for (const SubprogramArg& a : m.args) {
        ScanDataType(a.type, env);
      }
      for (const VarDecl& lv : m.local_vars) {
        ScanDataType(lv.type, env);
      }
      for (const StmtPtr& s : m.body) {
        ScanStmt(s.get(), env);
      }
    }
  }

  void ScanItems(const std::vector<ModuleItem>& items, const ElabScopeEnv& env) {
    for (const ModuleItem& item : items) {
      std::visit(
          [&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, VarDecl>) {
              ScanDataType(node.type, env);
              ScanExpr(node.init.get(), env);
            } else if constexpr (std::is_same_v<T, TypedefDecl>) {
              ScanDataType(node.type, env);
            } else if constexpr (std::is_same_v<T, ProcessDecl>) {
              ScanStmt(node.body.get(), env);
            } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
              for (const SubprogramArg& a : node.args) {
                ScanDataType(a.type, env);
              }
              for (const StmtPtr& s : node.body) {
                ScanStmt(s.get(), env);
              }
            } else if constexpr (std::is_same_v<T, ClassDecl>) {
              if (node.params.empty()) {
                ScanClass(node, env);
              }
            } else if constexpr (std::is_same_v<T, GenerateIfDecl>) {
              ScanItems(node.then_items, env);
              ScanItems(node.else_items, env);
            } else if constexpr (std::is_same_v<T, GenerateForDecl>) {
              ScanItems(node.body_items, env);
            }
          },
          item.node);
    }
  }

  const CompilationUnit& unit_;
  const std::unordered_map<std::string, const ModuleDecl*>& modules_;
  const ElabScopeEnv& unit_scope_;
  const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs_;
  std::unordered_map<std::string, ClassSpecialization>& specs_;
  std::unordered_map<std::string, const ClassDecl*> classes_;
};

}  // namespace

std::string StripInterfaceParamSuffix(std::string_view type_name) {
  const size_t pos = type_name.find("#(");
  if (pos == std::string_view::npos) {
    return std::string(type_name);
  }
  return std::string(type_name.substr(0, pos));
}

std::string FormatVirtualInterfaceTypeName(
    std::string_view base_name, const std::vector<ClassParamArg>& ast_args,
    const std::unordered_map<std::string, const ModuleDecl*>& modules, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  if (ast_args.empty()) {
    return std::string(base_name);
  }
  const ModuleDecl* iface_decl = nullptr;
  if (const auto mit = modules.find(std::string(base_name)); mit != modules.end()) {
    iface_decl = mit->second;
  }

  // Evaluate explicitly supplied parameter overrides.
  std::unordered_map<std::string, ConstValue> overrides;
  std::vector<std::pair<std::string, ConstValue>> ordered_fallback;
  for (size_t i = 0; i < ast_args.size(); ++i) {
    const ClassParamArg& arg = ast_args[i];
    std::string pname = arg.param_name;
    if (pname.empty() && iface_decl != nullptr && i < iface_decl->params.size()) {
      pname = iface_decl->params[i].name;
    }
    ConstValue val = Logic4::Zero(32, true);
    if (arg.expr_val != nullptr) {
      if (auto cv = EvalElabConst(*arg.expr_val, env, pkg_envs); cv.has_value()) {
        val = std::move(*cv);
      }
    }
    if (!pname.empty()) {
      overrides.insert_or_assign(pname, val);
    }
    ordered_fallback.emplace_back(pname.empty() ? sv::Format("p{}", i) : pname, std::move(val));
  }

  std::string out(base_name);
  out += "#(";
  if (iface_decl != nullptr && !iface_decl->params.empty()) {
    ElabScopeEnv iface_env;
    iface_env.parent = &env;
    bool first = true;
    for (const ParamDecl& p : iface_decl->params) {
      if (p.is_type_param || p.is_localparam) {
        continue;
      }
      ConstValue val = Logic4::Zero(32, true);
      if (const auto oit = overrides.find(p.name); oit != overrides.end()) {
        val = oit->second;
      } else if (p.default_value != nullptr) {
        if (auto cv = EvalElabConst(*p.default_value, iface_env, pkg_envs); cv.has_value()) {
          val = std::move(*cv);
        }
      }
      iface_env.params.insert_or_assign(p.name, val);
      if (!first) {
        out += ',';
      }
      first = false;
      out += sv::Format(".{}={}", p.name, FormatConstValCompact(val));
    }
  } else {
    for (size_t i = 0; i < ordered_fallback.size(); ++i) {
      if (i > 0u) {
        out += ',';
      }
      out += sv::Format(".{}={}", ordered_fallback[i].first,
                        FormatConstValCompact(ordered_fallback[i].second));
    }
  }
  out += ')';
  return out;
}

Result<ResolvedArrayIndices> ResolveInstanceArrayIndices(
    const RangeDim& range, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc) {
  ResolvedArrayIndices res;
  if (range.kind == RangeDim::Kind::kSize && range.msb != nullptr) {
    SV_ASSIGN_OR_RETURN(const int64_t count, EvalElabConstI64(*range.msb, env, pkg_envs));
    if (count <= 0 || count > kMaxInstanceArrayElems) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      sv::Format("invalid instance array size {} (expected 1..{})", count,
                                 kMaxInstanceArrayElems),
                      loc));
    }
    res.left = 0;
    res.right = static_cast<int32_t>(count - 1);
    res.indices.reserve(static_cast<size_t>(count));
    for (int64_t i = 0; i < count; ++i) {
      res.indices.push_back(static_cast<int32_t>(i));
    }
    return res;
  }
  if (range.kind == RangeDim::Kind::kRange && range.msb != nullptr && range.lsb != nullptr) {
    SV_ASSIGN_OR_RETURN(const int64_t l, EvalElabConstI64(*range.msb, env, pkg_envs));
    SV_ASSIGN_OR_RETURN(const int64_t r, EvalElabConstI64(*range.lsb, env, pkg_envs));
    const auto span =
        sv::base::CheckedRangeSpan(l, r, static_cast<uint32_t>(kMaxInstanceArrayElems));
    if (!span.has_value()) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      sv::Format("invalid instance array range [{}:{}] (expected 1..{} elements)",
                                 l, r, kMaxInstanceArrayElems),
                      loc));
    }
    res.left = static_cast<int32_t>(l);
    res.right = static_cast<int32_t>(r);
    res.indices.reserve(static_cast<size_t>(*span));
    const int64_t step = (l <= r) ? 1 : -1;
    for (int64_t cur = l;; cur += step) {
      res.indices.push_back(static_cast<int32_t>(cur));
      if (cur == r) {
        break;
      }
    }
    return res;
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "unsupported instance array dimension syntax", loc));
}

Status ApplyBindDirectives(ElaboratedDesign& design,
                           const std::unordered_map<std::string, const ModuleDecl*>& modules,
                           const ElabScopeEnv& unit_scope,
                           const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                           const ElaborateBoundModuleFn& elab_fn,
                           const BindParamOverridesFn& bind_params_fn) {
  std::vector<PendingBind> all_binds;
  all_binds.reserve(design.unit_binds.size());
  for (const BindDecl* bd : design.unit_binds) {
    all_binds.push_back(PendingBind{.enclosing_path = {},
                                    .gen_prefix = {},
                                    .resolved_target = bd->target_scope,
                                    .resolved_instances = bd->target_instances,
                                    .enclosing_params = {},
                                    .decl = bd});
  }
  for (const ElaboratedInstance& root : design.roots) {
    CollectInstanceBinds(root, all_binds);
  }
  if (all_binds.empty()) {
    return OkStatus();
  }

  BindChildIndexCache child_index_cache;
  for (const PendingBind& pb : all_binds) {
    if (pb.decl == nullptr) {
      continue;
    }
    const BindDecl& bd = *pb.decl;
    const auto mit = modules.find(bd.inst.module_type);
    if (mit == modules.end()) {
      std::vector<std::string_view> names;
      names.reserve(modules.size());
      for (const auto& [mname, _] : modules) {
        names.push_back(mname);
      }
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      sv::Format("unknown bound module or interface '{}'", bd.inst.module_type),
                      bd.inst.loc)
              .WithSuggestions(DidYouMean(bd.inst.module_type, names)));
    }
    const ModuleDecl& bound_mod = *mit->second;
    const bool is_module_target = pb.resolved_target.find('.') == std::string::npos &&
                                  pb.resolved_target.find('[') == std::string::npos &&
                                  modules.contains(pb.resolved_target);

    // Collect full paths of all matching targets before mutating `children`.
    // For instance-targeted binds we resolve candidate paths directly in O(depth) instead of
    // scanning the entire hierarchy, falling back to suffix search only for `$unit`-level
    // relative instance targets.
    std::vector<std::string> target_paths;
    if (!is_module_target) {
      auto try_add_direct = [&](std::string_view cand) {
        if (const ElaboratedInstance* hit =
                ResolveInstanceByPathSegments(design.roots, cand, &child_index_cache);
            hit != nullptr) {
          if (std::ranges::find(target_paths, hit->full_path) == target_paths.end()) {
            target_paths.push_back(hit->full_path);
          }
        }
      };
      try_add_direct(pb.resolved_target);
      if (!pb.enclosing_path.empty()) {
        std::string_view gp = pb.gen_prefix;
        for (;;) {
          const std::string cand =
              gp.empty() ? (pb.enclosing_path + "." + pb.resolved_target)
                         : (pb.enclosing_path + "." + std::string(gp) + "." + pb.resolved_target);
          try_add_direct(cand);
          if (gp.empty()) {
            break;
          }
          const size_t dot = gp.rfind('.');
          gp = (dot == std::string_view::npos) ? std::string_view{} : gp.substr(0, dot);
        }
      } else if (target_paths.empty()) {
        for (const ElaboratedInstance& root : design.roots) {
          CollectMatchingTargetPaths(root, pb, /*is_module_target=*/false, target_paths);
        }
      }
    } else {
      for (const ElaboratedInstance& root : design.roots) {
        CollectMatchingTargetPaths(root, pb, /*is_module_target=*/true, target_paths);
      }
    }
    if (target_paths.empty()) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          sv::Format("bind target '{}' did not match any elaborated instance", pb.resolved_target),
          bd.loc));
    }

    for (const std::string& tpath : target_paths) {
      ElaboratedInstance* target =
          ResolveInstanceByPathSegments(design.roots, tpath, &child_index_cache);
      if (target == nullptr) {
        continue;
      }
      ElabScopeEnv param_env;
      param_env.parent = &unit_scope;
      auto merge_imports = [&](const ModuleDecl* mdecl) {
        if (mdecl == nullptr) {
          return;
        }
        auto apply_imp = [&](const ImportDecl& imp) {
          const auto pit = pkg_envs.find(imp.package_name);
          if (pit == pkg_envs.end()) {
            return;
          }
          if (imp.symbol_name == "*") {
            for (const auto& [k, v] : pit->second.params) {
              param_env.params.insert_or_assign(k, v);
            }
            if (const auto* pr = pit->second.RareOrNull(); pr != nullptr) {
              for (const auto& [k, v] : pr->array_params) {
                param_env.ArrayParams().insert_or_assign(k, v);
              }
              for (const auto& [k, v] : pr->aggregate_params) {
                param_env.AggregateParams().insert_or_assign(k, v);
              }
              for (const auto& [k, v] : pr->param_types) {
                param_env.ParamTypes().insert_or_assign(k, v);
              }
              for (const auto& [k, v] : pr->typedefs) {
                param_env.Typedefs().insert_or_assign(k, v);
              }
              for (const auto& [k, v] : pr->enums) {
                param_env.Enums().insert_or_assign(k, v);
              }
              for (const auto& [k, v] : pr->functions) {
                param_env.Functions().insert_or_assign(k, v);
              }
              for (const auto& [k, v] : pr->scoped_const_aliases) {
                auto& dst = param_env.ScopedConstAliases();
                const auto existing = dst.find(k);
                if (existing == dst.end() || existing->second.is_wildcard) {
                  dst.insert_or_assign(k, ScopedConstAlias{v.target_key, /*is_wildcard=*/true});
                }
              }
            }
          } else {
            if (const auto it = pit->second.params.find(imp.symbol_name);
                it != pit->second.params.end()) {
              param_env.params.insert_or_assign(it->first, it->second);
            }
            if (const auto* pr = pit->second.RareOrNull(); pr != nullptr) {
              if (const auto it = pr->array_params.find(imp.symbol_name);
                  it != pr->array_params.end()) {
                param_env.ArrayParams().insert_or_assign(it->first, it->second);
              }
              if (const auto it = pr->aggregate_params.find(imp.symbol_name);
                  it != pr->aggregate_params.end()) {
                param_env.AggregateParams().insert_or_assign(it->first, it->second);
              }
              if (const auto it = pr->param_types.find(imp.symbol_name);
                  it != pr->param_types.end()) {
                param_env.ParamTypes().insert_or_assign(it->first, it->second);
              }
              if (const auto it = pr->typedefs.find(imp.symbol_name); it != pr->typedefs.end()) {
                param_env.Typedefs().insert_or_assign(it->first, it->second);
              }
              if (const auto it = pr->enums.find(imp.symbol_name); it != pr->enums.end()) {
                param_env.Enums().insert_or_assign(it->first, it->second);
              }
              if (const auto it = pr->functions.find(imp.symbol_name); it != pr->functions.end()) {
                param_env.Functions().insert_or_assign(it->first, it->second);
              }
              if (const auto it = pr->scoped_const_aliases.find(imp.symbol_name);
                  it != pr->scoped_const_aliases.end()) {
                param_env.ScopedConstAliases().insert_or_assign(
                    it->first, ScopedConstAlias{it->second.target_key, /*is_wildcard=*/false});
              }
            }
          }
        };
        for (const ModuleItem& item : mdecl->items) {
          if (const auto* imp = std::get_if<ImportDecl>(&item.node); imp != nullptr) {
            apply_imp(*imp);
          }
        }
      };
      auto merge_unit_tables = [&](const UnitScopeTables* us) {
        if (us == nullptr || us == design.unit_scope.get()) {
          return;
        }
        for (const auto& [k, v] : us->params) {
          param_env.params.insert_or_assign(k, v);
        }
        for (const auto& [k, v] : us->array_params) {
          param_env.ArrayParams().insert_or_assign(k, v);
        }
        for (const auto& [k, v] : us->aggregate_params) {
          if (v != nullptr) {
            param_env.AggregateParams().insert_or_assign(k, *v);
          }
        }
        for (const auto& [k, v] : us->param_types) {
          param_env.ParamTypes().insert_or_assign(k, v);
        }
        for (const auto& [k, v] : us->typedefs) {
          param_env.Typedefs().insert_or_assign(k, v);
        }
        for (const auto& [k, v] : us->enum_constants) {
          param_env.Enums().insert_or_assign(k, v);
        }
      };
      merge_imports(pb.enclosing_decl);
      merge_imports(target->decl);
      merge_unit_tables(pb.enclosing_unit_scope);
      merge_unit_tables(target->UnitScope());
      for (const auto& [k, v] : pb.enclosing_params) {
        param_env.params.insert_or_assign(k, v);
      }
      for (const auto& [k, v] : pb.enclosing_array_params) {
        param_env.ArrayParams().insert_or_assign(k, v);
      }
      for (const auto& [k, v] : pb.enclosing_aggregate_params) {
        if (v != nullptr) {
          param_env.AggregateParams().insert_or_assign(k, *v);
        }
      }
      for (const auto& [k, v] : pb.enclosing_param_types) {
        param_env.ParamTypes().insert_or_assign(k, v);
      }
      for (const auto& [k, v] : pb.enclosing_typedefs) {
        param_env.Typedefs().insert_or_assign(k, v);
      }
      for (const auto& [k, v] : pb.enclosing_enums) {
        param_env.Enums().insert_or_assign(k, v);
      }
      for (const auto& [k, v] : target->Params()) {
        param_env.params.insert_or_assign(k, v);
      }
      for (const auto& [k, v] : target->ArrayParams()) {
        param_env.ArrayParams().insert_or_assign(k, v);
      }
      for (const auto& [k, v] : target->AggregateParams()) {
        if (v != nullptr) {
          param_env.AggregateParams().insert_or_assign(k, *v);
        }
      }
      for (const auto& [k, v] : target->ParamTypes()) {
        param_env.ParamTypes().insert_or_assign(k, v);
      }
      for (const auto& [k, v] : target->Typedefs()) {
        param_env.Typedefs().insert_or_assign(k, v);
      }
      for (const auto& [k, v] : target->EnumConstants()) {
        param_env.Enums().insert_or_assign(k, v);
      }
      for (const SubprogramDecl* sub : target->Subprograms()) {
        if (sub != nullptr && !sub->is_task) {
          param_env.Functions().insert_or_assign(sub->name, sub);
        }
      }
      // IEEE 1800-2023 §20.6.2 / §23.11: seed target ports and signals so `$bits(target_port)`
      // inside a `bind` parameter override resolves to the target port/signal's concrete width.
      auto seed_signal = [&](const ElaboratedSignal& sig) {
        param_env.VarTypes().insert_or_assign(sig.name, sig.type);
        if (!sig.unpacked_dims.empty()) {
          param_env.VarUnpackedDims().insert_or_assign(sig.name, sig.unpacked_dims);
        }
      };
      for (const ElaboratedSignal& p : target->Ports()) {
        seed_signal(p);
      }
      for (const ElaboratedSignal& s : target->Signals()) {
        seed_signal(s);
      }

      // Cycle-checked lazy hierarchical type lookup for `$bits(top.sub.sig)` / `$bits(sub.sig)`
      // inside `bind` parameter overrides (IEEE 1800-2023 §20.6.2, §23.11).
      std::unordered_set<std::string> visiting_hier_paths;
      const ResolveHierTypeFn bind_hier_type_fn =
          [&](std::string_view raw_path) -> std::optional<InferredExprTypeElab> {
        if (raw_path.empty()) {
          return std::nullopt;
        }
        std::string_view path = raw_path;
        if (path.starts_with("$root.")) {
          path.remove_prefix(6u);
        }
        const std::string visit_key(path);
        if (!visiting_hier_paths.insert(visit_key).second) {
          return std::nullopt;
        }
        struct VisitGuard {
          std::unordered_set<std::string>& set;
          const std::string& key;
          ~VisitGuard() { set.erase(key); }
        } guard{visiting_hier_paths, visit_key};

        auto lookup_in_inst = [](const ElaboratedInstance& inst,
                                 std::string_view sig_name) -> std::optional<InferredExprTypeElab> {
          for (const ElaboratedSignal& p : inst.Ports()) {
            if (p.name == sig_name) {
              return InferredExprTypeElab{.type = p.type, .unpacked_dims = p.unpacked_dims};
            }
          }
          for (const ElaboratedSignal& s : inst.Signals()) {
            if (s.name == sig_name) {
              return InferredExprTypeElab{.type = s.type, .unpacked_dims = s.unpacked_dims};
            }
          }
          if (const ResolvedType* pt = inst.FindParamType(std::string(sig_name)); pt != nullptr) {
            return InferredExprTypeElab{.type = *pt, .unpacked_dims = {}};
          }
          if (const ConstValue* pv = inst.FindParam(std::string(sig_name)); pv != nullptr) {
            if (const auto* lv = std::get_if<Logic4>(pv); lv != nullptr) {
              ResolvedType rt;
              rt.kind = BaseTypeKind::kLogic;
              rt.width = std::max<uint32_t>(1u, lv->Width());
              rt.msb = static_cast<int32_t>(rt.width - 1u);
              rt.lsb = 0;
              rt.is_signed = lv->IsSigned();
              rt.is_packed = true;
              rt.four_state = true;
              return InferredExprTypeElab{.type = std::move(rt), .unpacked_dims = {}};
            }
          }
          return std::nullopt;
        };

        auto try_full_path = [&](std::string_view full) -> std::optional<InferredExprTypeElab> {
          size_t split = full.size();
          for (;;) {
            const size_t dot = full.rfind('.', split == full.size() ? split : split - 1u);
            if (dot == std::string_view::npos) {
              break;
            }
            const std::string_view inst_part = full.substr(0, dot);
            const std::string_view sig_part = full.substr(dot + 1u);
            if (const ElaboratedInstance* inst =
                    ResolveInstanceByPathSegments(design.roots, inst_part, &child_index_cache);
                inst != nullptr) {
              if (auto res = lookup_in_inst(*inst, sig_part); res.has_value()) {
                return res;
              }
            }
            if (dot == 0u) {
              break;
            }
            split = dot;
          }
          return std::nullopt;
        };

        // 1. Relative to `target` and walking up `target`'s ancestor scopes (parent/sibling).
        {
          std::string_view prefix = target->full_path;
          for (;;) {
            const std::string cand = std::string(prefix) + "." + std::string(path);
            if (auto res = try_full_path(cand); res.has_value()) {
              return res;
            }
            const size_t dot = prefix.rfind('.');
            if (dot == std::string_view::npos) {
              break;
            }
            prefix = prefix.substr(0, dot);
          }
        }
        // 2. Absolute hierarchical path from `design.roots`.
        if (auto res = try_full_path(path); res.has_value()) {
          return res;
        }
        // 3. Relative to the bind directive's enclosing scope (if distinct from `target`).
        if (!pb.enclosing_path.empty() && pb.enclosing_path != target->full_path) {
          std::string_view prefix = pb.enclosing_path;
          for (;;) {
            const std::string cand = std::string(prefix) + "." + std::string(path);
            if (auto res = try_full_path(cand); res.has_value()) {
              return res;
            }
            const size_t dot = prefix.rfind('.');
            if (dot == std::string_view::npos) {
              break;
            }
            prefix = prefix.substr(0, dot);
          }
        }
        return std::nullopt;
      };
      param_env.resolve_hier_type = &bind_hier_type_fn;

      SV_ASSIGN_OR_RETURN(BoundParamOverrides param_overrides,
                          bind_params_fn(bound_mod, bd.inst, param_env, /*is_bind=*/true));

      const std::string cpath = target->full_path + "." + bd.inst.inst_name;
      SV_ASSIGN_OR_RETURN(
          ElaboratedInstance bound_inst,
          elab_fn(bound_mod, bd.inst.inst_name, cpath, param_overrides, &bd.inst, 1u));
      bound_inst.is_bind = true;
      target->children.push_back(std::move(bound_inst));
    }
  }
  return OkStatus();
}

Status ValidateModportAndClockingRefs(
    const ElaboratedDesign& design,
    const std::unordered_map<std::string, const ModuleDecl*>& modules) {
  for (const ElaboratedInstance& root : design.roots) {
    SV_RETURN_IF_ERROR(ValidateInstanceModportsAndClocking(root, modules));
  }
  return OkStatus();
}

void DiscoverParameterizedVifClassSpecs(
    const CompilationUnit& unit, const std::unordered_map<std::string, const ModuleDecl*>& modules,
    const ElabScopeEnv& unit_scope, const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    std::unordered_map<std::string, ClassSpecialization>& specs) {
  VifSpecScanner scanner(unit, modules, unit_scope, pkg_envs, specs);
  scanner.Run();
}

}  // namespace sv::sema::detail
