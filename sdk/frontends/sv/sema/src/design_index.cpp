/// @file
/// @brief Compilation-unit symbol index (`DesignIndex`) builder for packages, modules, classes, and
/// typedefs.
///
/// Invariant: dense symbol IDs referencing non-owning AST declarations from the indexed
/// `CompilationUnit`.

#include "sv/sema/design_index.hpp"

#include <cstdlib>
#include <deque>
#include <unordered_set>
#include <utility>

#include "sv/sema/type_format.hpp"

namespace sv::sema {

namespace {

SourceSpan EffectiveSpan(SourceSpan sp, SourceLoc loc) noexcept {
  if (sp.IsKnown()) {
    return sp;
  }
  return SourceSpan{.start = loc, .end = loc};
}

std::string MakeQualName(std::string_view prefix, std::string_view name) {
  if (prefix.empty()) {
    return std::string(name);
  }
  std::string out;
  out.reserve(prefix.size() + 2u + name.size());
  out.append(prefix);
  out.append("::");
  out.append(name);
  return out;
}

std::optional<int64_t> TryEvalSimpleIntLiteral(const syntax::Expr& expr) noexcept {
  if (const auto* il = std::get_if<syntax::IntLiteralExpr>(&expr.node); il != nullptr) {
    if (auto lv = Logic4::ParseSvLiteral(il->raw); lv.has_value()) {
      if (const auto u = lv->Resize(64, lv->IsSigned()).ToU64(); u.has_value()) {
        return static_cast<int64_t>(*u);
      }
    }
  } else if (const auto* ue = std::get_if<syntax::UnaryExpr>(&expr.node);
             ue != nullptr && ue->operand != nullptr) {
    if (const auto inner = TryEvalSimpleIntLiteral(*ue->operand); inner.has_value()) {
      if (ue->op == syntax::UnaryOp::kMinus) {
        return -(*inner);
      }
      if (ue->op == syntax::UnaryOp::kPlus) {
        return inner;
      }
    }
  }
  return std::nullopt;
}

/// Builds the IEEE 1800-2023 built-in `std` package AST (§6.16/§8.31/§9.7/§15.3/§15.4/§18.12).
[[nodiscard]] const syntax::PackageDecl& GetBuiltinStdPackageDecl() {
  static const syntax::PackageDecl kStdPkg = [] {
    using namespace syntax;
    auto make_dt = [](BaseTypeKind kind, std::string tname = {}) {
      DataType dt;
      dt.kind = kind;
      dt.is_signed = (kind == BaseTypeKind::kInt || kind == BaseTypeKind::kLongint ||
                      kind == BaseTypeKind::kShortint || kind == BaseTypeKind::kByte);
      if (!tname.empty()) {
        dt.type_name = std::move(tname);
      }
      return dt;
    };
    auto make_method = [&](std::string name, DataType ret, bool is_task = false,
                           bool is_static = false) {
      SubprogramDecl sub;
      sub.name = std::move(name);
      sub.return_type = std::move(ret);
      sub.is_task = is_task;
      sub.is_static = is_static;
      return sub;
    };

    PackageDecl pkg;
    pkg.name = "std";

    // `std::randomize(...)` (§18.12)
    pkg.items.push_back(ModuleItem{
        .node = make_method("randomize", make_dt(BaseTypeKind::kInt)),
    });

    // `std::process` (§9.7)
    {
      ClassDecl proc;
      proc.name = "process";
      {
        TypedefDecl state_td;
        state_td.name = "state";
        state_td.type.kind = BaseTypeKind::kEnum;
        state_td.type.enum_base = std::make_unique<DataType>(make_dt(BaseTypeKind::kInt));
        const char* kStateNames[5] = {"FINISHED", "RUNNING", "WAITING", "SUSPENDED", "KILLED"};
        for (int i = 0; i < 5; ++i) {
          EnumMemberDecl em;
          em.name = kStateNames[i];
          em.value = std::make_unique<Expr>(Expr{.node = IntLiteralExpr{.raw = std::to_string(i)}});
          state_td.type.enum_members.push_back(std::move(em));
        }
        proc.typedefs.push_back(std::move(state_td));
      }
      proc.methods.push_back(
          make_method("self", make_dt(BaseTypeKind::kNamed, "process"), false, true));
      proc.methods.push_back(make_method("status", make_dt(BaseTypeKind::kNamed, "state")));
      proc.methods.push_back(make_method("kill", make_dt(BaseTypeKind::kVoid)));
      proc.methods.push_back(make_method("await", make_dt(BaseTypeKind::kVoid), true));
      proc.methods.push_back(make_method("suspend", make_dt(BaseTypeKind::kVoid)));
      proc.methods.push_back(make_method("resume", make_dt(BaseTypeKind::kVoid)));
      {
        SubprogramDecl sr = make_method("srandom", make_dt(BaseTypeKind::kVoid));
        sr.args.push_back(SubprogramArg{
            .dir = PortDir::kInput, .type = make_dt(BaseTypeKind::kInt), .name = "seed"});
        proc.methods.push_back(std::move(sr));
      }
      proc.methods.push_back(make_method("get_randstate", make_dt(BaseTypeKind::kString)));
      {
        SubprogramDecl setr = make_method("set_randstate", make_dt(BaseTypeKind::kVoid));
        setr.args.push_back(SubprogramArg{
            .dir = PortDir::kInput, .type = make_dt(BaseTypeKind::kString), .name = "state"});
        proc.methods.push_back(std::move(setr));
      }
      pkg.items.push_back(ModuleItem{.node = std::move(proc)});
    }

    // `std::semaphore` (§15.3)
    {
      ClassDecl sem;
      sem.name = "semaphore";
      sem.methods.push_back(make_method("new", make_dt(BaseTypeKind::kVoid)));
      sem.methods.push_back(make_method("put", make_dt(BaseTypeKind::kVoid)));
      sem.methods.push_back(make_method("get", make_dt(BaseTypeKind::kVoid), true));
      sem.methods.push_back(make_method("try_get", make_dt(BaseTypeKind::kInt)));
      pkg.items.push_back(ModuleItem{.node = std::move(sem)});
    }

    // `std::mailbox #(type T = int)` (§15.4)
    {
      ClassDecl mb;
      mb.name = "mailbox";
      ParamDecl tp;
      tp.is_type_param = true;
      tp.has_default_type = true;
      tp.name = "T";
      tp.type = make_dt(BaseTypeKind::kInt);
      mb.params.push_back(std::move(tp));
      mb.methods.push_back(make_method("new", make_dt(BaseTypeKind::kVoid)));
      mb.methods.push_back(make_method("num", make_dt(BaseTypeKind::kInt)));
      mb.methods.push_back(make_method("put", make_dt(BaseTypeKind::kVoid), true));
      mb.methods.push_back(make_method("try_put", make_dt(BaseTypeKind::kInt)));
      mb.methods.push_back(make_method("get", make_dt(BaseTypeKind::kVoid), true));
      mb.methods.push_back(make_method("try_get", make_dt(BaseTypeKind::kInt)));
      mb.methods.push_back(make_method("peek", make_dt(BaseTypeKind::kVoid), true));
      mb.methods.push_back(make_method("try_peek", make_dt(BaseTypeKind::kInt)));
      pkg.items.push_back(ModuleItem{.node = std::move(mb)});
    }

    // `std::weak_reference #(type T = int)` (IEEE 1800-2023 §8.31)
    {
      ClassDecl wr;
      wr.name = "weak_reference";
      ParamDecl tp;
      tp.is_type_param = true;
      tp.has_default_type = true;
      tp.name = "T";
      tp.type = make_dt(BaseTypeKind::kInt);
      wr.params.push_back(std::move(tp));
      wr.methods.push_back(make_method("new", make_dt(BaseTypeKind::kVoid)));
      wr.methods.push_back(make_method("get", make_dt(BaseTypeKind::kNamed, "T")));
      wr.methods.push_back(make_method("clear", make_dt(BaseTypeKind::kVoid)));
      wr.methods.push_back(make_method("get_id", make_dt(BaseTypeKind::kLongint)));
      pkg.items.push_back(ModuleItem{.node = std::move(wr)});
    }

    return pkg;
  }();
  return kStdPkg;
}

}  // namespace

const syntax::PackageDecl& GetBuiltinUpfPackageDecl() {
  static const syntax::PackageDecl kUpfPkg = [] {
    using namespace syntax;
    auto make_dt = [](BaseTypeKind kind, std::string tname = {}) {
      DataType dt;
      dt.kind = kind;
      dt.is_signed = (kind == BaseTypeKind::kInt || kind == BaseTypeKind::kLongint ||
                      kind == BaseTypeKind::kShortint || kind == BaseTypeKind::kByte);
      if (!tname.empty()) {
        dt.type_name = std::move(tname);
      }
      return dt;
    };
    auto make_int_expr = [](std::string raw) {
      return std::make_unique<Expr>(Expr{.node = IntLiteralExpr{.raw = std::move(raw)}});
    };
    auto make_real_expr = [](double val) {
      return std::make_unique<Expr>(Expr{.node = RealLiteralExpr{.value = val}});
    };
    auto make_str_expr = [](std::string val) {
      return std::make_unique<Expr>(Expr{.node = StringLiteralExpr{.value = std::move(val)}});
    };
    auto make_arg = [](std::string name, DataType dt, ExprPtr def = nullptr) {
      SubprogramArg arg;
      arg.dir = PortDir::kInput;
      arg.type = std::move(dt);
      arg.name = std::move(name);
      arg.default_value = std::move(def);
      return arg;
    };
    auto make_fn = [](std::string name, DataType ret, std::vector<SubprogramArg> args) {
      SubprogramDecl sub;
      sub.name = std::move(name);
      sub.return_type = std::move(ret);
      sub.is_task = false;
      for (SubprogramArg& a : args) {
        sub.args.push_back(std::move(a));
      }
      return sub;
    };
    auto make_enum_td = [&](std::string td_name,
                            std::initializer_list<std::pair<const char*, const char*>> members) {
      TypedefDecl td;
      td.name = std::move(td_name);
      td.type.kind = BaseTypeKind::kEnum;
      td.type.is_signed = true;
      td.type.enum_base = std::make_unique<DataType>(make_dt(BaseTypeKind::kInt));
      for (const auto& [mname, mval] : members) {
        EnumMemberDecl em;
        em.name = mname;
        em.value = make_int_expr(mval);
        td.type.enum_members.push_back(std::move(em));
      }
      return td;
    };

    PackageDecl pkg;
    pkg.name = "UPF";

    // IEEE 1801-2018 §7.4.1 `state` enum for supply net status.
    pkg.items.push_back(ModuleItem{
        .node = make_enum_td(
            "state", {{"OFF", "0"}, {"UNDETERMINED", "1"}, {"PARTIAL_ON", "2"}, {"FULL_ON", "3"}}),
    });

    // IEEE 1801-2018 §7.4 `power_state_e` enum for power-aware verification.
    pkg.items.push_back(ModuleItem{
        .node = make_enum_td("power_state_e", {{"UPF_POWER_OFF", "0"},
                                               {"UPF_POWER_ON", "1"},
                                               {"UPF_PARTIAL_ON", "2"},
                                               {"UPF_UNDETERMINED", "3"},
                                               {"UPF_CORRUPT", "4"},
                                               {"UPF_RETAIN", "5"}}),
    });

    // IEEE 1801-2018 §7.4.1 `power_state_simstate` enum.
    pkg.items.push_back(ModuleItem{
        .node = make_enum_td("power_state_simstate", {{"NORMAL", "0"},
                                                      {"CORRUPT", "1"},
                                                      {"CORRUPT_ON_ACTIVITY", "2"},
                                                      {"CORRUPT_STATE_ON_ACTIVITY", "3"},
                                                      {"CORRUPT_STATE_ON_CHANGE", "4"},
                                                      {"NOT_NORMAL", "5"}}),
    });

    // IEEE 1801-2018 §7.4.1 `supply_net_type` struct (`state` + microvolt `voltage`).
    {
      TypedefDecl td;
      td.name = "supply_net_type";
      td.type.kind = BaseTypeKind::kStructPacked;
      td.type.is_packed = true;
      StructFieldDecl f_state;
      f_state.name = "state";
      f_state.type = std::make_unique<DataType>(make_dt(BaseTypeKind::kNamed, "state"));
      td.type.struct_fields.push_back(std::move(f_state));
      StructFieldDecl f_voltage;
      f_voltage.name = "voltage";
      f_voltage.type = std::make_unique<DataType>(make_dt(BaseTypeKind::kInt));
      td.type.struct_fields.push_back(std::move(f_voltage));
      pkg.items.push_back(ModuleItem{.node = std::move(td)});
    }

    // IEEE 1801-2018 §7.4.2 supply control and query functions.
    {
      std::vector<SubprogramArg> args;
      args.push_back(make_arg("pad_name", make_dt(BaseTypeKind::kString)));
      args.push_back(make_arg("value", make_dt(BaseTypeKind::kReal), make_real_expr(1.0)));
      pkg.items.push_back(
          ModuleItem{.node = make_fn("supply_on", make_dt(BaseTypeKind::kBit), std::move(args))});
    }
    {
      std::vector<SubprogramArg> args;
      args.push_back(make_arg("pad_name", make_dt(BaseTypeKind::kString)));
      pkg.items.push_back(
          ModuleItem{.node = make_fn("supply_off", make_dt(BaseTypeKind::kBit), std::move(args))});
    }
    {
      std::vector<SubprogramArg> args;
      args.push_back(make_arg("pad_name", make_dt(BaseTypeKind::kString)));
      args.push_back(make_arg("value", make_dt(BaseTypeKind::kReal), make_real_expr(0.5)));
      pkg.items.push_back(ModuleItem{
          .node = make_fn("supply_partial_on", make_dt(BaseTypeKind::kBit), std::move(args))});
    }
    {
      std::vector<SubprogramArg> args;
      args.push_back(make_arg("name", make_dt(BaseTypeKind::kString)));
      pkg.items.push_back(ModuleItem{
          .node = make_fn("get_supply_value", make_dt(BaseTypeKind::kInt), std::move(args))});
    }
    {
      std::vector<SubprogramArg> args;
      args.push_back(make_arg("name", make_dt(BaseTypeKind::kString)));
      pkg.items.push_back(ModuleItem{
          .node = make_fn("supply_exists", make_dt(BaseTypeKind::kBit), std::move(args))});
    }
    {
      std::vector<SubprogramArg> args;
      args.push_back(make_arg("instance_name", make_dt(BaseTypeKind::kString)));
      args.push_back(make_arg("checker_name", make_dt(BaseTypeKind::kString)));
      args.push_back(make_arg("port_map", make_dt(BaseTypeKind::kString), make_str_expr("")));
      pkg.items.push_back(ModuleItem{
          .node = make_fn("bind_checker", make_dt(BaseTypeKind::kBit), std::move(args))});
    }
    {
      std::vector<SubprogramArg> args;
      args.push_back(make_arg("object_name", make_dt(BaseTypeKind::kString)));
      args.push_back(make_arg("state_name", make_dt(BaseTypeKind::kString)));
      pkg.items.push_back(ModuleItem{
          .node = make_fn("set_power_state", make_dt(BaseTypeKind::kBit), std::move(args))});
    }
    {
      std::vector<SubprogramArg> args;
      args.push_back(make_arg("object_name", make_dt(BaseTypeKind::kString)));
      pkg.items.push_back(ModuleItem{
          .node = make_fn("get_power_state", make_dt(BaseTypeKind::kString), std::move(args))});
    }
    {
      std::vector<SubprogramArg> args;
      args.push_back(make_arg("pad_name", make_dt(BaseTypeKind::kString)));
      pkg.items.push_back(ModuleItem{
          .node = make_fn("supply_on_state", make_dt(BaseTypeKind::kBit), std::move(args))});
    }
    {
      std::vector<SubprogramArg> args;
      args.push_back(make_arg("net", make_dt(BaseTypeKind::kNamed, "supply_net_type")));
      pkg.items.push_back(ModuleItem{
          .node = make_fn("get_supply_voltage", make_dt(BaseTypeKind::kReal), std::move(args))});
    }
    {
      std::vector<SubprogramArg> args;
      args.push_back(make_arg("net", make_dt(BaseTypeKind::kNamed, "supply_net_type")));
      pkg.items.push_back(
          ModuleItem{.node = make_fn("get_supply_state", make_dt(BaseTypeKind::kNamed, "state"),
                                     std::move(args))});
    }
    {
      std::vector<SubprogramArg> args;
      args.push_back(make_arg("behavior", make_dt(BaseTypeKind::kString)));
      pkg.items.push_back(ModuleItem{
          .node = make_fn("set_simstate_behavior", make_dt(BaseTypeKind::kBit), std::move(args))});
    }
    {
      std::vector<SubprogramArg> args;
      args.push_back(make_arg("strategy_name", make_dt(BaseTypeKind::kString)));
      args.push_back(make_arg("value", make_dt(BaseTypeKind::kBit)));
      pkg.items.push_back(ModuleItem{
          .node = make_fn("set_isolation_control", make_dt(BaseTypeKind::kBit), std::move(args))});
    }
    {
      std::vector<SubprogramArg> args;
      args.push_back(make_arg("strategy_name", make_dt(BaseTypeKind::kString)));
      args.push_back(make_arg("save", make_dt(BaseTypeKind::kBit)));
      args.push_back(make_arg("restore", make_dt(BaseTypeKind::kBit)));
      pkg.items.push_back(ModuleItem{
          .node = make_fn("set_retention_control", make_dt(BaseTypeKind::kBit), std::move(args))});
    }

    return pkg;
  }();
  return kUpfPkg;
}

DesignIndex DesignIndex::Build(std::span<const syntax::CompilationUnit* const> units) {
  DesignIndex idx;

  for (const syntax::CompilationUnit* unit : units) {
    if (unit == nullptr) {
      continue;
    }
    for (const syntax::PackageDecl& pkg : unit->packages) {
      idx.IndexPackage(pkg);
    }
    for (const syntax::ModuleDecl& mod : unit->modules) {
      idx.IndexModule(mod);
    }
    idx.IndexUnitItems(unit->unit_items);
  }
  if (!idx.packages_by_name_.contains("std")) {
    idx.IndexPackage(GetBuiltinStdPackageDecl());
  }
  if (!idx.packages_by_name_.contains("UPF")) {
    idx.IndexPackage(GetBuiltinUpfPackageDecl());
  }

  for (const syntax::CompilationUnit* unit : units) {
    if (unit == nullptr) {
      continue;
    }
    for (const syntax::PackageDecl& pkg : unit->packages) {
      if (const auto pit = idx.packages_by_name_.find(pkg.name);
          pit != idx.packages_by_name_.end()) {
        idx.IndexItemListPass2(pkg.items, ScopeKind::kPackage, pit->second);
      }
    }
    for (const syntax::ModuleDecl& mod : unit->modules) {
      if (const auto mit = idx.modules_by_name_.find(mod.name); mit != idx.modules_by_name_.end()) {
        idx.IndexItemListPass2(mod.items, ScopeKind::kModule, mit->second);
      }
    }
    idx.IndexItemListPass2(unit->unit_items, ScopeKind::kUnit, kInvalidSymbolId);
  }

  idx.ResolveClassInheritance();
  idx.PropagateVirtualOverrides();
  return idx;
}

DesignIndex DesignIndex::Build(const syntax::CompilationUnit& unit) {
  const syntax::CompilationUnit* ptr = &unit;
  return Build(std::span<const syntax::CompilationUnit* const>(&ptr, 1u));
}

void DesignIndex::IndexPackage(const syntax::PackageDecl& pkg) {
  const auto pid = static_cast<uint32_t>(packages_.size());
  PackageSymbol sym;
  sym.id = pid;
  sym.name = pkg.name;
  sym.decl = &pkg;
  sym.loc = pkg.loc;
  sym.span = EffectiveSpan(pkg.span, pkg.loc);
  packages_.push_back(std::move(sym));
  packages_by_name_.insert_or_assign(pkg.name, pid);
  def_spans_by_qual_name_.insert_or_assign(pkg.name, packages_[pid].span);
  IndexItemListPass1(pkg.items, ScopeKind::kPackage, pid, pkg.name);
}

void DesignIndex::IndexModule(const syntax::ModuleDecl& mod) {
  if (mod.is_extern) {
    if (const auto existing = modules_by_name_.find(mod.name); existing != modules_by_name_.end()) {
      return;
    }
  }
  const auto mid = static_cast<uint32_t>(modules_.size());
  ModuleSymbol sym;
  sym.id = mid;
  sym.name = mod.name;
  sym.is_interface = mod.is_interface;
  sym.is_program = mod.is_program;
  sym.is_checker = mod.is_checker;
  sym.is_nested = mod.is_nested;
  sym.decl = &mod;
  sym.loc = mod.loc;
  sym.span = EffectiveSpan(mod.span, mod.loc);
  modules_.push_back(std::move(sym));
  modules_by_name_.insert_or_assign(mod.name, mid);
  def_spans_by_qual_name_.insert_or_assign(mod.name, modules_[mid].span);

  for (const syntax::ParamDecl& p : mod.params) {
    (void)AddParam(p, ScopeKind::kModule, mid, mod.name);
  }
  for (const syntax::PortDecl& port : mod.ports) {
    (void)AddPortVar(port, mid, mod.name);
  }
  IndexItemListPass1(mod.items, ScopeKind::kModule, mid, mod.name);
}

void DesignIndex::IndexUnitItems(std::span<const syntax::ModuleItem> items) {
  IndexItemListPass1(items, ScopeKind::kUnit, kInvalidSymbolId, {});
}

void DesignIndex::IndexItemListPass1(std::span<const syntax::ModuleItem> items,
                                     ScopeKind owner_kind, uint32_t owner_id,
                                     std::string_view scope_prefix) {
  for (const syntax::ModuleItem& item : items) {
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, syntax::ImportDecl>) {
            if (owner_kind == ScopeKind::kPackage && owner_id < packages_.size()) {
              packages_[owner_id].imports.push_back(node);
            } else if (owner_kind == ScopeKind::kModule && owner_id < modules_.size()) {
              modules_[owner_id].imports.push_back(node);
            } else if (owner_kind == ScopeKind::kUnit) {
              unit_imports_.push_back(node);
            }
          } else if constexpr (std::is_same_v<T, syntax::PackageExportDecl>) {
            if (owner_kind == ScopeKind::kPackage && owner_id < packages_.size()) {
              packages_[owner_id].export_decls.push_back(node);
              packages_[owner_id].exports.push_back(node.package_name + "::" + node.symbol_name);
            }
          } else if constexpr (std::is_same_v<T, syntax::TypedefDecl>) {
            (void)AddTypedef(node, owner_kind, owner_id, scope_prefix);
          } else if constexpr (std::is_same_v<T, syntax::ParamDecl>) {
            (void)AddParam(node, owner_kind, owner_id, scope_prefix);
          } else if constexpr (std::is_same_v<T, syntax::VarDecl>) {
            (void)AddVar(node, owner_kind, owner_id, scope_prefix);
          } else if constexpr (std::is_same_v<T, syntax::SubprogramDecl>) {
            if (node.name.find("::") == std::string::npos) {
              (void)AddSubprogram(node, owner_kind, owner_id, scope_prefix,
                                  /*is_class_method=*/false);
            }
          } else if constexpr (std::is_same_v<T, syntax::ClassDecl>) {
            (void)IndexClassRecursive(node, owner_kind, owner_id, scope_prefix);
          } else if constexpr (std::is_same_v<T, syntax::GenerateIfDecl>) {
            IndexItemListPass1(node.then_items, owner_kind, owner_id, scope_prefix);
            IndexItemListPass1(node.else_items, owner_kind, owner_id, scope_prefix);
          } else if constexpr (std::is_same_v<T, syntax::GenerateForDecl>) {
            IndexItemListPass1(node.body_items, owner_kind, owner_id, scope_prefix);
          }
        },
        item.node);
  }
}

