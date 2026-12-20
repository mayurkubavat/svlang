/// @file
/// @brief Subprogram and method call binding, overload resolution, and argument type matching.
///
/// Invariant: resolves virtual override chains and package/class scope qualifiers against
/// `DesignIndex`.

#include <utility>
#include <variant>

#include "sv/sema/type_format.hpp"
#include "sv/sema/type_resolver.hpp"

namespace sv::sema {

namespace {

ResolvedType MakeSimpleCallRetType(syntax::BaseTypeKind kind, uint32_t width, bool is_signed,
                                   bool four_state, bool is_shortreal = false) {
  ResolvedType rt;
  rt.kind = kind;
  rt.width = width;
  rt.msb = width > 0u ? static_cast<int32_t>(width - 1u) : 0;
  rt.lsb = 0;
  rt.is_signed = is_signed;
  rt.is_packed = (kind != syntax::BaseTypeKind::kReal && kind != syntax::BaseTypeKind::kString &&
                  kind != syntax::BaseTypeKind::kVoid);
  rt.four_state = four_state;
  rt.is_shortreal = is_shortreal;
  return rt;
}

}  // namespace

CallBinding TypeResolver::BindBuiltinMethod(const ExprTypeResult& base_res,
                                            std::string_view method_name) const {
  CallBinding cb;
  cb.is_builtin_method = true;
  cb.formatted_callee = base_res.type_name + "." + std::string(method_name);

  if (!base_res.unpacked_dims.empty()) {
    auto elem_type = [&]() -> ExprTypeResult {
      ExprTypeResult elem = base_res;
      elem.unpacked_dims.erase(elem.unpacked_dims.begin());
      return elem;
    };
    if (method_name == "size" || method_name == "num" || method_name == "exists" ||
        method_name == "first" || method_name == "last" || method_name == "next" ||
        method_name == "prev") {
      cb.is_bound = true;
      cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kInt, 32, true, false);
      cb.return_type_name = "int";
      return cb;
    }
    if (method_name == "push_back" || method_name == "push_front" || method_name == "insert" ||
        method_name == "delete" || method_name == "sort" || method_name == "rsort" ||
        method_name == "reverse" || method_name == "shuffle") {
      cb.is_bound = true;
      cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kVoid, 0, false, false);
      cb.return_type_name = "void";
      return cb;
    }
    if (method_name == "pop_front" || method_name == "pop_back" || method_name == "sum" ||
        method_name == "product" || method_name == "and" || method_name == "or" ||
        method_name == "xor") {
      const ExprTypeResult elem = elem_type();
      cb.is_bound = true;
      cb.return_type = elem.type;
      cb.return_type_name = elem.type_name;
      return cb;
    }
    if (method_name == "find" || method_name == "find_first" || method_name == "find_last" ||
        method_name == "find_index" || method_name == "find_first_index" ||
        method_name == "find_last_index" || method_name == "unique" ||
        method_name == "unique_index" || method_name == "min" || method_name == "max" ||
        method_name == "map") {
      cb.is_bound = true;
      if (method_name == "find_index" || method_name == "find_first_index" ||
          method_name == "find_last_index" || method_name == "unique_index") {
        cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kInt, 32, true, false);
        cb.return_type_name = "int";
      } else {
        const ExprTypeResult elem = elem_type();
        cb.return_type = elem.type;
        cb.return_type_name = elem.type_name;
      }
      return cb;
    }
    return {};
  }

  if (base_res.type.kind == syntax::BaseTypeKind::kString) {
    if (method_name == "len" || method_name == "compare" || method_name == "icompare" ||
        method_name == "atoi" || method_name == "atohex" || method_name == "atooct" ||
        method_name == "atobin") {
      cb.is_bound = true;
      cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kInt, 32, true, false);
      cb.return_type_name = "int";
      return cb;
    }
    if (method_name == "getc") {
      cb.is_bound = true;
      cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kByte, 8, true, false);
      cb.return_type_name = "byte";
      return cb;
    }
    if (method_name == "atoreal") {
      cb.is_bound = true;
      cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kReal, 64, true, false);
      cb.return_type_name = "real";
      return cb;
    }
    if (method_name == "toupper" || method_name == "tolower" || method_name == "substr") {
      cb.is_bound = true;
      cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kString, 64, false, false);
      cb.return_type_name = "string";
      return cb;
    }
    if (method_name == "putc" || method_name == "itoa" || method_name == "hextoa" ||
        method_name == "octtoa" || method_name == "bintoa" || method_name == "realtoa") {
      cb.is_bound = true;
      cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kVoid, 0, false, false);
      cb.return_type_name = "void";
      return cb;
    }
  }

  if (base_res.type.kind == syntax::BaseTypeKind::kEnum) {
    if (method_name == "first" || method_name == "last" || method_name == "next" ||
        method_name == "prev") {
      cb.is_bound = true;
      cb.return_type = base_res.type;
      cb.return_type_name = base_res.type_name;
      return cb;
    }
    if (method_name == "num") {
      cb.is_bound = true;
      cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kInt, 32, true, false);
      cb.return_type_name = "int";
      return cb;
    }
    if (method_name == "name") {
      cb.is_bound = true;
      cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kString, 64, false, false);
      cb.return_type_name = "string";
      return cb;
    }
  }

  if (base_res.class_sym != nullptr) {
    if (method_name == "randomize" || method_name == "rand_mode" ||
        method_name == "constraint_mode") {
      cb.is_bound = true;
      cb.receiver_class = base_res.class_sym;
      cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kInt, 32, true, false);
      cb.return_type_name = "int";
      return cb;
    }
    if (method_name == "srandom" || method_name == "set_randstate") {
      cb.is_bound = true;
      cb.receiver_class = base_res.class_sym;
      cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kVoid, 0, false, false);
      cb.return_type_name = "void";
      return cb;
    }
    if (method_name == "get_randstate") {
      cb.is_bound = true;
      cb.receiver_class = base_res.class_sym;
      cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kString, 64, false, false);
      cb.return_type_name = "string";
      return cb;
    }
  }

  if (method_name == "index") {
    // IEEE 1800-2023 §7.12.4 array iterator `.index` / `.index(dim)` inside `with (...)`.
    cb.is_bound = true;
    cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kInt, 32, true, false);
    cb.return_type_name = "int";
    return cb;
  }

  return {};
}

