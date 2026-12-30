/// @file
/// @brief DataType-to-`ResolvedType` resolution (typedefs, enums, structs, unions, packed/unpacked
/// dims).
///
/// Invariant: cycle-safe typedef resolution using `ClampedRangeSpan` for dimension widths.

#include "sv/sema/type_resolver.hpp"

#include <algorithm>
#include <cstdlib>
#include <type_traits>
#include <utility>
#include <variant>

#include "sv/base/logic4.hpp"
#include "sv/base/range_span.hpp"
#include "sv/sema/type_format.hpp"

namespace sv::sema {

namespace {

constexpr uint32_t kMaxResolveDepth = 32;

struct ActiveClassValParams {
  uint32_t class_id = kInvalidSymbolId;
  const std::unordered_map<std::string, int64_t>* values = nullptr;
};

thread_local ActiveClassValParams g_active_class_val_params{};

struct ScopedClassValParams {
  ActiveClassValParams prev;
  ScopedClassValParams(uint32_t class_id,
                       const std::unordered_map<std::string, int64_t>* values) noexcept
      : prev(g_active_class_val_params) {
    g_active_class_val_params = ActiveClassValParams{.class_id = class_id, .values = values};
  }
  ~ScopedClassValParams() noexcept { g_active_class_val_params = prev; }
  ScopedClassValParams(const ScopedClassValParams&) = delete;
  ScopedClassValParams& operator=(const ScopedClassValParams&) = delete;
};

uint32_t Clog2U64(uint64_t v) noexcept {
  if (v <= 1u) {
    return 0u;
  }
  uint64_t x = v - 1u;
  uint32_t bits = 0;
  while (x > 0u) {
    x >>= 1u;
    ++bits;
  }
  return bits;
}

ResolvedType MakeSimpleType(syntax::BaseTypeKind kind, uint32_t width, bool is_signed,
                            bool four_state, bool is_shortreal = false) {
  ResolvedType rt;
  rt.kind = kind;
  rt.width = width;
  rt.msb = width > 0u ? static_cast<int32_t>(width - 1u) : 0;
  rt.lsb = 0;
  rt.is_signed = is_signed;
  rt.is_packed = true;
  rt.four_state = four_state;
  rt.is_shortreal = is_shortreal;
  return rt;
}

ExprTypeResult MakeExprResult(ResolvedType rt, std::string tname = {}) {
  ExprTypeResult res;
  res.type = std::move(rt);
  res.type_name = tname.empty() ? FormatResolvedType(res.type) : std::move(tname);
  res.is_valid = true;
  return res;
}

ExprTypeResult MakeClassExprResult(const ClassSymbol& cls) {
  ResolvedType rt;
  rt.kind = syntax::BaseTypeKind::kNamed;
  rt.width = 64;
  rt.is_packed = false;
  rt.four_state = false;
  rt.type_name = cls.name;
  ExprTypeResult out = MakeExprResult(std::move(rt), cls.name);
  out.class_sym = &cls;
  return out;
}

std::string EffectiveClassTypeName(const ClassSymbol& cls,
                                   std::span<const syntax::ClassParamArg> args) {
  if (!args.empty()) {
    return cls.name + FormatClassParamArgs(args);
  }
  return cls.name;
}

ResolvedType StructFieldToResolvedType(const ResolvedStructField& sf) {
  ResolvedType rt;
  if (sf.is_real) {
    rt.kind = syntax::BaseTypeKind::kReal;
    rt.is_shortreal = sf.is_shortreal;
    rt.width = sf.is_shortreal ? 32u : 64u;
    rt.is_signed = true;
    rt.is_packed = false;
    rt.four_state = false;
    return rt;
  }
  if (sf.is_void) {
    rt.kind = syntax::BaseTypeKind::kVoid;
    rt.width = 0;
    rt.four_state = false;
    return rt;
  }
  if (!sf.sub_fields.empty()) {
    rt.kind = syntax::BaseTypeKind::kStructPacked;
    rt.width = sf.width;
    rt.msb = sf.width > 0u ? static_cast<int32_t>(sf.width - 1u) : 0;
    rt.is_signed = sf.is_signed;
    rt.is_packed = sf.is_packed;
    rt.four_state = sf.four_state;
    rt.packed_elem_width = sf.packed_elem_width;
    rt.packed_elem_signed_mask = sf.packed_elem_signed_mask;
    rt.packed_dims = sf.packed_dims;
    rt.struct_fields = sf.sub_fields;
    return rt;
  }
  rt.kind = sf.four_state ? syntax::BaseTypeKind::kLogic : syntax::BaseTypeKind::kBit;
  rt.width = sf.width;
  rt.msb = sf.width > 0u ? static_cast<int32_t>(sf.width - 1u) : 0;
  rt.packed_elem_width = sf.packed_elem_width;
  rt.packed_elem_signed_mask = sf.packed_elem_signed_mask;
  rt.packed_dims = sf.packed_dims;
  rt.is_signed = sf.is_signed;
  rt.is_packed = sf.is_packed;
  rt.four_state = sf.four_state;
  return rt;
}

}  // namespace

TypeResolver::TypeResolver(const DesignIndex& index) : index_(index) {}

ScopeContext TypeResolver::MakeOwnerScope(ScopeKind owner_kind, uint32_t owner_id) const {
  ScopeContext out;
  if (owner_kind == ScopeKind::kPackage) {
    out.package_id = owner_id;
  } else if (owner_kind == ScopeKind::kModule) {
    out.module_id = owner_id;
  } else if (owner_kind == ScopeKind::kClass) {
    return MakeClassScope(owner_id);
  }
  return out;
}

ScopeContext TypeResolver::MakePackageScope(uint32_t package_id) const noexcept {
  return ScopeContext{.package_id = package_id};
}

ScopeContext TypeResolver::MakeModuleScope(uint32_t module_id) const noexcept {
  return ScopeContext{.module_id = module_id};
}

ScopeContext TypeResolver::MakeClassScope(uint32_t class_id) const {
  ScopeContext out;
  out.class_id = class_id;
  uint32_t cur = class_id;
  while (const ClassSymbol* cls = index_.GetClass(cur)) {
    if (cls->enclosing_kind == ScopeKind::kPackage) {
      out.package_id = cls->enclosing_id;
      break;
    }
    if (cls->enclosing_kind == ScopeKind::kModule) {
      out.module_id = cls->enclosing_id;
      break;
    }
    if (cls->enclosing_kind != ScopeKind::kClass) {
      break;
    }
    cur = cls->enclosing_id;
  }
  return out;
}

std::optional<int64_t> TypeResolver::TryEvalConstInt(const syntax::Expr& expr,
                                                     const ScopeContext& ctx,
                                                     uint32_t depth) const {
  if (depth > kMaxResolveDepth) {
    return std::nullopt;
  }
  return std::visit(
      [&](const auto& node) -> std::optional<int64_t> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, syntax::IntLiteralExpr>) {
          if (auto lv = Logic4::ParseSvLiteral(node.raw); lv.has_value()) {
            if (const auto u = lv->Resize(64, lv->IsSigned()).ToU64(); u.has_value()) {
              return static_cast<int64_t>(*u);
            }
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, syntax::IdentExpr>) {
          if (node.scope_chain.empty() && node.package_scope.empty() &&
              g_active_class_val_params.values != nullptr &&
              ctx.class_id == g_active_class_val_params.class_id) {
            if (const auto vit = g_active_class_val_params.values->find(node.name);
                vit != g_active_class_val_params.values->end()) {
              return vit->second;
            }
          }
          ScopedSymbolResult sym;
          if (!node.scope_chain.empty()) {
            sym = index_.LookupScopedSymbol(FormatScopeChain(node.scope_chain), node.name);
          } else if (!node.package_scope.empty()) {
            sym = index_.LookupScopedSymbol(node.package_scope, node.name);
          } else {
            sym = index_.LookupVisibleSymbol(node.name, ctx);
          }
          if (sym.kind == ScopedSymbolResult::Kind::kParam && sym.param_sym != nullptr &&
              sym.param_sym->decl != nullptr && sym.param_sym->decl->default_value != nullptr) {
            const ScopeContext oc =
                MakeOwnerScope(sym.param_sym->owner_kind, sym.param_sym->owner_id);
            return TryEvalConstInt(*sym.param_sym->decl->default_value, oc, depth + 1u);
          }
          if (sym.kind == ScopedSymbolResult::Kind::kEnumConst && sym.enum_const != nullptr) {
            return sym.enum_const->inferred_value;
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, syntax::UnaryExpr>) {
          if (node.operand == nullptr) {
            return std::nullopt;
          }
          const auto v = TryEvalConstInt(*node.operand, ctx, depth + 1u);
          if (!v.has_value()) {
            return std::nullopt;
          }
          switch (node.op) {
            case syntax::UnaryOp::kPlus:
              return v;
            case syntax::UnaryOp::kMinus:
              return -(*v);
            case syntax::UnaryOp::kBitNot:
              return static_cast<int64_t>(~static_cast<uint64_t>(*v));
            case syntax::UnaryOp::kLogNot:
              return (*v == 0) ? 1 : 0;
            default:
              return std::nullopt;
          }
        } else if constexpr (std::is_same_v<T, syntax::BinaryExpr>) {
          if (node.lhs == nullptr || node.rhs == nullptr) {
            return std::nullopt;
          }
          const auto a = TryEvalConstInt(*node.lhs, ctx, depth + 1u);
          const auto b = TryEvalConstInt(*node.rhs, ctx, depth + 1u);
          if (!a.has_value() || !b.has_value()) {
            return std::nullopt;
          }
          const auto ua = static_cast<uint64_t>(*a);
          const auto ub = static_cast<uint64_t>(*b);
          switch (node.op) {
            case syntax::BinaryOp::kAdd:
              return *a + *b;
            case syntax::BinaryOp::kSub:
              return *a - *b;
            case syntax::BinaryOp::kMul:
              return *a * *b;
            case syntax::BinaryOp::kDiv:
              return (*b != 0) ? std::optional<int64_t>(*a / *b) : std::nullopt;
            case syntax::BinaryOp::kMod:
              return (*b != 0) ? std::optional<int64_t>(*a % *b) : std::nullopt;
            case syntax::BinaryOp::kShl:
            case syntax::BinaryOp::kAShl:
              return (*b >= 0 && *b < 64) ? std::optional<int64_t>(static_cast<int64_t>(ua << ub))
                                          : std::nullopt;
            case syntax::BinaryOp::kShr:
              return (*b >= 0 && *b < 64) ? std::optional<int64_t>(static_cast<int64_t>(ua >> ub))
                                          : std::nullopt;
            case syntax::BinaryOp::kAShr:
              if (*b < 0 || *b >= 64) {
                return std::nullopt;
              }
              return (*a >= 0) ? static_cast<int64_t>(ua >> ub)
                               : static_cast<int64_t>(~((~ua) >> ub));
            case syntax::BinaryOp::kBitAnd:
              return static_cast<int64_t>(ua & ub);
            case syntax::BinaryOp::kBitOr:
              return static_cast<int64_t>(ua | ub);
            case syntax::BinaryOp::kBitXor:
              return static_cast<int64_t>(ua ^ ub);
            default:
              return std::nullopt;
          }
        } else if constexpr (std::is_same_v<T, syntax::CallExpr>) {
          if (const auto* id = node.callee != nullptr
                                   ? std::get_if<syntax::IdentExpr>(&node.callee->node)
                                   : nullptr;
              id != nullptr && id->name == "$clog2" && node.args.size() == 1u &&
              node.args[0] != nullptr) {
            const auto v = TryEvalConstInt(*node.args[0], ctx, depth + 1u);
            if (v.has_value() && *v >= 0) {
              return static_cast<int64_t>(Clog2U64(static_cast<uint64_t>(*v)));
            }
          }
          return std::nullopt;
        } else {
          return std::nullopt;
        }
      },
      expr.node);
}

ResolvedUnpackedDim TypeResolver::ResolveUnpackedDim(const syntax::RangeDim& dim,
                                                     const ScopeContext& ctx) const {
  ResolvedUnpackedDim out;
  out.kind = dim.kind;
  out.assoc_key_type = dim.assoc_key_type;
  if (dim.kind == syntax::RangeDim::Kind::kRange && dim.msb != nullptr && dim.lsb != nullptr) {
    const auto hi = TryEvalConstInt(*dim.msb, ctx);
    const auto lo = TryEvalConstInt(*dim.lsb, ctx);
    if (hi.has_value() && lo.has_value()) {
      out.left = static_cast<int32_t>(*hi);
      out.right = static_cast<int32_t>(*lo);
      out.count = sv::base::ClampedRangeSpan(*hi, *lo);
    }
  } else if (dim.kind == syntax::RangeDim::Kind::kSize && dim.msb != nullptr) {
    if (const auto sz = TryEvalConstInt(*dim.msb, ctx); sz.has_value() && *sz > 0) {
      out.left = 0;
      out.right = static_cast<int32_t>(*sz - 1);
      out.count = static_cast<uint32_t>(*sz);
    }
  }
  return out;
}

std::unordered_map<std::string, ResolvedType> TypeResolver::BindClassTypeArgs(
    const ClassSymbol& cls, std::span<const syntax::ClassParamArg> args,
    const ScopeContext& ctx) const {
  std::unordered_map<std::string, ResolvedType> bindings;
  if (cls.decl == nullptr) {
    return bindings;
  }
  const auto& params = cls.decl->params;
  for (const syntax::ParamDecl& p : params) {
    if (p.is_type_param) {
      bindings.insert_or_assign(p.name, ResolveDataType(p.type, ctx));
    }
  }
  for (size_t i = 0; i < args.size(); ++i) {
    const syntax::ClassParamArg& arg = args[i];
    std::string pname = arg.param_name;
    if (pname.empty() && i < params.size()) {
      pname = params[i].name;
    }
    if (pname.empty()) {
      continue;
    }
    if (arg.is_type && arg.type_val != nullptr) {
      bindings.insert_or_assign(pname, ResolveDataType(*arg.type_val, ctx));
    } else if (arg.expr_val != nullptr) {
      if (const auto* id = std::get_if<syntax::IdentExpr>(&arg.expr_val->node); id != nullptr) {
        bindings.insert_or_assign(pname, ResolveIdentTypeImpl(*id, ctx, 0u));
      }
    }
  }
  return bindings;
}

ResolvedType TypeResolver::ResolveDataType(const syntax::DataType& dt,
                                           const ScopeContext& ctx) const {
  return ResolveDataTypeImpl(dt, ctx, 0u).type;
}

ResolvedType TypeResolver::ResolveIdentTypeImpl(const syntax::IdentExpr& id,
                                                const ScopeContext& ctx, uint32_t depth) const {
  if (id.scope_chain.empty()) {
    syntax::DataType ndt;
    ndt.kind = syntax::BaseTypeKind::kNamed;
    ndt.type_name = id.name;
    ndt.package_name = id.package_scope;
    return ResolveDataTypeImpl(ndt, ctx, depth).type;
  }
  std::string_view raw_pkg;
  std::span<const syntax::ScopeSegment> raw_segs = id.scope_chain;
  auto is_pkg_seg = [&](std::string_view name) {
    return index_.FindPackage(name) != nullptr || name == "std" || name == "$unit";
  };
  if (raw_segs.size() == 1u && raw_segs[0].param_args.empty() && is_pkg_seg(raw_segs[0].name)) {
    syntax::DataType ndt;
    ndt.kind = syntax::BaseTypeKind::kNamed;
    ndt.type_name = id.name;
    ndt.package_name = raw_segs[0].name;
    return ResolveDataTypeImpl(ndt, ctx, depth).type;
  }
  if (raw_segs[0].param_args.empty() && is_pkg_seg(raw_segs[0].name)) {
    raw_pkg = raw_segs[0].name;
    raw_segs = raw_segs.subspan(1u);
  }
  return ResolveClassScopedChainImpl(raw_pkg, raw_segs, id.name, {}, syntax::NetKind::kNone, {}, {},
                                     id.name, ctx, depth)
      .type;
}

TypeResolver::FullTypeInfo TypeResolver::ResolveClassScopedChainImpl(
    std::string_view raw_pkg_name, std::span<const syntax::ScopeSegment> raw_segments,
    std::string_view member_name, std::span<const syntax::ClassParamArg> member_param_args,
    syntax::NetKind net_kind, syntax::DriveStrengthSpec drive_strength,
    syntax::ChargeStrength charge_strength, std::string_view fallback_type_name,
    const ScopeContext& ctx, uint32_t depth) const {
  FullTypeInfo info;
  ResolvedType& rt = info.type;
  rt.kind = syntax::BaseTypeKind::kNamed;
  rt.net_kind = net_kind;
  rt.drive_strength = drive_strength;
  rt.charge_strength = charge_strength;
  rt.type_name = std::string(member_name);
  if (depth >= 16u) {
    rt.width = 64;
    rt.is_packed = false;
    rt.four_state = false;
    rt.type_name = std::string(fallback_type_name);
    info.type_name = FormatResolvedType(rt);
    return info;
  }

  std::string pkg_prefix;
  struct SegRef {
    std::string_view name;
    std::span<const syntax::ClassParamArg> args;
  };
  std::vector<SegRef> segs;
  segs.reserve(raw_segments.size() + 1u);
  if (!raw_pkg_name.empty()) {
    if (index_.FindPackage(raw_pkg_name) != nullptr || raw_pkg_name == "std" ||
        raw_pkg_name == "$unit") {
      pkg_prefix = std::string(raw_pkg_name);
    } else {
      segs.push_back(SegRef{.name = raw_pkg_name, .args = {}});
    }
  }
  for (const syntax::ScopeSegment& s : raw_segments) {
    segs.push_back(SegRef{.name = s.name, .args = s.param_args});
  }

  std::string cur_qual = pkg_prefix;
  const ClassSymbol* cur_cls = nullptr;
  ScopeContext cls_ctx;
  std::unordered_map<std::string, int64_t> val_bindings;
  std::unordered_map<std::string, ResolvedType> last_own_type_params;
  bool chain_ok = !segs.empty();

  for (size_t si = 0; si < segs.size(); ++si) {
    if (!cur_qual.empty()) {
      cur_qual.append("::");
    }
    cur_qual.append(segs[si].name);
    const ClassSymbol* next_cls = nullptr;
    if (cur_cls != nullptr) {
      const ClassMemberResult nmem =
          index_.FindMember(cur_cls->id, segs[si].name, /*include_inherited=*/false);
      if (nmem.kind == ClassMemberResult::Kind::kNestedClass) {
        next_cls = nmem.nested_class;
      }
    }
    if (next_cls == nullptr) {
      next_cls = index_.FindClass(cur_qual, ctx);
    }
    if (next_cls == nullptr) {
      chain_ok = false;
      break;
    }
    cur_cls = next_cls;
    auto prev_type_bindings = std::move(cls_ctx.type_param_bindings);
    cls_ctx = MakeClassScope(cur_cls->id);
    cls_ctx.type_param_bindings = std::move(prev_type_bindings);
    last_own_type_params.clear();

    if (cur_cls->decl != nullptr) {
      const auto& params = cur_cls->decl->params;
      std::vector<const syntax::ClassParamArg*> override_by_idx(params.size(), nullptr);
      for (size_t i = 0; i < segs[si].args.size(); ++i) {
        const syntax::ClassParamArg& arg = segs[si].args[i];
        if (!arg.param_name.empty()) {
          for (size_t j = 0; j < params.size(); ++j) {
            if (params[j].name == arg.param_name) {
              if (arg.type_val != nullptr || arg.expr_val != nullptr) {
                override_by_idx[j] = &arg;
              }
              break;
            }
          }
        } else if (i < params.size()) {
          override_by_idx[i] = &arg;
        }
      }
      // Phase 1: Evaluate explicit caller overrides in caller's `ctx` before activating
      // `val_guard` for `cur_cls` (supports self-nested `Box#(Box#(T)::elem_t)::elem_t`).
      std::vector<std::optional<ResolvedType>> explicit_types(params.size());
      std::vector<std::optional<int64_t>> explicit_vals(params.size());
      for (size_t j = 0; j < params.size(); ++j) {
        const syntax::ClassParamArg* arg = override_by_idx[j];
        if (arg == nullptr) {
          continue;
        }
        if (params[j].is_type_param) {
          if (arg->is_type && arg->type_val != nullptr) {
            explicit_types[j] = ResolveDataTypeImpl(*arg->type_val, ctx, depth + 1u).type;
          } else if (arg->expr_val != nullptr) {
            if (const auto* id = std::get_if<syntax::IdentExpr>(&arg->expr_val->node);
                id != nullptr) {
              explicit_types[j] = ResolveIdentTypeImpl(*id, ctx, depth + 1u);
            }
          }
        } else if (arg->expr_val != nullptr) {
          explicit_vals[j] = TryEvalConstInt(*arg->expr_val, ctx, depth + 1u);
        }
      }

      // Phase 2: Bind overrides, defaults, and localparams in `cur_cls`'s scope.
      const ScopedClassValParams val_guard(cur_cls->id, &val_bindings);
      for (size_t j = 0; j < params.size(); ++j) {
        const syntax::ParamDecl& p = params[j];
        if (p.is_type_param) {
          if (explicit_types[j].has_value()) {
            cls_ctx.type_param_bindings.insert_or_assign(p.name, *explicit_types[j]);
            last_own_type_params.insert_or_assign(p.name, *explicit_types[j]);
          } else if (p.has_default_type) {
            ResolvedType def_t = ResolveDataTypeImpl(p.type, cls_ctx, depth + 1u).type;
            cls_ctx.type_param_bindings.insert_or_assign(p.name, def_t);
            last_own_type_params.insert_or_assign(p.name, std::move(def_t));
          }
        } else {
          if (explicit_vals[j].has_value()) {
            val_bindings.insert_or_assign(p.name, *explicit_vals[j]);
          } else if (p.default_value != nullptr) {
            if (const auto dv = TryEvalConstInt(*p.default_value, cls_ctx, depth + 1u);
                dv.has_value()) {
              val_bindings.insert_or_assign(p.name, *dv);
            }
          }
        }
      }
      for (const syntax::ParamDecl& lp : cur_cls->decl->local_params) {
        if (lp.is_type_param) {
          ResolvedType lpt = ResolveDataTypeImpl(lp.type, cls_ctx, depth + 1u).type;
          cls_ctx.type_param_bindings.insert_or_assign(lp.name, lpt);
          last_own_type_params.insert_or_assign(lp.name, std::move(lpt));
        } else if (lp.default_value != nullptr) {
          if (const auto lv = TryEvalConstInt(*lp.default_value, cls_ctx, depth + 1u);
              lv.has_value()) {
            val_bindings.insert_or_assign(lp.name, *lv);
          }
        }
      }
      if (si + 1u < segs.size()) {
        for (const syntax::TypedefDecl& td : cur_cls->decl->typedefs) {
          FullTypeInfo tdi = ResolveDataTypeImpl(td.type, cls_ctx, depth + 1u);
          cls_ctx.type_param_bindings.insert_or_assign(td.name, std::move(tdi.type));
        }
      }
    }
  }

  if (chain_ok && cur_cls != nullptr) {
    const ScopedClassValParams val_guard(cur_cls->id, &val_bindings);
    if (const auto tpit = last_own_type_params.find(std::string(member_name));
        tpit != last_own_type_params.end()) {
      rt = tpit->second;
      if (net_kind != syntax::NetKind::kNone) {
        rt.net_kind = net_kind;
        rt.drive_strength = drive_strength;
        rt.charge_strength = charge_strength;
      }
      info.type_name = FormatResolvedType(rt);
      return info;
    }
    const ClassMemberResult mem =
        index_.FindMember(cur_cls->id, member_name, /*include_inherited=*/true);
    if (mem.kind == ClassMemberResult::Kind::kTypedef && mem.typedef_sym != nullptr &&
        mem.typedef_sym->decl != nullptr) {
      FullTypeInfo inner = ResolveDataTypeImpl(mem.typedef_sym->decl->type, cls_ctx, depth + 1u);
      for (const syntax::RangeDim& ud : mem.typedef_sym->decl->unpacked_dims) {
        inner.unpacked_dims.push_back(ResolveUnpackedDim(ud, cls_ctx));
      }
      if (net_kind != syntax::NetKind::kNone) {
        inner.type.net_kind = net_kind;
      }
      if (inner.type.type_name.empty() ||
          mem.typedef_sym->decl->type.kind == syntax::BaseTypeKind::kStructPacked ||
          mem.typedef_sym->decl->type.kind == syntax::BaseTypeKind::kUnionPacked ||
          mem.typedef_sym->decl->type.kind == syntax::BaseTypeKind::kUnionTagged ||
          mem.typedef_sym->decl->type.kind == syntax::BaseTypeKind::kEnum) {
        inner.type.type_name = mem.typedef_sym->name;
        inner.ast_type = &mem.typedef_sym->decl->type;
      }
      rt = std::move(inner.type);
      info.unpacked_dims = std::move(inner.unpacked_dims);
      info.class_sym = inner.class_sym;
      info.ast_type = inner.ast_type;
      info.type_name = FormatResolvedType(rt);
      return info;
    }
    if (mem.kind == ClassMemberResult::Kind::kNestedClass && mem.nested_class != nullptr) {
      rt.kind = syntax::BaseTypeKind::kNamed;
      rt.width = 64;
      rt.is_packed = false;
      rt.four_state = false;
      rt.type_name = EffectiveClassTypeName(*mem.nested_class, member_param_args);
      info.class_sym = mem.nested_class;
      info.type_name = FormatResolvedType(rt);
      return info;
    }
  }
  rt.width = 64;
  rt.is_packed = false;
  rt.four_state = false;
  rt.type_name = std::string(fallback_type_name);
  info.type_name = FormatResolvedType(rt);
  return info;
}

TypeResolver::FullTypeInfo TypeResolver::ResolveDataTypeImpl(const syntax::DataType& dt,
                                                             const ScopeContext& ctx,
                                                             uint32_t depth) const {
  FullTypeInfo info;
  info.ast_type = &dt;
  ResolvedType& rt = info.type;
  rt.kind = dt.kind;
  rt.net_kind = dt.net_kind;
  rt.drive_strength = dt.drive_strength;
  rt.charge_strength = dt.charge_strength;
  rt.is_signed = dt.is_signed;
  rt.type_name = dt.type_name;
  rt.modport_name = dt.modport_name;

  if (depth > kMaxResolveDepth) {
    info.type_name = FormatDataType(dt);
    return info;
  }

  if (dt.is_type_op && dt.type_op_expr != nullptr) {
    ExprTypeResult er = TypeOf(*dt.type_op_expr, ctx);
    if (er.is_valid) {
      info.type = std::move(er.type);
      if (dt.net_kind != syntax::NetKind::kNone) {
        info.type.net_kind = dt.net_kind;
      }
      info.unpacked_dims = std::move(er.unpacked_dims);
      info.type_name = std::move(er.type_name);
      info.class_sym = er.class_sym;
      info.ast_type = er.ast_type;
      return info;
    }
  }

  switch (dt.kind) {
    case syntax::BaseTypeKind::kLogic:
      rt.width = 1;
      rt.four_state = true;
      break;
    case syntax::BaseTypeKind::kBit:
      rt.width = 1;
      rt.four_state = false;
      break;
    case syntax::BaseTypeKind::kInt:
      rt = MakeSimpleType(syntax::BaseTypeKind::kInt, 32, !dt.explicit_unsigned, false);
      break;
    case syntax::BaseTypeKind::kInteger:
      rt = MakeSimpleType(syntax::BaseTypeKind::kInteger, 32, !dt.explicit_unsigned, true);
      break;
    case syntax::BaseTypeKind::kShortint:
      rt = MakeSimpleType(syntax::BaseTypeKind::kShortint, 16, !dt.explicit_unsigned, false);
      break;
    case syntax::BaseTypeKind::kLongint:
      rt = MakeSimpleType(syntax::BaseTypeKind::kLongint, 64, !dt.explicit_unsigned, false);
      break;
    case syntax::BaseTypeKind::kByte:
      rt = MakeSimpleType(syntax::BaseTypeKind::kByte, 8, !dt.explicit_unsigned, false);
      break;
    case syntax::BaseTypeKind::kTime:
      rt = MakeSimpleType(syntax::BaseTypeKind::kTime, 64, dt.is_signed, true);
      break;
    case syntax::BaseTypeKind::kReal:
      rt = MakeSimpleType(syntax::BaseTypeKind::kReal, dt.is_shortreal ? 32u : 64u, true, false,
                          dt.is_shortreal);
      rt.is_packed = false;
      break;
    case syntax::BaseTypeKind::kString:
    case syntax::BaseTypeKind::kEvent:
    case syntax::BaseTypeKind::kChandle:
    case syntax::BaseTypeKind::kVoid:
      rt.width = (dt.kind == syntax::BaseTypeKind::kVoid) ? 0u : 64u;
      rt.is_packed = false;
      rt.four_state = false;
      break;
    case syntax::BaseTypeKind::kVirtualInterface:
      rt.width = 64;
      rt.is_packed = false;
      rt.four_state = false;
      rt.type_name = dt.type_name + FormatClassParamArgs(dt.class_param_args);
      break;
    case syntax::BaseTypeKind::kEnum: {
      if (dt.enum_base != nullptr) {
        rt = ResolveDataTypeImpl(*dt.enum_base, ctx, depth + 1u).type;
        rt.kind = syntax::BaseTypeKind::kEnum;
      } else {
        rt = MakeSimpleType(syntax::BaseTypeKind::kEnum, 32, true, false);
      }
      int64_t next_val = 0;
      for (const syntax::EnumMemberDecl& em : dt.enum_members) {
        int64_t val = next_val;
        if (em.value != nullptr) {
          if (const auto ev = TryEvalConstInt(*em.value, ctx); ev.has_value()) {
            val = *ev;
          }
        }
        next_val = val + 1;
        rt.enum_members.emplace_back(em.name, Logic4::FromI64(rt.width, val, rt.is_signed));
      }
      break;
    }
    case syntax::BaseTypeKind::kStructPacked:
    case syntax::BaseTypeKind::kUnionPacked:
    case syntax::BaseTypeKind::kUnionTagged: {
      rt.is_packed = dt.is_packed;
      rt.is_union = (dt.kind != syntax::BaseTypeKind::kStructPacked);
      rt.is_tagged_union = (dt.kind == syntax::BaseTypeKind::kUnionTagged);
      std::vector<ResolvedType> ftypes;
      ftypes.reserve(dt.struct_fields.size());
      bool any_four = false;
      uint32_t total_bits = 0;
      uint32_t max_bits = 0;
      for (const syntax::StructFieldDecl& f : dt.struct_fields) {
        ResolvedType ft =
            f.type != nullptr ? ResolveDataTypeImpl(*f.type, ctx, depth + 1u).type : ResolvedType{};
        any_four = any_four || ft.four_state;
        total_bits += ft.width;
        if (ft.kind != syntax::BaseTypeKind::kVoid) {
          max_bits = std::max(max_bits, ft.width);
        }
        ftypes.push_back(std::move(ft));
      }
      uint32_t cursor = total_bits;
      for (size_t i = 0; i < dt.struct_fields.size(); ++i) {
        const ResolvedType& ft = ftypes[i];
        if (dt.kind == syntax::BaseTypeKind::kStructPacked) {
          cursor = (cursor >= ft.width) ? (cursor - ft.width) : 0u;
        }
        rt.struct_fields.push_back(ResolvedStructField{
            .name = dt.struct_fields[i].name,
            .lsb_offset = (dt.kind == syntax::BaseTypeKind::kStructPacked) ? cursor : 0u,
            .width = (ft.kind == syntax::BaseTypeKind::kVoid) ? 0u : ft.width,
            .is_signed = ft.is_signed,
            .is_packed = dt.is_packed && ft.is_packed,
            .four_state = ft.four_state,
            .is_real = (ft.kind == syntax::BaseTypeKind::kReal),
            .is_shortreal = ft.is_shortreal,
            .is_void = (ft.kind == syntax::BaseTypeKind::kVoid),
            .tag_index =
                (dt.kind == syntax::BaseTypeKind::kUnionTagged) ? static_cast<uint32_t>(i) : 0u,
            .packed_elem_width = ft.packed_elem_width,
            .packed_elem_signed_mask = ft.packed_elem_signed_mask,
            .packed_dims = ft.packed_dims,
            .sub_fields = ft.struct_fields});
      }
      if (dt.kind == syntax::BaseTypeKind::kUnionTagged) {
        rt.tag_width = std::max<uint32_t>(1u, Clog2U64(dt.struct_fields.size()));
        rt.tag_lsb = max_bits;
        rt.width = std::max<uint32_t>(1u, rt.tag_width + max_bits);
      } else {
        rt.width = std::max<uint32_t>(1u, rt.is_union ? max_bits : total_bits);
      }
      rt.msb = static_cast<int32_t>(rt.width - 1u);
      rt.four_state = any_four;
      break;
    }
    case syntax::BaseTypeKind::kNamed: {
      if (!dt.scope_segments.empty()) {
        FullTypeInfo scoped = ResolveClassScopedChainImpl(
            dt.package_name, dt.scope_segments, dt.type_name, dt.class_param_args, dt.net_kind,
            dt.drive_strength, dt.charge_strength, FormatDataType(dt), ctx, depth);
        rt = std::move(scoped.type);
        info.unpacked_dims = std::move(scoped.unpacked_dims);
        info.class_sym = scoped.class_sym;
        info.ast_type = scoped.ast_type;
        break;
      }

      if (dt.package_name.empty() && dt.class_param_args.empty()) {
        if (const auto tpit = ctx.type_param_bindings.find(dt.type_name);
            tpit != ctx.type_param_bindings.end()) {
          rt = tpit->second;
          if (dt.net_kind != syntax::NetKind::kNone) {
            rt.net_kind = dt.net_kind;
            rt.drive_strength = dt.drive_strength;
            rt.charge_strength = dt.charge_strength;
          }
          info.type_name = FormatResolvedType(rt);
          return info;
        }
      }

      const ScopedSymbolResult sym = !dt.package_name.empty()
                                         ? index_.LookupScopedSymbol(dt.package_name, dt.type_name)
                                         : index_.LookupVisibleSymbol(dt.type_name, ctx);

      if (sym.kind == ScopedSymbolResult::Kind::kTypedef && sym.typedef_sym != nullptr &&
          sym.typedef_sym->decl != nullptr) {
        ScopeContext td_ctx =
            MakeOwnerScope(sym.typedef_sym->owner_kind, sym.typedef_sym->owner_id);
        if (sym.typedef_sym->owner_kind == ScopeKind::kClass &&
            sym.typedef_sym->owner_id == ctx.class_id) {
          td_ctx.type_param_bindings = ctx.type_param_bindings;
        }
        FullTypeInfo inner = ResolveDataTypeImpl(sym.typedef_sym->decl->type, td_ctx, depth + 1u);
        for (const syntax::RangeDim& ud : sym.typedef_sym->decl->unpacked_dims) {
          inner.unpacked_dims.push_back(ResolveUnpackedDim(ud, td_ctx));
        }
        if (dt.net_kind != syntax::NetKind::kNone) {
          inner.type.net_kind = dt.net_kind;
        }
        if (inner.type.type_name.empty() ||
            sym.typedef_sym->decl->type.kind == syntax::BaseTypeKind::kStructPacked ||
            sym.typedef_sym->decl->type.kind == syntax::BaseTypeKind::kUnionPacked ||
            sym.typedef_sym->decl->type.kind == syntax::BaseTypeKind::kUnionTagged ||
            sym.typedef_sym->decl->type.kind == syntax::BaseTypeKind::kEnum) {
          inner.type.type_name = sym.typedef_sym->name;
          inner.ast_type = &sym.typedef_sym->decl->type;
        }
        rt = std::move(inner.type);
        info.unpacked_dims = std::move(inner.unpacked_dims);
        info.class_sym = inner.class_sym;
        info.ast_type = inner.ast_type;
      } else if (sym.kind == ScopedSymbolResult::Kind::kParam && sym.param_sym != nullptr &&
                 sym.param_sym->is_type_param && sym.param_sym->decl != nullptr) {
        const ScopeContext oc = MakeOwnerScope(sym.param_sym->owner_kind, sym.param_sym->owner_id);
        FullTypeInfo inner = ResolveDataTypeImpl(sym.param_sym->decl->type, oc, depth + 1u);
        rt = std::move(inner.type);
        info.class_sym = inner.class_sym;
        info.ast_type = inner.ast_type;
      } else if (sym.kind == ScopedSymbolResult::Kind::kClass && sym.class_sym != nullptr) {
        rt.kind = syntax::BaseTypeKind::kNamed;
        rt.width = 64;
        rt.is_packed = false;
        rt.four_state = false;
        rt.type_name = EffectiveClassTypeName(*sym.class_sym, dt.class_param_args);
        info.class_sym = sym.class_sym;
      } else {
        rt.width = 64;
        rt.is_packed = false;
        rt.four_state = false;
        rt.type_name = FormatDataType(dt);
      }
      break;
    }
  }

  if (!dt.packed_dims.empty()) {
    const uint32_t base_w =
        (dt.kind == syntax::BaseTypeKind::kLogic || dt.kind == syntax::BaseTypeKind::kBit)
            ? 1u
            : rt.width;
    uint32_t packed_mult = base_w;
    int32_t first_msb = 0;
    int32_t first_lsb = 0;
    uint32_t first_span = 1;
    std::vector<std::pair<int32_t, int32_t>> new_packed_dims;
    new_packed_dims.reserve(dt.packed_dims.size() + rt.packed_dims.size());
    for (size_t i = 0; i < dt.packed_dims.size(); ++i) {
      const syntax::RangeDim& d = dt.packed_dims[i];
      std::optional<int64_t> hi;
      std::optional<int64_t> lo;
      if (d.kind == syntax::RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
        hi = TryEvalConstInt(*d.msb, ctx);
        lo = TryEvalConstInt(*d.lsb, ctx);
      } else if (d.kind == syntax::RangeDim::Kind::kSize && d.msb != nullptr) {
        if (const auto sz = TryEvalConstInt(*d.msb, ctx); sz.has_value() && *sz > 0) {
          hi = *sz - 1;
          lo = 0;
        }
      }
      if (hi.has_value() && lo.has_value()) {
        const uint32_t span = sv::base::ClampedRangeSpan(*hi, *lo);
        packed_mult *= span;
        new_packed_dims.emplace_back(static_cast<int32_t>(*hi), static_cast<int32_t>(*lo));
        if (i == 0u) {
          first_msb = static_cast<int32_t>(*hi);
          first_lsb = static_cast<int32_t>(*lo);
          first_span = span;
        }
      }
    }
    if (!new_packed_dims.empty()) {
      const size_t added_dims = new_packed_dims.size();
      for (const auto& existing : rt.packed_dims) {
        new_packed_dims.push_back(existing);
      }
      rt.packed_dims = std::move(new_packed_dims);
      rt.width = packed_mult;
      if (dt.packed_dims.size() > 1u || base_w > 1u) {
        rt.packed_elem_width = packed_mult / std::max<uint32_t>(1u, first_span);
      }
      rt.msb = first_msb;
      rt.lsb = first_lsb;
      if (dt.kind == syntax::BaseTypeKind::kLogic || dt.kind == syntax::BaseTypeKind::kBit) {
        rt.packed_elem_signed_mask = 0;
      } else {
        const bool elem_was_signed = rt.is_signed;
        uint64_t next_mask = (added_dims < 64u) ? (rt.packed_elem_signed_mask << added_dims) : 0u;
        if (elem_was_signed && added_dims <= 64u) {
          next_mask |= (uint64_t{1} << (added_dims - 1u));
        }
        rt.packed_elem_signed_mask = next_mask;
        rt.is_signed = (dt.kind == syntax::BaseTypeKind::kNamed) ? dt.is_signed : false;
      }
      if (rt.kind == syntax::BaseTypeKind::kEnum) {
        rt.kind = rt.four_state ? syntax::BaseTypeKind::kLogic : syntax::BaseTypeKind::kBit;
        rt.enum_members.clear();
      }
    }
  }

  info.type_name = FormatResolvedType(rt);
  return info;
}

TypeResolver::FullTypeInfo TypeResolver::ResolveVarLikeType(
    const syntax::DataType& dt, std::span<const syntax::RangeDim> unpacked_dims,
    const ScopeContext& ctx) const {
  FullTypeInfo info = ResolveDataTypeImpl(dt, ctx, 0u);
  for (const syntax::RangeDim& ud : unpacked_dims) {
    info.unpacked_dims.push_back(ResolveUnpackedDim(ud, ctx));
  }
  return info;
}

ExprTypeResult TypeResolver::ScopedResultToExpr(const ScopedSymbolResult& sym,
                                                const ScopeContext& lookup_ctx,
                                                const ScopeContext& type_arg_ctx) const {
  if (!sym) {
    return {};
  }
  auto finish_fti = [](FullTypeInfo fti, bool lvalue) -> ExprTypeResult {
    ExprTypeResult out;
    out.type = std::move(fti.type);
    out.unpacked_dims = std::move(fti.unpacked_dims);
    out.type_name = std::move(fti.type_name);
    out.class_sym = fti.class_sym;
    out.ast_type = fti.ast_type;
    out.is_valid = true;
    out.is_lvalue = lvalue;
    return out;
  };

  if (sym.kind == ScopedSymbolResult::Kind::kVar && sym.var_sym != nullptr) {
    ScopeContext oc = MakeOwnerScope(sym.var_sym->owner_kind, sym.var_sym->owner_id);
    for (const auto& [k, v] : type_arg_ctx.type_param_bindings) {
      oc.type_param_bindings.insert_or_assign(k, v);
    }
    if (sym.var_sym->decl != nullptr) {
      return finish_fti(
          ResolveVarLikeType(sym.var_sym->decl->type, sym.var_sym->decl->unpacked_dims, oc), true);
    }
    if (sym.var_sym->port_decl != nullptr) {
      return finish_fti(ResolveVarLikeType(sym.var_sym->port_decl->type,
                                           sym.var_sym->port_decl->unpacked_dims, oc),
                        true);
    }
  }
  if (sym.kind == ScopedSymbolResult::Kind::kParam && sym.param_sym != nullptr &&
      sym.param_sym->decl != nullptr) {
    const ScopeContext oc = MakeOwnerScope(sym.param_sym->owner_kind, sym.param_sym->owner_id);
    ResolvedType rt = ResolveDataType(sym.param_sym->decl->type, oc);
    if (sym.param_sym->decl->type.kind == syntax::BaseTypeKind::kLogic &&
        sym.param_sym->decl->type.packed_dims.empty() &&
        sym.param_sym->decl->default_value != nullptr) {
      if (const ExprTypeResult dv = TypeOf(*sym.param_sym->decl->default_value, oc); dv.is_valid) {
        rt = dv.type;
      }
    }
    return MakeExprResult(std::move(rt));
  }
  if (sym.kind == ScopedSymbolResult::Kind::kEnumConst && sym.enum_const != nullptr) {
    if (sym.enum_const->typedef_id != kInvalidSymbolId) {
      if (const TypedefSymbol* td = index_.GetTypedef(sym.enum_const->typedef_id);
          td != nullptr && td->decl != nullptr) {
        ResolvedType rt = ResolveDataType(td->decl->type, lookup_ctx);
        rt.type_name = td->name;
        return MakeExprResult(std::move(rt), td->name);
      }
    }
    return MakeExprResult(MakeSimpleType(syntax::BaseTypeKind::kInt, 32, true, false));
  }
  if (sym.kind == ScopedSymbolResult::Kind::kSubprogram && sym.subprogram_sym != nullptr &&
      sym.subprogram_sym->decl != nullptr) {
    ScopeContext oc = MakeOwnerScope(sym.subprogram_sym->owner_kind, sym.subprogram_sym->owner_id);
    for (const auto& [k, v] : type_arg_ctx.type_param_bindings) {
      oc.type_param_bindings.insert_or_assign(k, v);
    }
    ExprTypeResult out =
        finish_fti(ResolveDataTypeImpl(sym.subprogram_sym->decl->return_type, oc, 0u), false);
    out.subprogram_sym = sym.subprogram_sym;
    return out;
  }
  if (sym.kind == ScopedSymbolResult::Kind::kClass && sym.class_sym != nullptr) {
    ExprTypeResult out = MakeClassExprResult(*sym.class_sym);
    out.is_type_ref = true;
    return out;
  }
  return {};
}

ExprTypeResult TypeResolver::ResolveStructField(const ResolvedStructField& sf,
                                                const syntax::DataType* ast_struct_dt,
                                                std::string_view member,
                                                const ScopeContext& ctx) const {
  if (ast_struct_dt != nullptr) {
    for (const syntax::StructFieldDecl& decl_f : ast_struct_dt->struct_fields) {
      if (decl_f.name == member && decl_f.type != nullptr) {
        FullTypeInfo fti = ResolveVarLikeType(*decl_f.type, decl_f.unpacked_dims, ctx);
        ExprTypeResult out;
        out.type = std::move(fti.type);
        out.unpacked_dims = std::move(fti.unpacked_dims);
        out.type_name = std::move(fti.type_name);
        out.class_sym = fti.class_sym;
        out.ast_type = fti.ast_type;
        out.is_valid = true;
        out.is_lvalue = true;
        return out;
      }
    }
  }
  ExprTypeResult out = MakeExprResult(StructFieldToResolvedType(sf));
  out.is_lvalue = true;
  return out;
}

}  // namespace sv::sema