void DesignIndex::IndexItemListPass2(std::span<const syntax::ModuleItem> items,
                                     ScopeKind owner_kind, uint32_t owner_id) {
  for (const syntax::ModuleItem& item : items) {
    if (const auto* sub = std::get_if<syntax::SubprogramDecl>(&item.node); sub != nullptr) {
      if (sub->name.find("::") != std::string::npos) {
        LinkOutOfBodySubprogram(*sub, owner_kind, owner_id);
      }
    } else if (const auto* constr = std::get_if<syntax::ConstraintDecl>(&item.node);
               constr != nullptr && !constr->class_scope.empty()) {
      LinkOutOfBodyConstraint(*constr, owner_kind, owner_id);
    } else if (const auto* gif = std::get_if<syntax::GenerateIfDecl>(&item.node); gif != nullptr) {
      IndexItemListPass2(gif->then_items, owner_kind, owner_id);
      IndexItemListPass2(gif->else_items, owner_kind, owner_id);
    } else if (const auto* gfor = std::get_if<syntax::GenerateForDecl>(&item.node);
               gfor != nullptr) {
      IndexItemListPass2(gfor->body_items, owner_kind, owner_id);
    }
  }
}

uint32_t DesignIndex::IndexClassRecursive(const syntax::ClassDecl& cls, ScopeKind enclosing_kind,
                                          uint32_t enclosing_id,
                                          std::string_view enclosing_scope_name) {
  const auto cid = static_cast<uint32_t>(classes_.size());
  const std::string qual = MakeQualName(enclosing_scope_name, cls.name);

  ClassSymbol sym;
  sym.id = cid;
  sym.name = cls.name;
  sym.qualified_name = qual;
  sym.enclosing_scope_name = std::string(enclosing_scope_name);
  sym.enclosing_kind = enclosing_kind;
  sym.enclosing_id = enclosing_id;
  sym.decl = &cls;
  sym.is_virtual = cls.is_virtual;
  sym.is_interface_class = cls.is_interface_class;
  sym.base_name = cls.base_name;
  sym.base_param_args = cls.base_param_args;
  sym.extra_bases = cls.extra_bases;
  sym.implements_list = cls.implements_list;
  sym.imports = cls.imports;
  sym.loc = cls.loc;
  sym.span = EffectiveSpan(cls.span, cls.loc);
  for (const syntax::ConstraintDecl& c : cls.constraints) {
    sym.constraints.push_back(&c);
  }
  for (const syntax::CovergroupDecl& cg : cls.covergroups) {
    sym.covergroups.push_back(&cg);
  }

  classes_.push_back(std::move(sym));
  classes_by_qual_name_.insert_or_assign(qual, cid);
  classes_by_short_name_[cls.name].push_back(cid);
  def_spans_by_qual_name_.insert_or_assign(qual, classes_[cid].span);

  if (enclosing_kind == ScopeKind::kPackage && enclosing_id < packages_.size()) {
    packages_[enclosing_id].class_ids.push_back(cid);
    packages_[enclosing_id].classes_by_name.insert_or_assign(cls.name, cid);
  } else if (enclosing_kind == ScopeKind::kModule && enclosing_id < modules_.size()) {
    modules_[enclosing_id].class_ids.push_back(cid);
    modules_[enclosing_id].classes_by_name.insert_or_assign(cls.name, cid);
  } else if (enclosing_kind == ScopeKind::kClass && enclosing_id < classes_.size()) {
    classes_[enclosing_id].nested_class_ids.push_back(cid);
    classes_[enclosing_id].nested_classes_by_name.insert_or_assign(cls.name, cid);
  } else if (enclosing_kind == ScopeKind::kUnit) {
    unit_.class_ids.push_back(cid);
    unit_.classes_by_name.insert_or_assign(cls.name, cid);
  }

  for (const syntax::ParamDecl& p : cls.params) {
    (void)AddParam(p, ScopeKind::kClass, cid, qual);
  }
  for (const syntax::ParamDecl& lp : cls.local_params) {
    (void)AddParam(lp, ScopeKind::kClass, cid, qual);
  }
  for (const syntax::TypedefDecl& td : cls.typedefs) {
    (void)AddTypedef(td, ScopeKind::kClass, cid, qual);
  }
  for (const syntax::VarDecl& f : cls.fields) {
    (void)AddVar(f, ScopeKind::kClass, cid, qual);
  }
  for (const syntax::SubprogramDecl& m : cls.methods) {
    (void)AddSubprogram(m, ScopeKind::kClass, cid, qual, /*is_class_method=*/true);
  }
  for (const syntax::ClassDecl& nested : cls.nested_classes) {
    (void)IndexClassRecursive(nested, ScopeKind::kClass, cid, qual);
  }
  return cid;
}