CallBinding TypeResolver::BindSystemCall(std::string_view sys_name) const {
  CallBinding cb;
  cb.is_system_task = true;
  cb.is_bound = true;
  cb.formatted_callee = std::string(sys_name);

  if (sys_name == "$clog2" || sys_name == "$bits" || sys_name == "$size" || sys_name == "$left" ||
      sys_name == "$right" || sys_name == "$low" || sys_name == "$high" ||
      sys_name == "$dimensions" || sys_name == "$unpacked_dimensions" || sys_name == "$countones" ||
      sys_name == "$countbits" || sys_name == "$onehot" || sys_name == "$onehot0" ||
      sys_name == "$isunknown" || sys_name == "$cast" || sys_name == "$urandom" ||
      sys_name == "$urandom_range" || sys_name == "$random" || sys_name == "$signed" ||
      sys_name == "$unsigned" || sys_name == "$rtoi" || sys_name == "$realtobits" ||
      sys_name == "$shortrealtobits") {
    cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kInt, 32, true, false);
    cb.return_type_name = "int";
  } else if (sys_name == "$realtime" || sys_name == "$itor" || sys_name == "$bitstoreal" ||
             sys_name == "$bitstoshortreal") {
    const bool is_sr = (sys_name == "$bitstoshortreal");
    cb.return_type =
        MakeSimpleCallRetType(syntax::BaseTypeKind::kReal, is_sr ? 32u : 64u, true, false, is_sr);
    cb.return_type_name = is_sr ? "shortreal" : "real";
  } else if (sys_name == "$time" || sys_name == "$stime") {
    cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kTime, 64, false, true);
    cb.return_type_name = "time";
  } else if (sys_name == "$sformatf" || sys_name == "$psprintf" || sys_name == "$typename") {
    cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kString, 64, false, false);
    cb.return_type_name = "string";
  } else if (sys_name == "$inferred_clock" || sys_name == "$inferred_disable") {
    cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kLogic, 1, false, true);
    cb.return_type_name = "logic";
  } else {
    cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kVoid, 0, false, false);
    cb.return_type_name = "void";
  }
  return cb;
}