uint32_t DesignIndex::AddTypedef(const syntax::TypedefDecl& td, ScopeKind owner_kind,
                                 uint32_t owner_id, std::string_view scope_prefix) {
  const auto tid = static_cast<uint32_t>(typedefs_.size());
  const std::string qual = MakeQualName(scope_prefix, td.name);
  const SourceSpan sp{.start = td.loc, .end = td.loc};
  typedefs_.push_back(TypedefSymbol{.id = tid,
                                    .name = td.name,
                                    .qualified_name = qual,
                                    .decl = &td,
                                    .owner_kind = owner_kind,
                                    .owner_id = owner_id,
                                    .loc = td.loc,
                                    .span = sp});
  def_spans_by_qual_name_.insert_or_assign(qual, sp);

  if (owner_kind == ScopeKind::kPackage && owner_id < packages_.size()) {
    packages_[owner_id].typedef_ids.push_back(tid);
    packages_[owner_id].typedefs_by_name.insert_or_assign(td.name, tid);
  } else if (owner_kind == ScopeKind::kModule && owner_id < modules_.size()) {
    modules_[owner_id].typedef_ids.push_back(tid);
    modules_[owner_id].typedefs_by_name.insert_or_assign(td.name, tid);
  } else if (owner_kind == ScopeKind::kClass && owner_id < classes_.size()) {
    classes_[owner_id].typedef_ids.push_back(tid);
    classes_[owner_id].typedefs_by_name.insert_or_assign(td.name, tid);
  } else if (owner_kind == ScopeKind::kUnit) {
    unit_.typedef_ids.push_back(tid);
    unit_.typedefs_by_name.insert_or_assign(td.name, tid);
  }

  if (td.type.kind == syntax::BaseTypeKind::kEnum) {
    RegisterEnumMembers(td.type, tid, owner_kind, owner_id, scope_prefix);
  }
  return tid;
}

void DesignIndex::RegisterEnumMembers(const syntax::DataType& dt, uint32_t typedef_id,
                                      ScopeKind owner_kind, uint32_t owner_id,
                                      std::string_view scope_prefix) {
  int64_t next_val = 0;
  for (const syntax::EnumMemberDecl& em : dt.enum_members) {
    std::optional<int64_t> val;
    if (em.value != nullptr) {
      val = TryEvalSimpleIntLiteral(*em.value);
      if (val.has_value()) {
        next_val = *val + 1;
      }
    } else {
      val = next_val;
      ++next_val;
    }

    const auto eid = static_cast<uint32_t>(enum_consts_.size());
    const std::string qual = MakeQualName(scope_prefix, em.name);
    const SourceSpan sp{.start = em.loc, .end = em.loc};
    enum_consts_.push_back(EnumConstSymbol{.id = eid,
                                           .name = em.name,
                                           .qualified_name = qual,
                                           .typedef_id = typedef_id,
                                           .enum_type = &dt,
                                           .decl = &em,
                                           .inferred_value = val,
                                           .owner_kind = owner_kind,
                                           .owner_id = owner_id,
                                           .loc = em.loc,
                                           .span = sp});
    def_spans_by_qual_name_.insert_or_assign(qual, sp);

    if (owner_kind == ScopeKind::kPackage && owner_id < packages_.size()) {
      packages_[owner_id].enum_const_ids.push_back(eid);
      packages_[owner_id].enum_consts_by_name.insert_or_assign(em.name, eid);
    } else if (owner_kind == ScopeKind::kModule && owner_id < modules_.size()) {
      modules_[owner_id].enum_const_ids.push_back(eid);
      modules_[owner_id].enum_consts_by_name.insert_or_assign(em.name, eid);
    } else if (owner_kind == ScopeKind::kClass && owner_id < classes_.size()) {
      classes_[owner_id].enum_const_ids.push_back(eid);
      classes_[owner_id].enum_consts_by_name.insert_or_assign(em.name, eid);
    } else if (owner_kind == ScopeKind::kUnit) {
      unit_.enum_const_ids.push_back(eid);
      unit_.enum_consts_by_name.insert_or_assign(em.name, eid);
    }
  }
}