CallBinding TypeResolver::BindResolvedSubprogram(const SubprogramSymbol& sub,
                                                 const ClassSymbol* recv_cls,
                                                 std::string formatted_callee,
                                                 const ScopeContext& call_ctx,
                                                 const ScopeContext& owner_ctx) const {
  CallBinding cb;
  cb.callee = &sub;
  cb.receiver_class = recv_cls;
  cb.formatted_callee = std::move(formatted_callee);
  cb.is_bound = true;
  cb.is_virtual = sub.IsVirtual();
  cb.is_static = sub.is_static;
  if (sub.owner_kind == ScopeKind::kClass) {
    cb.overrides_base = index_.FindMethodOverrideBase(sub.owner_id, sub.name);
  }
  if (sub.decl != nullptr) {
    if (sub.is_task) {
      cb.return_type = MakeSimpleCallRetType(syntax::BaseTypeKind::kVoid, 0, false, false);
      cb.return_type_name = "void";
    } else {
      FullTypeInfo rti = ResolveDataTypeImpl(sub.decl->return_type, owner_ctx, 0u);
      cb.return_type = std::move(rti.type);
      cb.return_type_name = std::move(rti.type_name);
    }
  }
  (void)call_ctx;
  return cb;
}

CallBinding TypeResolver::BindCall(const syntax::CallExpr& call, const ScopeContext& ctx) const {
  if (call.callee == nullptr) {
    return {};
  }

  if (const auto* id = std::get_if<syntax::IdentExpr>(&call.callee->node); id != nullptr) {
    if (!id->name.empty() && id->name[0] == '$') {
      return BindSystemCall(id->name);
    }

    if (!id->scope_chain.empty() || !id->package_scope.empty()) {
      const std::string formatted = !id->scope_chain.empty()
                                        ? FormatScopeChain(id->scope_chain, id->name)
                                        : (id->package_scope + "::" + id->name);
      const ExprTypeResult res = ResolveScopedIdent(*id, ctx);
      if (res.subprogram_sym != nullptr) {
        ScopeContext oc =
            MakeOwnerScope(res.subprogram_sym->owner_kind, res.subprogram_sym->owner_id);
        const ClassSymbol* recv = (res.subprogram_sym->owner_kind == ScopeKind::kClass)
                                      ? index_.GetClass(res.subprogram_sym->owner_id)
                                      : nullptr;
        if (!id->scope_chain.empty() && recv != nullptr) {
          for (const syntax::ScopeSegment& seg : id->scope_chain) {
            if (seg.name == recv->name && !seg.param_args.empty()) {
              oc.type_param_bindings = BindClassTypeArgs(*recv, seg.param_args, ctx);
            }
          }
        }
        return BindResolvedSubprogram(*res.subprogram_sym, recv, formatted, ctx, oc);
      }

      if (id->scope_chain.size() >= 2u && id->scope_chain.back().name == "type_id" &&
          (id->name == "get" || id->name == "create")) {
        if (const ClassSymbol* target_cls = index_.FindClass(id->scope_chain.front().name, ctx);
            target_cls != nullptr) {
          CallBinding uvm_cb;
          uvm_cb.receiver_class = target_cls;
          uvm_cb.formatted_callee = formatted;
          uvm_cb.is_bound = true;
          uvm_cb.is_static = true;
          uvm_cb.return_type.kind = syntax::BaseTypeKind::kNamed;
          uvm_cb.return_type.width = 64;
          uvm_cb.return_type.is_packed = false;
          uvm_cb.return_type.four_state = false;
          uvm_cb.return_type.type_name =
              (id->name == "create") ? target_cls->name : "uvm_object_wrapper";
          uvm_cb.return_type_name = uvm_cb.return_type.type_name;
          return uvm_cb;
        }
      }

      CallBinding unres;
      unres.formatted_callee = formatted;
      return unres;
    }

    const ScopedSymbolResult sym = index_.LookupVisibleSymbol(id->name, ctx);
    if (sym.kind == ScopedSymbolResult::Kind::kSubprogram && sym.subprogram_sym != nullptr) {
      const ScopeContext oc =
          MakeOwnerScope(sym.subprogram_sym->owner_kind, sym.subprogram_sym->owner_id);
      const ClassSymbol* recv = (sym.subprogram_sym->owner_kind == ScopeKind::kClass)
                                    ? index_.GetClass(sym.subprogram_sym->owner_id)
                                    : nullptr;
      CallBinding cb = BindResolvedSubprogram(*sym.subprogram_sym, recv,
                                              sym.subprogram_sym->qualified_name, ctx, oc);
      // IEEE 1800-2023 §11.12 untyped `let` substitution: type-check body with actual arg types.
      if (sym.subprogram_sym->decl != nullptr && sym.subprogram_sym->decl->is_let &&
          !sym.subprogram_sym->decl->body.empty() && sym.subprogram_sym->decl->body[0] != nullptr) {
        if (const auto* ret_st =
                std::get_if<syntax::ReturnStmt>(&sym.subprogram_sym->decl->body[0]->node);
            ret_st != nullptr && ret_st->value != nullptr) {
          ScopeContext let_ctx = oc;
          std::vector<syntax::VarDecl> subst_vars;
          subst_vars.reserve(sym.subprogram_sym->decl->args.size());
          for (size_t i = 0; i < sym.subprogram_sym->decl->args.size(); ++i) {
            syntax::VarDecl sv;
            sv.name = sym.subprogram_sym->decl->args[i].name;
            const syntax::Expr* actual =
                (i < call.args.size() && call.args[i] != nullptr)
                    ? call.args[i].get()
                    : sym.subprogram_sym->decl->args[i].default_value.get();
            if (actual != nullptr) {
              const ExprTypeResult ar = TypeOf(*actual, ctx);
              if (ar.is_valid) {
                sv.type.kind = ar.type.kind;
                sv.type.is_signed = ar.type.is_signed;
                sv.type.explicit_unsigned = !ar.type.is_signed;
                sv.type.type_name = ar.type.type_name;
                if (ar.type.width > 1u && (sv.type.kind == syntax::BaseTypeKind::kLogic ||
                                           sv.type.kind == syntax::BaseTypeKind::kBit)) {
                  syntax::RangeDim rd;
                  rd.kind = syntax::RangeDim::Kind::kRange;
                  rd.msb = std::make_unique<syntax::Expr>(syntax::Expr{
                      .node = syntax::IntLiteralExpr{.raw = std::to_string(ar.type.width - 1u)}});
                  rd.lsb = std::make_unique<syntax::Expr>(
                      syntax::Expr{.node = syntax::IntLiteralExpr{.raw = "0"}});
                  sv.type.packed_dims.push_back(std::move(rd));
                }
              }
            }
            subst_vars.push_back(std::move(sv));
          }
          for (const syntax::VarDecl& sv : subst_vars) {
            let_ctx.local_vars.insert_or_assign(sv.name, &sv);
          }
          if (const ExprTypeResult body_res = TypeOf(*ret_st->value, let_ctx); body_res.is_valid) {
            cb.return_type = body_res.type;
            cb.return_type_name = body_res.type_name;
          }
        }
      }
      return cb;
    }
    CallBinding unres;
    unres.formatted_callee = id->name;
    return unres;
  }

  if (const auto* me = std::get_if<syntax::MemberExpr>(&call.callee->node);
      me != nullptr && me->base != nullptr) {
    const ExprTypeResult base_res = TypeOf(*me->base, ctx);
    if (base_res.class_sym != nullptr && base_res.unpacked_dims.empty()) {
      const ClassMemberResult mr =
          index_.FindMember(base_res.class_sym->id, me->member, /*include_inherited=*/true);
      if (mr.kind == ClassMemberResult::Kind::kMethod && mr.method != nullptr) {
        ScopeContext oc = MakeClassScope(mr.owner_class_id);
        if (base_res.ast_type != nullptr && !base_res.ast_type->class_param_args.empty()) {
          oc.type_param_bindings =
              BindClassTypeArgs(*base_res.class_sym, base_res.ast_type->class_param_args, ctx);
        }
        return BindResolvedSubprogram(*mr.method, base_res.class_sym,
                                      base_res.class_sym->name + "::" + me->member, ctx, oc);
      }
    }

    const bool is_with_transform =
        (me->member == "map" || me->member == "sum" || me->member == "product" ||
         me->member == "and" || me->member == "or" || me->member == "xor");
    const bool is_with_locator_or_order =
        (me->member == "find" || me->member == "find_index" || me->member == "find_first" ||
         me->member == "find_last" || me->member == "find_first_index" ||
         me->member == "find_last_index" || me->member == "unique" ||
         me->member == "unique_index" || me->member == "min" || me->member == "max" ||
         me->member == "sort" || me->member == "rsort" || me->member == "shuffle");
    if (!base_res.unpacked_dims.empty() && (is_with_transform || is_with_locator_or_order) &&
        call.has_array_with && call.array_with_expr != nullptr) {
      syntax::VarDecl iter_var;
      iter_var.name = call.array_with_iter.empty() ? "item" : call.array_with_iter.Str();
      iter_var.type.kind = base_res.type.kind;
      iter_var.type.is_signed = base_res.type.is_signed;
      iter_var.type.explicit_unsigned = !base_res.type.is_signed;
      iter_var.type.is_shortreal = base_res.type.is_shortreal;
      iter_var.type.type_name = base_res.type.type_name;
      if (base_res.ast_type != nullptr) {
        iter_var.type.package_name = base_res.ast_type->package_name;
        iter_var.type.kind = base_res.ast_type->kind;
        iter_var.type.type_name = base_res.ast_type->type_name;
      }
      if (base_res.type.width > 1u && (iter_var.type.kind == syntax::BaseTypeKind::kLogic ||
                                       iter_var.type.kind == syntax::BaseTypeKind::kBit)) {
        syntax::RangeDim rd;
        rd.kind = syntax::RangeDim::Kind::kRange;
        rd.msb = std::make_unique<syntax::Expr>(syntax::Expr{
            .node = syntax::IntLiteralExpr{.raw = std::to_string(base_res.type.width - 1u)}});
        rd.lsb = std::make_unique<syntax::Expr>(
            syntax::Expr{.node = syntax::IntLiteralExpr{.raw = "0"}});
        iter_var.type.packed_dims.push_back(std::move(rd));
      }
      ScopeContext with_ctx = ctx;
      with_ctx.local_vars.insert_or_assign(iter_var.name, &iter_var);
      const ExprTypeResult mapped = TypeOf(*call.array_with_expr, with_ctx);
      if (is_with_transform) {
        CallBinding cb;
        cb.is_bound = true;
        cb.is_builtin_method = true;
        cb.formatted_callee = base_res.type_name + "." + me->member;
        if (mapped.is_valid) {
          cb.return_type = mapped.type;
          cb.return_type_name = mapped.type_name;
        } else {
          cb.return_type = base_res.type;
          cb.return_type_name = base_res.type_name;
        }
        return cb;
      }
      if (CallBinding bi = BindBuiltinMethod(base_res, me->member); bi.is_bound) {
        bi.formatted_callee = base_res.type_name + "." + me->member;
        return bi;
      }
    }

    if (const CallBinding bi = BindBuiltinMethod(base_res, me->member); bi.is_bound) {
      return bi;
    }

    const ExprTypeResult mem_res = ResolveMemberAccess(base_res, me->member, ctx);
    if (mem_res.subprogram_sym != nullptr) {
      const ScopeContext oc =
          MakeOwnerScope(mem_res.subprogram_sym->owner_kind, mem_res.subprogram_sym->owner_id);
      return BindResolvedSubprogram(*mem_res.subprogram_sym, base_res.class_sym,
                                    mem_res.subprogram_sym->qualified_name, ctx, oc);
    }

    CallBinding unres;
    unres.formatted_callee =
        base_res.type_name.empty() ? me->member : (base_res.type_name + "." + me->member);
    return unres;
  }

  return {};
}

}  // namespace sv::sema