uint32_t DesignIndex::AddParam(const syntax::ParamDecl& param, ScopeKind owner_kind,
                               uint32_t owner_id, std::string_view scope_prefix) {
  const auto pid = static_cast<uint32_t>(params_.size());
  const std::string qual = MakeQualName(scope_prefix, param.name);
  const SourceSpan sp{.start = param.loc, .end = param.loc};
  params_.push_back(ParamSymbol{.id = pid,
                                .name = param.name,
                                .qualified_name = qual,
                                .is_localparam = param.is_localparam,
                                .is_type_param = param.is_type_param,
                                .decl = &param,
                                .owner_kind = owner_kind,
                                .owner_id = owner_id,
                                .loc = param.loc,
                                .span = sp});
  def_spans_by_qual_name_.insert_or_assign(qual, sp);

  if (owner_kind == ScopeKind::kPackage && owner_id < packages_.size()) {
    packages_[owner_id].param_ids.push_back(pid);
    packages_[owner_id].params_by_name.insert_or_assign(param.name, pid);
  } else if (owner_kind == ScopeKind::kModule && owner_id < modules_.size()) {
    modules_[owner_id].param_ids.push_back(pid);
    modules_[owner_id].params_by_name.insert_or_assign(param.name, pid);
  } else if (owner_kind == ScopeKind::kClass && owner_id < classes_.size()) {
    classes_[owner_id].param_ids.push_back(pid);
    classes_[owner_id].params_by_name.insert_or_assign(param.name, pid);
  } else if (owner_kind == ScopeKind::kUnit) {
    unit_.param_ids.push_back(pid);
    unit_.params_by_name.insert_or_assign(param.name, pid);
  }
  return pid;
}

uint32_t DesignIndex::AddVar(const syntax::VarDecl& var, ScopeKind owner_kind, uint32_t owner_id,
                             std::string_view scope_prefix) {
  const auto vid = static_cast<uint32_t>(vars_.size());
  const std::string qual = MakeQualName(scope_prefix, var.name);
  const SourceSpan sp = EffectiveSpan(var.span, var.loc);
  vars_.push_back(VarSymbol{.id = vid,
                            .name = var.name,
                            .qualified_name = qual,
                            .canonical_type = FormatDataTypeWithDims(var.type, var.unpacked_dims),
                            .decl = &var,
                            .port_decl = nullptr,
                            .is_static = var.is_static,
                            .is_local = var.is_local,
                            .is_protected = var.is_protected,
                            .is_const = var.is_const,
                            .owner_kind = owner_kind,
                            .owner_id = owner_id,
                            .loc = var.loc,
                            .span = sp});
  def_spans_by_qual_name_.insert_or_assign(qual, sp);

  if (owner_kind == ScopeKind::kPackage && owner_id < packages_.size()) {
    packages_[owner_id].var_ids.push_back(vid);
    packages_[owner_id].vars_by_name.insert_or_assign(var.name, vid);
  } else if (owner_kind == ScopeKind::kModule && owner_id < modules_.size()) {
    modules_[owner_id].var_ids.push_back(vid);
    modules_[owner_id].vars_by_name.insert_or_assign(var.name, vid);
  } else if (owner_kind == ScopeKind::kClass && owner_id < classes_.size()) {
    classes_[owner_id].field_ids.push_back(vid);
    classes_[owner_id].fields_by_name.insert_or_assign(var.name, vid);
  } else if (owner_kind == ScopeKind::kUnit) {
    unit_.var_ids.push_back(vid);
    unit_.vars_by_name.insert_or_assign(var.name, vid);
  }

  if (var.type.kind == syntax::BaseTypeKind::kEnum) {
    RegisterEnumMembers(var.type, kInvalidSymbolId, owner_kind, owner_id, scope_prefix);
  }
  return vid;
}

uint32_t DesignIndex::AddPortVar(const syntax::PortDecl& port, uint32_t module_id,
                                 std::string_view scope_prefix) {
  const auto vid = static_cast<uint32_t>(vars_.size());
  const std::string qual = MakeQualName(scope_prefix, port.name);
  const SourceSpan sp{.start = port.loc, .end = port.loc};
  vars_.push_back(VarSymbol{.id = vid,
                            .name = port.name,
                            .qualified_name = qual,
                            .canonical_type = FormatDataTypeWithDims(port.type, port.unpacked_dims),
                            .decl = nullptr,
                            .port_decl = &port,
                            .is_static = true,
                            .owner_kind = ScopeKind::kModule,
                            .owner_id = module_id,
                            .loc = port.loc,
                            .span = sp});
  def_spans_by_qual_name_.insert_or_assign(qual, sp);
  if (module_id < modules_.size()) {
    modules_[module_id].var_ids.push_back(vid);
    modules_[module_id].vars_by_name.insert_or_assign(port.name, vid);
  }
  return vid;
}

uint32_t DesignIndex::AddSubprogram(const syntax::SubprogramDecl& sub, ScopeKind owner_kind,
                                    uint32_t owner_id, std::string_view scope_prefix,
                                    bool is_class_method) {
  const auto sid = static_cast<uint32_t>(subprograms_.size());
  const std::string qual = MakeQualName(scope_prefix, sub.name);
  const SourceSpan sp = EffectiveSpan(sub.span, sub.loc);

  bool iface_method_virtual = false;
  if (is_class_method && owner_kind == ScopeKind::kClass && owner_id < classes_.size()) {
    iface_method_virtual = classes_[owner_id].is_interface_class && sub.name != "new";
  }

  const bool is_virt = sub.is_virtual || sub.is_pure || iface_method_virtual;
  subprograms_.push_back(SubprogramSymbol{.id = sid,
                                          .name = sub.name,
                                          .qualified_name = qual,
                                          .decl = &sub,
                                          .proto_decl = sub.is_extern ? &sub : nullptr,
                                          .impl_decl = sub.is_extern ? nullptr : &sub,
                                          .is_task = sub.is_task,
                                          .is_virtual = is_virt,
                                          .is_effectively_virtual = is_virt,
                                          .is_static = sub.is_static,
                                          .is_extern = sub.is_extern,
                                          .is_pure = sub.is_pure,
                                          .is_local = sub.is_local,
                                          .is_protected = sub.is_protected,
                                          .has_out_of_body_impl = false,
                                          .owner_kind = owner_kind,
                                          .owner_id = owner_id,
                                          .loc = sub.loc,
                                          .span = sp,
                                          .proto_span = sub.is_extern ? sp : SourceSpan{}});
  def_spans_by_qual_name_.insert_or_assign(qual, sp);

  if (owner_kind == ScopeKind::kPackage && owner_id < packages_.size()) {
    packages_[owner_id].subprogram_ids.push_back(sid);
    packages_[owner_id].subprograms_by_name.insert_or_assign(sub.name, sid);
  } else if (owner_kind == ScopeKind::kModule && owner_id < modules_.size()) {
    modules_[owner_id].subprogram_ids.push_back(sid);
    modules_[owner_id].subprograms_by_name.insert_or_assign(sub.name, sid);
  } else if (owner_kind == ScopeKind::kClass && owner_id < classes_.size()) {
    classes_[owner_id].method_ids.push_back(sid);
    classes_[owner_id].methods_by_name.insert_or_assign(sub.name, sid);
  } else if (owner_kind == ScopeKind::kUnit) {
    unit_.subprogram_ids.push_back(sid);
    unit_.subprograms_by_name.insert_or_assign(sub.name, sid);
  }
  return sid;
}

void DesignIndex::LinkOutOfBodySubprogram(const syntax::SubprogramDecl& sub,
                                          ScopeKind enclosing_kind, uint32_t enclosing_id) {
  const size_t sep = sub.name.rfind("::");
  if (sep == std::string::npos) {
    return;
  }
  const std::string_view class_path(sub.name.data(), sep);
  const std::string_view method_name(sub.name.data() + sep + 2u, sub.name.size() - sep - 2u);

  ScopeContext ctx;
  if (enclosing_kind == ScopeKind::kPackage) {
    ctx.package_id = enclosing_id;
  } else if (enclosing_kind == ScopeKind::kModule) {
    ctx.module_id = enclosing_id;
  }

  uint32_t cid = ResolveClassNameInScope(class_path, ctx, /*allow_unique_fallback=*/true);
  if (cid == kInvalidSymbolId && enclosing_kind == ScopeKind::kPackage &&
      enclosing_id < packages_.size()) {
    const std::string qualified = packages_[enclosing_id].name + "::" + std::string(class_path);
    if (const auto qit = classes_by_qual_name_.find(qualified);
        qit != classes_by_qual_name_.end()) {
      cid = qit->second;
    }
  }
  if (cid == kInvalidSymbolId || cid >= classes_.size()) {
    return;
  }

  ClassSymbol& cls = classes_[cid];
  const SourceSpan impl_span = EffectiveSpan(sub.span, sub.loc);
  const auto mit = cls.methods_by_name.find(std::string(method_name));
  if (mit != cls.methods_by_name.end() && mit->second < subprograms_.size()) {
    SubprogramSymbol& ms = subprograms_[mit->second];
    if (ms.proto_decl == nullptr && ms.is_extern) {
      ms.proto_decl = ms.decl;
    }
    ms.decl = &sub;
    ms.impl_decl = &sub;
    ms.has_out_of_body_impl = true;
    ms.loc = sub.loc;
    ms.span = impl_span;
    def_spans_by_qual_name_.insert_or_assign(ms.qualified_name, impl_span);
    return;
  }

  const uint32_t sid = AddSubprogram(sub, ScopeKind::kClass, cid, cls.qualified_name,
                                     /*is_class_method=*/true);
  if (sid < subprograms_.size()) {
    subprograms_[sid].name = std::string(method_name);
    subprograms_[sid].qualified_name = MakeQualName(cls.qualified_name, method_name);
    subprograms_[sid].has_out_of_body_impl = true;
    cls.methods_by_name.erase(sub.name);
    cls.methods_by_name.insert_or_assign(std::string(method_name), sid);
    def_spans_by_qual_name_.insert_or_assign(subprograms_[sid].qualified_name, impl_span);
  }
}

void DesignIndex::LinkOutOfBodyConstraint(const syntax::ConstraintDecl& constr,
                                          ScopeKind enclosing_kind, uint32_t enclosing_id) {
  ScopeContext ctx;
  if (enclosing_kind == ScopeKind::kPackage) {
    ctx.package_id = enclosing_id;
  } else if (enclosing_kind == ScopeKind::kModule) {
    ctx.module_id = enclosing_id;
  }
  const uint32_t cid =
      ResolveClassNameInScope(constr.class_scope, ctx, /*allow_unique_fallback=*/true);
  if (cid < classes_.size()) {
    classes_[cid].constraints.push_back(&constr);
  }
}

void DesignIndex::ResolveClassInheritance() {
  for (ClassSymbol& cls : classes_) {
    ScopeContext ctx;
    if (cls.enclosing_kind == ScopeKind::kPackage) {
      ctx.package_id = cls.enclosing_id;
    } else if (cls.enclosing_kind == ScopeKind::kModule) {
      ctx.module_id = cls.enclosing_id;
    } else if (cls.enclosing_kind == ScopeKind::kClass) {
      ctx.class_id = cls.enclosing_id;
      uint32_t cur = cls.enclosing_id;
      while (cur < classes_.size()) {
        if (classes_[cur].enclosing_kind == ScopeKind::kPackage) {
          ctx.package_id = classes_[cur].enclosing_id;
          break;
        }
        if (classes_[cur].enclosing_kind == ScopeKind::kModule) {
          ctx.module_id = classes_[cur].enclosing_id;
          break;
        }
        if (classes_[cur].enclosing_kind != ScopeKind::kClass) {
          break;
        }
        cur = classes_[cur].enclosing_id;
      }
    }
    ctx.extra_imports = cls.imports;

    if (!cls.base_name.empty()) {
      cls.base_class_id =
          ResolveClassNameInScope(cls.base_name, ctx, /*allow_unique_fallback=*/true);
    }
    cls.extra_base_ids.clear();
    for (const syntax::ClassBaseRef& extra : cls.extra_bases) {
      const uint32_t eid = ResolveClassNameInScope(extra.name, ctx, /*allow_unique_fallback=*/true);
      if (eid != kInvalidSymbolId) {
        cls.extra_base_ids.push_back(eid);
      }
    }
    cls.implements_ids.clear();
    for (const syntax::ClassBaseRef& iface : cls.implements_list) {
      const uint32_t iid = ResolveClassNameInScope(iface.name, ctx, /*allow_unique_fallback=*/true);
      if (iid != kInvalidSymbolId) {
        cls.implements_ids.push_back(iid);
      }
    }
  }
}

void DesignIndex::PropagateVirtualOverrides() {
  bool changed = true;
  for (size_t iter = 0; iter <= classes_.size() && changed; ++iter) {
    changed = false;
    for (ClassSymbol& cls : classes_) {
      for (const uint32_t mid : cls.method_ids) {
        if (mid >= subprograms_.size() || subprograms_[mid].IsVirtual() ||
            subprograms_[mid].name == "new") {
          continue;
        }
        if (FindMethodOverrideBase(cls.id, subprograms_[mid].name) != nullptr) {
          subprograms_[mid].is_effectively_virtual = true;
          changed = true;
        }
      }
    }
  }
}

}  // namespace sv::sema
