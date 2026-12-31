/// @file
/// @brief Elaboration-time constant expression evaluator, `$bits`/`$clog2` system functions, and
/// type inference.
///
/// Invariant: uses `CheckedRangeSpan` for all range dimensions and `InferExprResolvedTypeElab` for
/// `$bits(expr)`.

#include "elab_eval.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/format.hpp"
#include "sv/base/range_span.hpp"
#include "sv/sema/type_format.hpp"

namespace sv::sema::detail {

using namespace sv::syntax;
using sv::syntax::NetKind;

namespace {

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

std::vector<std::string> SuggestConstIdent(std::string_view needle, const ElabScopeEnv& env) {
  std::vector<std::string_view> cands;
  for (const ElabScopeEnv* cur = &env; cur != nullptr; cur = cur->parent) {
    for (const auto& [k, _] : cur->params) {
      cands.push_back(k);
    }
    if (const auto* r = cur->RareOrNull(); r != nullptr) {
      for (const auto& [k, _] : r->enums) {
        cands.push_back(k);
      }
      for (const auto& [k, _] : r->aggregate_params) {
        cands.push_back(k);
      }
    }
  }
  return DidYouMean(needle, cands);
}

Logic4 ExtractPackedBitsSigned(const Logic4& src, int64_t lsb_offset, uint32_t width,
                               bool is_signed, bool oob) {
  const uint32_t w = std::max<uint32_t>(1u, width);
  if (oob) {
    return Logic4::AllX(w, is_signed);
  }
  Logic4 out(w, is_signed);
  for (uint32_t b = 0; b < w; ++b) {
    const int64_t idx = lsb_offset + static_cast<int64_t>(b);
    out.SetBit(b, (idx < 0 || std::cmp_greater_equal(idx, src.Width()))
                      ? Bit4::kX
                      : src.Bit(static_cast<uint32_t>(idx)));
  }
  return out;
}

ResolvedType StructFieldAsResolvedType(const ResolvedStructField& sf) {
  ResolvedType rt;
  if (sf.is_real) {
    rt.kind = BaseTypeKind::kReal;
    rt.is_shortreal = sf.is_shortreal;
  } else if (sf.is_string) {
    rt.kind = BaseTypeKind::kString;
  } else if (sf.is_void) {
    rt.kind = BaseTypeKind::kVoid;
  } else if (!sf.sub_fields.empty()) {
    rt.kind = sf.is_union ? BaseTypeKind::kUnionPacked : BaseTypeKind::kStructPacked;
  } else {
    rt.kind = sf.four_state ? BaseTypeKind::kLogic : BaseTypeKind::kBit;
  }
  rt.width = sf.width;
  rt.msb = !sf.packed_dims.empty() ? sf.packed_dims.front().first
                                   : (sf.width > 0u ? static_cast<int32_t>(sf.width - 1u) : 0);
  rt.lsb = !sf.packed_dims.empty() ? sf.packed_dims.front().second : 0;
  rt.is_signed = sf.is_signed;
  rt.is_packed = sf.is_packed;
  rt.four_state = sf.four_state;
  rt.is_union = sf.is_union;
  rt.packed_elem_width = sf.packed_elem_width;
  rt.packed_elem_signed_mask = sf.packed_elem_signed_mask;
  rt.packed_dims = sf.packed_dims;
  rt.struct_fields = sf.sub_fields;
  return rt;
}

std::optional<ResolvedType> TryLookupUnpackedElemPackedType(
    const Expr& base_expr, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  const Expr* cur = &base_expr;
  bool saw_index = false;
  while (cur != nullptr) {
    if (const auto* ix = std::get_if<IndexExpr>(&cur->node); ix != nullptr) {
      saw_index = true;
      cur = ix->base.get();
    } else {
      break;
    }
  }
  if (!saw_index || cur == nullptr) {
    return std::nullopt;
  }
  const auto* id = std::get_if<IdentExpr>(&cur->node);
  if (id == nullptr) {
    return std::nullopt;
  }
  const ElabScopeEnv* lookup =
      ResolveScopedConstEnv(id->package_scope, id->scope_chain, env, pkg_envs);
  if (lookup == nullptr) {
    return std::nullopt;
  }
  if (lookup->FindAggregateParam(id->name) == nullptr &&
      lookup->FindArrayParam(id->name) == nullptr) {
    return std::nullopt;
  }
  const ResolvedType* ptv = lookup->FindParamType(id->name);
  if (ptv == nullptr || !ptv->is_packed || ptv->struct_fields.empty()) {
    return std::nullopt;
  }
  return *ptv;
}

uint32_t AggregateArrayRank(const AggregateConstValue& v) noexcept {
  uint32_t rank = 0;
  const AggregateConstValue* cur = &v;
  while (const auto* arr = cur->AsArray()) {
    ++rank;
    if (arr->elements.empty()) {
      break;
    }
    cur = &arr->elements.front();
  }
  return rank;
}

AggregateConstValue CoerceConcatScalar(AggregateConstValue val, const ResolvedType* rt) {
  if (rt == nullptr || !val.IsScalar()) {
    return val;
  }
  if (auto* lv = val.AsLogic(); lv != nullptr && rt->width > 0u) {
    Logic4 sized = lv->Resize(rt->width, lv->IsSigned()).Resize(rt->width, rt->is_signed);
    if (!rt->four_state) {
      sized = sized.ToTwoState();
    }
    return AggregateConstValue::MakeLogic(std::move(sized));
  }
  return val;
}

void AssignAssocKeyVar(const Expr& arg_expr, const std::string& key_str,
                       const std::string& key_type, ElabScopeEnv& mut_env) {
  const auto* kid = std::get_if<IdentExpr>(&arg_expr.node);
  if (kid == nullptr) {
    return;
  }
  if (key_type == "string") {
    mut_env.params.insert_or_assign(kid->name, ConstValue{key_str});
    return;
  }
  char* end_ptr = nullptr;
  const long long parsed = std::strtoll(key_str.c_str(), &end_ptr, 10);
  if (end_ptr != key_str.c_str() && *end_ptr == '\0') {
    mut_env.params.insert_or_assign(
        kid->name, ConstValue{Logic4::FromI64(32u, static_cast<int64_t>(parsed), true)});
  } else {
    mut_env.params.insert_or_assign(kid->name, ConstValue{key_str});
  }
}

Result<AggregateConstValue> EvalAggregateMethodCall(
    const CallExpr& call, const MemberExpr& callee_mem, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc,
    ElabScopeEnv* mut_env) {
  if (callee_mem.base == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "null receiver in constant method call", loc));
  }
  const std::string& m = callee_mem.member;

  // IEEE 1800-2023 §6.16: pure string methods in constant expressions.
  if ((m == "toupper" || m == "tolower" || m == "len") && call.args.empty()) {
    if (auto recv =
            EvalElabConst(*callee_mem.base, env, pkg_envs, std::nullopt, std::nullopt, mut_env);
        recv.has_value()) {
      if (const auto* s = std::get_if<std::string>(&*recv); s != nullptr) {
        if (m == "len") {
          return AggregateConstValue::MakeLogic(
              Logic4::FromU64(32u, static_cast<uint64_t>(s->size()), true));
        }
        std::string out = *s;
        for (char& ch : out) {
          ch = static_cast<char>((m == "toupper") ? std::toupper(static_cast<unsigned char>(ch))
                                                  : std::tolower(static_cast<unsigned char>(ch)));
        }
        return AggregateConstValue::MakeString(std::move(out));
      }
    }
  }
  if (m == "substr" && call.args.size() == 2 && call.args[0] != nullptr &&
      call.args[1] != nullptr) {
    if (auto recv =
            EvalElabConst(*callee_mem.base, env, pkg_envs, std::nullopt, std::nullopt, mut_env);
        recv.has_value()) {
      if (const auto* s = std::get_if<std::string>(&*recv); s != nullptr) {
        SV_ASSIGN_OR_RETURN(const int64_t i, EvalElabConstI64(*call.args[0], env, pkg_envs));
        SV_ASSIGN_OR_RETURN(const int64_t j, EvalElabConstI64(*call.args[1], env, pkg_envs));
        if (i < 0 || j < i || std::cmp_greater_equal(j, s->size())) {
          return AggregateConstValue::MakeString(std::string{});
        }
        return AggregateConstValue::MakeString(s->substr(
            static_cast<size_t>(i), static_cast<size_t>(j) - static_cast<size_t>(i) + 1u));
      }
    }
  }

  // IEEE 1800-2023 §6.19.5: Enumerated type methods (`.num()`, `.first()`, `.last()`,
  // `.next([N])`, `.prev([N])`, `.name()`). Check before `EvalElabAggregateConst` on the receiver
  // (and before the 1-arg associative-array iterator branch) so `.num()`/`.first()`/`.last()` work
  // on enum variables and typedef names without requiring a constant value.
  if (m == "num" || m == "first" || m == "last" || m == "next" || m == "prev" || m == "name") {
    auto infer_enum_receiver = [&](const Expr& recv_expr,
                                   auto& self) -> std::optional<ResolvedType> {
      if (const auto* inner_call = std::get_if<CallExpr>(&recv_expr.node);
          inner_call != nullptr && inner_call->callee != nullptr) {
        if (const auto* inner_mem = std::get_if<MemberExpr>(&inner_call->callee->node);
            inner_mem != nullptr && inner_mem->base != nullptr &&
            (((inner_mem->member == "first" || inner_mem->member == "last") &&
              inner_call->args.empty()) ||
             ((inner_mem->member == "next" || inner_mem->member == "prev") &&
              inner_call->args.size() <= 1u))) {
          return self(*inner_mem->base, self);
        }
      }
      const InferredExprTypeElab inferred = InferExprTypeWithUnpackedElab(recv_expr, env, pkg_envs);
      if (inferred.type.kind == BaseTypeKind::kEnum && !inferred.type.enum_members.empty() &&
          inferred.unpacked_dims.empty()) {
        return inferred.type;
      }
      if (!inferred.unpacked_dims.empty()) {
        return std::nullopt;
      }
      if (const auto* rid = std::get_if<IdentExpr>(&recv_expr.node); rid != nullptr) {
        const ElabScopeEnv* lookup = &env;
        if (!rid->package_scope.empty()) {
          if (const auto pit = pkg_envs.find(rid->package_scope); pit != pkg_envs.end()) {
            lookup = &pit->second;
          } else {
            lookup = nullptr;
          }
        } else if (rid->scope_chain.size() == 1u) {
          if (const auto pit = pkg_envs.find(rid->scope_chain.front().name);
              pit != pkg_envs.end()) {
            lookup = &pit->second;
          } else {
            lookup = nullptr;
          }
        } else if (rid->scope_chain.size() > 1u) {
          lookup = nullptr;
        }
        if (lookup != nullptr && lookup->FindVarType(rid->name) == nullptr &&
            lookup->FindParam(rid->name) == nullptr &&
            lookup->FindAggregateParam(rid->name) == nullptr &&
            lookup->FindArrayParam(rid->name) == nullptr) {
          if (const ResolvedType* td = lookup->FindTypedef(rid->name);
              td != nullptr && td->kind == BaseTypeKind::kEnum && !td->enum_members.empty() &&
              td->unpacked_dims.empty()) {
            return *td;
          }
        }
      }
      return std::nullopt;
    };

    if (const auto enum_rt = infer_enum_receiver(*callee_mem.base, infer_enum_receiver);
        enum_rt.has_value()) {
      if (m == "num" && call.args.empty()) {
        return AggregateConstValue::MakeLogic(
            Logic4::FromI64(32u, static_cast<int64_t>(enum_rt->enum_members.size()), true));
      }
      if (m == "first" && call.args.empty()) {
        return AggregateConstValue::MakeLogic(enum_rt->enum_members.front().second);
      }
      if (m == "last" && call.args.empty()) {
        return AggregateConstValue::MakeLogic(enum_rt->enum_members.back().second);
      }
      if ((m == "next" || m == "prev") &&
          (call.args.empty() || (call.args.size() == 1u && call.args[0] != nullptr))) {
        SV_ASSIGN_OR_RETURN(ConstValue recv_cv, EvalElabConst(*callee_mem.base, env, pkg_envs,
                                                              std::nullopt, std::nullopt, mut_env));
        const auto* recv_lv = std::get_if<Logic4>(&recv_cv);
        if (recv_lv == nullptr) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              sv::Format("enum method '.{}()' requires an integral constant receiver", m), loc));
        }
        const uint64_t n = static_cast<uint64_t>(enum_rt->enum_members.size());
        uint64_t step_mod = 1u % n;
        if (call.args.size() == 1u) {
          SV_ASSIGN_OR_RETURN(
              ConstValue step_cv,
              EvalElabConst(*call.args[0], env, pkg_envs, std::nullopt, std::nullopt, mut_env));
          const auto* step_lv = std::get_if<Logic4>(&step_cv);
          if (step_lv == nullptr || !step_lv->IsKnown()) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration,
                sv::Format("enum method '.{}()' step argument must be a known integer constant", m),
                loc));
          }
          const auto wide = step_lv->Resize(64u, step_lv->IsSigned()).ToU64();
          if (!wide.has_value()) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration,
                sv::Format("enum method '.{}()' step argument must be a known integer constant", m),
                loc));
          }
          if (step_lv->IsSigned()) {
            const int64_t n_i64 = static_cast<int64_t>(n);
            int64_t rem = static_cast<int64_t>(*wide) % n_i64;
            if (rem < 0) {
              rem += n_i64;
            }
            step_mod = static_cast<uint64_t>(rem);
          } else {
            step_mod = (*wide) % n;
          }
        }
        std::optional<size_t> found_idx;
        for (size_t idx = 0; idx < enum_rt->enum_members.size(); ++idx) {
          if (EvalConstBinaryLogic(BinaryOp::kCaseEq, *recv_lv, enum_rt->enum_members[idx].second)
                  .IsTrue()) {
            found_idx = idx;
            break;
          }
        }
        if (!found_idx.has_value()) {
          const uint32_t w = std::max<uint32_t>(1u, enum_rt->width);
          return AggregateConstValue::MakeLogic(enum_rt->four_state
                                                    ? Logic4::AllX(w, enum_rt->is_signed)
                                                    : Logic4::Zero(w, enum_rt->is_signed));
        }
        const uint64_t cur_idx = static_cast<uint64_t>(*found_idx);
        const uint64_t target =
            (m == "next") ? ((cur_idx + step_mod) % n) : ((cur_idx + n - step_mod) % n);
        return AggregateConstValue::MakeLogic(
            enum_rt->enum_members[static_cast<size_t>(target)].second);
      }
      if (m == "name" && call.args.empty()) {
        SV_ASSIGN_OR_RETURN(ConstValue recv_cv, EvalElabConst(*callee_mem.base, env, pkg_envs,
                                                              std::nullopt, std::nullopt, mut_env));
        const auto* recv_lv = std::get_if<Logic4>(&recv_cv);
        if (recv_lv == nullptr) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration,
                          "enum method '.name()' requires an integral constant receiver", loc));
        }
        for (const auto& [ename, eval] : enum_rt->enum_members) {
          if (EvalConstBinaryLogic(BinaryOp::kCaseEq, *recv_lv, eval).IsTrue()) {
            return AggregateConstValue::MakeString(ename);
          }
        }
        return AggregateConstValue::MakeString(std::string{});
      }
    }
  }

  // Associative-array iterator methods (`.first/.last/.next/.prev`) read the receiver read-only
  // and mutate only the key variable argument.
  if ((m == "first" || m == "last" || m == "next" || m == "prev") && call.args.size() == 1 &&
      call.args[0] != nullptr) {
    if (mut_env == nullptr) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          sv::Format("iterator method '.{}()' requires a constant function variable", m), loc));
    }
    SV_ASSIGN_OR_RETURN(
        AggregateConstValue recv_assoc,
        EvalElabAggregateConst(*callee_mem.base, env, pkg_envs, nullptr, nullptr, mut_env));
    const auto* assoc = recv_assoc.AsAssoc();
    if (assoc == nullptr) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration, sv::Format(".{}() requires an associative array", m), loc));
    }
    if (assoc->entries.empty()) {
      return AggregateConstValue::MakeLogic(Logic4::Zero(32u, true));
    }
    if (m == "first") {
      AssignAssocKeyVar(*call.args[0], assoc->entries.begin()->first, assoc->key_type, *mut_env);
      return AggregateConstValue::MakeLogic(Logic4::FromI64(32u, 1, true));
    }
    if (m == "last") {
      AssignAssocKeyVar(*call.args[0], assoc->entries.rbegin()->first, assoc->key_type, *mut_env);
      return AggregateConstValue::MakeLogic(Logic4::FromI64(32u, 1, true));
    }
    SV_ASSIGN_OR_RETURN(
        AggregateConstValue cur_k,
        EvalElabAggregateConst(*call.args[0], *mut_env, pkg_envs, nullptr, nullptr, mut_env));
    const std::string cur_str = CanonicalAssocKey(cur_k);
    if (m == "next") {
      const auto it = assoc->entries.upper_bound(cur_str);
      if (it == assoc->entries.end()) {
        return AggregateConstValue::MakeLogic(Logic4::Zero(32u, true));
      }
      AssignAssocKeyVar(*call.args[0], it->first, assoc->key_type, *mut_env);
      return AggregateConstValue::MakeLogic(Logic4::FromI64(32u, 1, true));
    }
    const auto it = assoc->entries.lower_bound(cur_str);
    if (it == assoc->entries.begin()) {
      return AggregateConstValue::MakeLogic(Logic4::Zero(32u, true));
    }
    const auto prev_it = std::prev(it);
    AssignAssocKeyVar(*call.args[0], prev_it->first, assoc->key_type, *mut_env);
    return AggregateConstValue::MakeLogic(Logic4::FromI64(32u, 1, true));
  }

  // Mutating queue / dynamic-array / associative-array methods inside constant functions.
  if (m == "push_back" || m == "push_front" || m == "pop_front" || m == "pop_back" ||
      m == "insert" || m == "delete") {
    if (mut_env == nullptr) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          sv::Format("mutating method '.{}()' requires a constant function variable", m), loc));
    }
    SV_ASSIGN_OR_RETURN(AggregateConstValue * target,
                        ResolveAggregateLvalueElab(*callee_mem.base, *mut_env, pkg_envs));
    if (m == "push_back" && call.args.size() == 1 && call.args[0] != nullptr) {
      SV_ASSIGN_OR_RETURN(
          AggregateConstValue elem,
          EvalElabAggregateConst(*call.args[0], *mut_env, pkg_envs, nullptr, nullptr, mut_env));
      if (!QueuePushBack(*target, std::move(elem))) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "push_back() requires a queue/array", loc));
      }
      return AggregateConstValue::MakeLogic(Logic4::Zero(32u, true));
    }
    if (m == "push_front" && call.args.size() == 1 && call.args[0] != nullptr) {
      SV_ASSIGN_OR_RETURN(
          AggregateConstValue elem,
          EvalElabAggregateConst(*call.args[0], *mut_env, pkg_envs, nullptr, nullptr, mut_env));
      if (!QueuePushFront(*target, std::move(elem))) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "push_front() requires a queue/array", loc));
      }
      return AggregateConstValue::MakeLogic(Logic4::Zero(32u, true));
    }
    if (m == "pop_front" && call.args.empty()) {
      auto popped = QueuePopFront(*target);
      if (popped.has_value()) {
        return std::move(*popped);
      }
      return AggregateConstValue::MakeLogic(Logic4::Zero(32u, true));
    }
    if (m == "pop_back" && call.args.empty()) {
      auto popped = QueuePopBack(*target);
      if (popped.has_value()) {
        return std::move(*popped);
      }
      return AggregateConstValue::MakeLogic(Logic4::Zero(32u, true));
    }
    if (m == "insert" && call.args.size() == 2 && call.args[0] != nullptr &&
        call.args[1] != nullptr) {
      auto* arr = target->AsArray();
      if (arr == nullptr) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "insert() requires a queue/array", loc));
      }
      SV_ASSIGN_OR_RETURN(const int64_t idx, EvalElabConstI64(*call.args[0], *mut_env, pkg_envs));
      SV_ASSIGN_OR_RETURN(
          AggregateConstValue elem,
          EvalElabAggregateConst(*call.args[1], *mut_env, pkg_envs, nullptr, nullptr, mut_env));
      const size_t pos =
          idx <= 0 ? 0u : std::min<size_t>(static_cast<size_t>(idx), arr->elements.size());
      arr->elements.insert(arr->elements.begin() + static_cast<std::ptrdiff_t>(pos),
                           std::move(elem));
      arr->left_bound = 0;
      arr->right_bound = static_cast<int32_t>(arr->elements.size()) - 1;
      return AggregateConstValue::MakeLogic(Logic4::Zero(32u, true));
    }
    if (m == "delete") {
      if (target->IsAssoc()) {
        if (call.args.empty()) {
          AssocDelete(*target, std::nullopt);
        } else if (call.args[0] != nullptr) {
          SV_ASSIGN_OR_RETURN(
              AggregateConstValue kv,
              EvalElabAggregateConst(*call.args[0], *mut_env, pkg_envs, nullptr, nullptr, mut_env));
          AssocDelete(*target, CanonicalAssocKey(kv));
        }
        return AggregateConstValue::MakeLogic(Logic4::Zero(32u, true));
      }
      if (auto* arr = target->AsArray(); arr != nullptr) {
        if (call.args.empty()) {
          arr->elements.clear();
          arr->left_bound = 0;
          arr->right_bound = -1;
        } else if (call.args[0] != nullptr) {
          SV_ASSIGN_OR_RETURN(const int64_t idx,
                              EvalElabConstI64(*call.args[0], *mut_env, pkg_envs));
          if (const auto slot = arr->ResolveIndex(idx); slot.has_value()) {
            arr->elements.erase(arr->elements.begin() + static_cast<std::ptrdiff_t>(*slot));
            arr->left_bound = 0;
            arr->right_bound =
                arr->elements.empty() ? -1 : static_cast<int32_t>(arr->elements.size()) - 1;
          }
        }
        return AggregateConstValue::MakeLogic(Logic4::Zero(32u, true));
      }
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "delete() requires a queue or associative array", loc));
    }
  }

  // Read-only aggregate & string query methods (`.size()`, `.num()`, `.exists(k)`, `.len()`).
  SV_ASSIGN_OR_RETURN(
      AggregateConstValue recv,
      EvalElabAggregateConst(*callee_mem.base, env, pkg_envs, nullptr, nullptr, mut_env));
  if ((m == "size" || m == "num") && call.args.empty()) {
    return AggregateConstValue::MakeLogic(
        Logic4::FromI64(32u, static_cast<int64_t>(AggregateSize(recv)), true));
  }
  if (m == "len" && call.args.empty()) {
    if (const auto* sv = recv.AsString(); sv != nullptr) {
      return AggregateConstValue::MakeLogic(
          Logic4::FromI64(32u, static_cast<int64_t>(sv->size()), true));
    }
  }
  if (m == "exists" && call.args.size() == 1 && call.args[0] != nullptr) {
    SV_ASSIGN_OR_RETURN(AggregateConstValue kv, EvalElabAggregateConst(*call.args[0], env, pkg_envs,
                                                                       nullptr, nullptr, mut_env));
    const bool hit = AssocExists(recv, CanonicalAssocKey(kv));
    return AggregateConstValue::MakeLogic(Logic4::FromI64(32u, hit ? 1 : 0, true));
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration,
                  sv::Format("unsupported method '.{}()' in constant expression", m), loc));
}

// IEEE 1800-2023 §5.9: string literal in an integral context packs big-endian 8 bits/char.
Logic4 PackStringLiteralToLogic4(std::string_view s) {
  return PackStringLiteralToLogic4Elab(s);
}

Result<Logic4> ExpectLogicConst(Result<ConstValue> res, SourceLoc loc) {
  SV_ASSIGN_OR_RETURN(ConstValue cv, std::move(res));
  if (auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
    return std::move(*lv);
  }
  if (const auto* dv = std::get_if<double>(&cv); dv != nullptr) {
    return Logic4::FromI64(64, static_cast<int64_t>(std::llround(*dv)), true);
  }
  if (const auto* sv = std::get_if<std::string>(&cv); sv != nullptr) {
    return PackStringLiteralToLogic4(*sv);
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "expected integer constant expression", loc));
}

std::optional<double> ConstToDoubleTwoState(const ConstValue& cv) noexcept {
  if (const auto dv = ConstValueToDoubleElab(cv); dv.has_value()) {
    return dv;
  }
  if (const auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
    return ConstValueToDoubleElab(ConstValue{lv->ToTwoState()});
  }
  return std::nullopt;
}

struct ArrayQueryDim {
  int64_t left = 0;
  int64_t right = 0;
  int64_t size = 0;
  bool is_unpacked = false;
  bool is_variable = false;
  bool is_assoc = false;
};

void AppendPackedDimsFromResolvedType(const ResolvedType& rt, std::vector<ArrayQueryDim>& dims) {
  auto push_packed = [&](int64_t msb, int64_t lsb) {
    const int64_t sz = (msb >= lsb) ? (msb - lsb + 1) : (lsb - msb + 1);
    dims.push_back(ArrayQueryDim{
        .left = msb,
        .right = lsb,
        .size = sz,
        .is_unpacked = false,
        .is_variable = false,
        .is_assoc = false,
    });
  };

  if (!rt.packed_dims.empty()) {
    uint64_t dims_prod = 1u;
    bool prod_ok = true;
    for (const auto& [msb, lsb] : rt.packed_dims) {
      push_packed(msb, lsb);
      const auto span = static_cast<uint64_t>(dims.back().size);
      if (span == 0u || dims_prod > std::numeric_limits<uint64_t>::max() / span) {
        prod_ok = false;
      } else {
        dims_prod *= span;
      }
    }
    if (rt.is_packed && prod_ok && dims_prod > 0u) {
      if (rt.width > dims_prod && (rt.width % dims_prod) == 0u) {
        const uint64_t elem_bits = rt.width / dims_prod;
        push_packed(static_cast<int64_t>(elem_bits) - 1, 0);
      } else if (!rt.struct_fields.empty() && rt.width == dims_prod) {
        push_packed(0, 0);
      }
    }
    return;
  }

  if (rt.kind == BaseTypeKind::kString) {
    // IEEE 1800-2023 §20.7: `string` contributes 1 variable-size non-unpacked dimension
    // (`$dimensions(s) == 1`, `$unpacked_dimensions(s) == 0`).
    dims.push_back(ArrayQueryDim{
        .left = 0,
        .right = -1,
        .size = 0,
        .is_unpacked = false,
        .is_variable = true,
        .is_assoc = false,
    });
    return;
  }

  if (!rt.is_packed || rt.kind == BaseTypeKind::kReal || rt.kind == BaseTypeKind::kEvent ||
      rt.kind == BaseTypeKind::kVoid || rt.kind == BaseTypeKind::kChandle ||
      rt.kind == BaseTypeKind::kVirtualInterface || rt.kind == BaseTypeKind::kNamed) {
    return;
  }
  if (!rt.struct_fields.empty()) {
    push_packed(static_cast<int64_t>(std::max<uint32_t>(1u, rt.width)) - 1, 0);
    return;
  }
  const bool is_int_atom = (rt.kind == BaseTypeKind::kByte || rt.kind == BaseTypeKind::kShortint ||
                            rt.kind == BaseTypeKind::kInt || rt.kind == BaseTypeKind::kLongint ||
                            rt.kind == BaseTypeKind::kInteger || rt.kind == BaseTypeKind::kTime);
  if (is_int_atom || rt.width > 1u || rt.msb != 0 || rt.lsb != 0) {
    push_packed(rt.msb, rt.lsb);
  }
}

void AppendUnpackedDimsFromResolved(const std::vector<ResolvedUnpackedDim>& udims,
                                    std::vector<ArrayQueryDim>& dims) {
  for (const ResolvedUnpackedDim& ud : udims) {
    if (ud.kind == RangeDim::Kind::kRange) {
      const int64_t left = ud.left;
      const int64_t right = ud.right;
      const int64_t sz = (ud.count > 0u)
                             ? static_cast<int64_t>(ud.count)
                             : ((left >= right) ? (left - right + 1) : (right - left + 1));
      dims.push_back(ArrayQueryDim{
          .left = left,
          .right = right,
          .size = sz,
          .is_unpacked = true,
          .is_variable = false,
          .is_assoc = false,
      });
    } else if (ud.kind == RangeDim::Kind::kSize) {
      const auto sz = static_cast<int64_t>(ud.count);
      dims.push_back(ArrayQueryDim{
          .left = 0,
          .right = (sz > 0) ? (sz - 1) : -1,
          .size = sz,
          .is_unpacked = true,
          .is_variable = false,
          .is_assoc = false,
      });
    } else if (ud.kind == RangeDim::Kind::kAssociative) {
      dims.push_back(ArrayQueryDim{
          .left = 0,
          .right = 0,
          .size = static_cast<int64_t>(ud.count),
          .is_unpacked = true,
          .is_variable = true,
          .is_assoc = true,
      });
    } else {
      const auto sz = static_cast<int64_t>(ud.count);
      dims.push_back(ArrayQueryDim{
          .left = 0,
          .right = (sz > 0) ? (sz - 1) : -1,
          .size = sz,
          .is_unpacked = true,
          .is_variable = true,
          .is_assoc = false,
      });
    }
  }
}

Status CollectArrayQueryDims(const Expr& arg, const ElabScopeEnv& env,
                             const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                             ElabScopeEnv* mut_env, std::vector<ArrayQueryDim>& dims,
                             size_t& unpacked_count) {
  dims.clear();
  unpacked_count = 0u;

  // 1. Explicit type argument (`$low(logic [15:8])`, `$size(my_vec_t)`).
  if (const auto* ta = std::get_if<TypeArgExpr>(&arg.node); ta != nullptr && ta->type != nullptr) {
    SV_ASSIGN_OR_RETURN(ResolvedType rt, ResolveDataTypeElab(*ta->type, env, pkg_envs));
    AppendUnpackedDimsFromResolved(rt.unpacked_dims, dims);
    unpacked_count = rt.unpacked_dims.size();
    AppendPackedDimsFromResolvedType(rt, dims);
    return OkStatus();
  }

  // 2. Identifier lookup (direct or compound root under IndexExpr/SliceExpr/MemberExpr):
  //    handle lexical shadowing between typedefs and values/vars, and reject completely unknown
  //    root identifiers instead of silently treating them as 1-bit `logic`.
  bool shadowed_by_var = false;
  const Expr* root_expr = &arg;
  while (root_expr != nullptr) {
    if (const auto* ix = std::get_if<IndexExpr>(&root_expr->node); ix != nullptr) {
      root_expr = ix->base.get();
    } else if (const auto* sl = std::get_if<SliceExpr>(&root_expr->node); sl != nullptr) {
      root_expr = sl->base.get();
    } else if (const auto* mem = std::get_if<MemberExpr>(&root_expr->node); mem != nullptr) {
      root_expr = mem->base.get();
    } else {
      break;
    }
  }
  if (root_expr != nullptr) {
    if (const auto* tid = std::get_if<IdentExpr>(&root_expr->node); tid != nullptr) {
      const bool is_direct_ident = (root_expr == &arg);
      const ElabScopeEnv* lookup =
          ResolveScopedConstEnv(tid->package_scope, tid->scope_chain, env, pkg_envs);
      if (lookup == nullptr) {
        const std::string_view scope_label =
            !tid->package_scope.empty()
                ? std::string_view(tid->package_scope)
                : (!tid->scope_chain.empty() ? std::string_view(tid->scope_chain.front().name)
                                             : std::string_view{});
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            sv::Format("unknown scope '{}' in array query function", scope_label), arg.loc));
      }
      bool found_symbol = false;
      for (const ElabScopeEnv* cur = lookup; cur != nullptr; cur = cur->parent) {
        const auto* r = cur->RareOrNull();
        const bool has_var =
            r != nullptr && !r->var_types.empty() && r->var_types.contains(tid->name);
        const bool has_agg =
            r != nullptr &&
            ((!r->array_params.empty() && r->array_params.contains(tid->name)) ||
             (!r->aggregate_params.empty() && r->aggregate_params.contains(tid->name)));
        const bool has_val =
            (!cur->params.empty() && cur->params.contains(tid->name)) ||
            (r != nullptr && ((!r->param_types.empty() && r->param_types.contains(tid->name)) ||
                              (!r->enums.empty() && r->enums.contains(tid->name))));
        if (has_var || has_agg || has_val) {
          found_symbol = true;
          shadowed_by_var = has_var && !has_agg;
          break;
        }
        if (r != nullptr && !r->typedefs.empty()) {
          if (const auto tit = r->typedefs.find(tid->name); tit != r->typedefs.end()) {
            if (is_direct_ident) {
              AppendUnpackedDimsFromResolved(tit->second.unpacked_dims, dims);
              unpacked_count = tit->second.unpacked_dims.size();
              AppendPackedDimsFromResolvedType(tit->second, dims);
              return OkStatus();
            }
            found_symbol = true;
            break;
          }
        }
      }
      if (!found_symbol) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            sv::Format("unknown identifier '{}' in array query function", tid->name), arg.loc));
      }
    }
  }

  // 3. Aggregate unpacked/associative constant or live constant-function array/queue/assoc.
  if (!shadowed_by_var) {
    if (auto agg_res = EvalElabAggregateConst(arg, env, pkg_envs, nullptr, nullptr, mut_env);
        agg_res.has_value() && (agg_res->IsArray() || agg_res->IsAssoc())) {
      const AggregateConstValue* cur = &(*agg_res);
      while (cur != nullptr && (cur->IsArray() || cur->IsAssoc())) {
        if (const auto* arr = cur->AsArray(); arr != nullptr) {
          const auto sz = static_cast<int64_t>(arr->elements.size());
          const bool is_var = arr->is_queue || arr->is_dynamic;
          const int64_t left = is_var ? 0 : arr->left_bound;
          const int64_t right = is_var ? (sz > 0 ? sz - 1 : -1) : arr->EffectiveRightBound();
          dims.push_back(ArrayQueryDim{
              .left = left,
              .right = right,
              .size = sz,
              .is_unpacked = true,
              .is_variable = is_var,
              .is_assoc = false,
          });
          ++unpacked_count;
          cur = !arr->elements.empty() ? &arr->elements.front() : nullptr;
        } else if (const auto* assoc = cur->AsAssoc(); assoc != nullptr) {
          dims.push_back(ArrayQueryDim{
              .left = 0,
              .right = 0,
              .size = static_cast<int64_t>(assoc->entries.size()),
              .is_unpacked = true,
              .is_variable = true,
              .is_assoc = true,
          });
          ++unpacked_count;
          cur = !assoc->entries.empty() ? &assoc->entries.begin()->second : nullptr;
        }
      }

      // Append packed dimensions of the element type (IEEE 1800-2023 §20.7: unpacked 1..U, then
      // packed U+1..U+P).
      const Expr* root = &arg;
      while (const auto* ix = std::get_if<IndexExpr>(&root->node)) {
        if (ix->base == nullptr) {
          break;
        }
        root = ix->base.get();
      }
      bool appended_elem = false;
      if (const auto* rid = std::get_if<IdentExpr>(&root->node); rid != nullptr) {
        const ElabScopeEnv* lookup =
            ResolveScopedConstEnv(rid->package_scope, rid->scope_chain, env, pkg_envs);
        if (lookup != nullptr) {
          if (const ResolvedType* ptv = lookup->FindParamType(rid->name); ptv != nullptr) {
            AppendPackedDimsFromResolvedType(*ptv, dims);
            appended_elem = true;
          }
        }
      } else if (std::holds_alternative<MemberExpr>(root->node)) {
        const InferredExprTypeElab inferred = InferExprTypeWithUnpackedElab(arg, env, pkg_envs);
        AppendPackedDimsFromResolvedType(inferred.type, dims);
        appended_elem = true;
      }
      if (!appended_elem && cur != nullptr) {
        if (const auto* lv = cur->AsLogic(); lv != nullptr && lv->Width() > 1u) {
          dims.push_back(ArrayQueryDim{
              .left = static_cast<int64_t>(lv->Width()) - 1,
              .right = 0,
              .size = static_cast<int64_t>(lv->Width()),
              .is_unpacked = false,
              .is_variable = false,
              .is_assoc = false,
          });
        }
      }
      return OkStatus();
    }
  }

  // 4. Packed vectors, variables, ports, typed/untyped params, struct fields, slices/indexes.
  const InferredExprTypeElab full_rt = InferExprTypeWithUnpackedElab(arg, env, pkg_envs);
  AppendUnpackedDimsFromResolved(full_rt.unpacked_dims, dims);
  unpacked_count = full_rt.unpacked_dims.size();
  AppendPackedDimsFromResolvedType(full_rt.type, dims);
  if (full_rt.unpacked_dims.empty() && full_rt.type.kind == BaseTypeKind::kString &&
      !shadowed_by_var && !dims.empty()) {
    if (auto cv = EvalElabConst(arg, env, pkg_envs, std::nullopt, std::nullopt, mut_env);
        cv.has_value()) {
      if (const auto* sv = std::get_if<std::string>(&(*cv)); sv != nullptr) {
        dims.back().size = static_cast<int64_t>(sv->size());
        dims.back().right = sv->empty() ? -1 : static_cast<int64_t>(sv->size()) - 1;
      }
    }
  }
  return OkStatus();
}

std::optional<Logic4> ConstValueToLogic4(const ConstValue& cv) {
  if (const auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
    return *lv;
  }
  if (const auto* sv = std::get_if<std::string>(&cv); sv != nullptr) {
    return PackStringLiteralToLogic4(*sv);
  }
  return std::nullopt;
}

bool IsUnsizedFillExpr(const Expr& e) noexcept {
  if (const auto* il = std::get_if<IntLiteralExpr>(&e.node); il != nullptr) {
    Bit4 fb = Bit4::kZero;
    return IsUnsizedFillRaw(il->raw, fb);
  }
  return false;
}

bool IsUnboundedExpr(const Expr& e, const ElabScopeEnv& env,
                     const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) noexcept {
  if (std::holds_alternative<DollarExpr>(e.node)) {
    return true;
  }
  if (const auto* id = std::get_if<IdentExpr>(&e.node); id != nullptr) {
    const ElabScopeEnv* lookup =
        ResolveScopedConstEnv(id->package_scope, id->scope_chain, env, pkg_envs);
    if (lookup == nullptr) {
      return false;
    }
    if (const ConstValue* pv = lookup->FindParam(id->name); pv != nullptr) {
      return std::holds_alternative<UnboundedConst>(*pv);
    }
  }
  return false;
}

bool CouldBeAggregateExpr(const Expr& e) noexcept {
  return std::holds_alternative<IdentExpr>(e.node) ||
         std::holds_alternative<AssignPatternExpr>(e.node) ||
         std::holds_alternative<ConcatExpr>(e.node) || std::holds_alternative<MemberExpr>(e.node) ||
         std::holds_alternative<IndexExpr>(e.node) || std::holds_alternative<SliceExpr>(e.node) ||
         std::holds_alternative<CallExpr>(e.node) || std::holds_alternative<TernaryExpr>(e.node) ||
         std::holds_alternative<CastExpr>(e.node);
}

ConstTypeInfo InferConstValueType(const ConstValue& cv) noexcept {
  if (const auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
    return {.width = lv->Width(), .is_signed = lv->IsSigned()};
  }
  if (const auto* sv = std::get_if<std::string>(&cv); sv != nullptr) {
    return {.width = std::max<uint32_t>(8u, static_cast<uint32_t>(sv->size() * 8u)),
            .is_signed = false};
  }
  return {.width = 32u, .is_signed = true};
}

Result<ConstValue> EvalLhsInContext(const ConstValue& lhs, const Expr* lhs_expr, uint32_t ctx_w,
                                    bool ctx_sg, const ElabScopeEnv& env,
                                    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                                    ElabScopeEnv* mut_env) {
  if (lhs_expr == nullptr) {
    return lhs;
  }
  const ConstTypeInfo lhs_ti = InferConstType(*lhs_expr, env, pkg_envs);
  if (IsUnsizedFillExpr(*lhs_expr) || ctx_w > lhs_ti.width || ctx_sg != lhs_ti.is_signed) {
    return EvalElabConst(*lhs_expr, env, pkg_envs, ctx_w, ctx_sg, mut_env);
  }
  return lhs;
}

bool MatchSingleInsideScalar(const ConstValue& lhs, const ConstValue& item, bool& saw_unknown) {
  if (std::holds_alternative<UnboundedConst>(lhs) || std::holds_alternative<UnboundedConst>(item)) {
    return std::holds_alternative<UnboundedConst>(lhs) &&
           std::holds_alternative<UnboundedConst>(item);
  }
  if (const auto* ls = std::get_if<std::string>(&lhs); ls != nullptr) {
    if (const auto* is = std::get_if<std::string>(&item); is != nullptr) {
      return *ls == *is;
    }
  }
  if (std::holds_alternative<double>(lhs) || std::holds_alternative<double>(item)) {
    if (const auto* lv = std::get_if<Logic4>(&lhs); lv != nullptr && !lv->IsKnown()) {
      saw_unknown = true;
      return false;
    }
    if (const auto* iv = std::get_if<Logic4>(&item); iv != nullptr && !iv->IsKnown()) {
      saw_unknown = true;
      return false;
    }
    const auto ld = ConstValueToDoubleElab(lhs);
    const auto id = ConstValueToDoubleElab(item);
    return ld.has_value() && id.has_value() && (*ld == *id);
  }
  const auto lhs_lv = ConstValueToLogic4(lhs);
  const auto item_lv = ConstValueToLogic4(item);
  if (!lhs_lv.has_value() || !item_lv.has_value()) {
    return false;
  }
  const Logic4 eq = EvalConstBinaryLogic(BinaryOp::kWildEq, *lhs_lv, *item_lv);
  if (eq.IsTrue()) {
    return true;
  }
  if (eq.HasUnknown()) {
    saw_unknown = true;
  }
  return false;
}

Result<bool> MatchAggregateInside(const ConstValue& lhs, const Expr* lhs_expr,
                                  const AggregateConstValue& agg, const ElabScopeEnv& env,
                                  const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                                  ElabScopeEnv* mut_env, bool& saw_unknown) {
  if (const auto* arr = agg.AsArray(); arr != nullptr) {
    for (const AggregateConstValue& elem : arr->elements) {
      SV_ASSIGN_OR_RETURN(const bool hit, MatchAggregateInside(lhs, lhs_expr, elem, env, pkg_envs,
                                                               mut_env, saw_unknown));
      if (hit) {
        return true;
      }
    }
    return false;
  }
  if (const auto* assoc = agg.AsAssoc(); assoc != nullptr) {
    for (const auto& [_, elem] : assoc->entries) {
      SV_ASSIGN_OR_RETURN(const bool hit, MatchAggregateInside(lhs, lhs_expr, elem, env, pkg_envs,
                                                               mut_env, saw_unknown));
      if (hit) {
        return true;
      }
    }
    return false;
  }
  if (auto sc = ToConstValue(agg); sc.has_value()) {
    if (lhs_expr != nullptr) {
      const ConstTypeInfo lhs_ti = InferConstType(*lhs_expr, env, pkg_envs);
      const ConstTypeInfo sc_ti = InferConstValueType(*sc);
      const bool lhs_fill = IsUnsizedFillExpr(*lhs_expr);
      const uint32_t ctx_w = lhs_fill ? sc_ti.width : std::max(lhs_ti.width, sc_ti.width);
      const bool ctx_sg = lhs_ti.is_signed && sc_ti.is_signed;
      SV_ASSIGN_OR_RETURN(ConstValue lhs_cur,
                          EvalLhsInContext(lhs, lhs_expr, ctx_w, ctx_sg, env, pkg_envs, mut_env));
      return MatchSingleInsideScalar(lhs_cur, *sc, saw_unknown);
    }
    return MatchSingleInsideScalar(lhs, *sc, saw_unknown);
  }
  return false;
}

Result<bool> EvalSingleInsideItem(const ConstValue& lhs, const Expr* lhs_expr,
                                  const Expr& item_expr, const ElabScopeEnv& env,
                                  const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                                  ElabScopeEnv* mut_env, bool& saw_unknown) {
  const ConstTypeInfo lhs_ti =
      lhs_expr != nullptr ? InferConstType(*lhs_expr, env, pkg_envs) : InferConstValueType(lhs);
  const bool lhs_fill = lhs_expr != nullptr && IsUnsizedFillExpr(*lhs_expr);

  if (CouldBeAggregateExpr(item_expr)) {
    SV_ASSIGN_OR_RETURN(AggregateConstValue agg, EvalElabAggregateConst(item_expr, env, pkg_envs,
                                                                        nullptr, nullptr, mut_env));
    if (agg.IsArray() || agg.IsAssoc()) {
      return MatchAggregateInside(lhs, lhs_expr, agg, env, pkg_envs, mut_env, saw_unknown);
    }
    auto sc = ToConstValue(agg);
    if (!sc.has_value()) {
      return false;
    }
    if (std::holds_alternative<UnboundedConst>(*sc)) {
      return MatchSingleInsideScalar(lhs, *sc, saw_unknown);
    }
    const ConstTypeInfo item_ti = InferConstType(item_expr, env, pkg_envs);
    const bool item_fill = IsUnsizedFillExpr(item_expr);
    const uint32_t ctx_w =
        (lhs_fill && !item_fill)
            ? item_ti.width
            : ((!lhs_fill && item_fill) ? lhs_ti.width : std::max(lhs_ti.width, item_ti.width));
    const bool ctx_sg = lhs_ti.is_signed && item_ti.is_signed;
    ConstValue item_cv = std::move(*sc);
    if (item_fill || ctx_w > item_ti.width || ctx_sg != item_ti.is_signed) {
      SV_ASSIGN_OR_RETURN(item_cv, EvalElabConst(item_expr, env, pkg_envs, ctx_w, ctx_sg, mut_env));
    }
    SV_ASSIGN_OR_RETURN(ConstValue lhs_cur,
                        EvalLhsInContext(lhs, lhs_expr, ctx_w, ctx_sg, env, pkg_envs, mut_env));
    return MatchSingleInsideScalar(lhs_cur, item_cv, saw_unknown);
  }

  if (IsUnboundedExpr(item_expr, env, pkg_envs)) {
    SV_ASSIGN_OR_RETURN(ConstValue item_cv, EvalElabConst(item_expr, env, pkg_envs, std::nullopt,
                                                          std::nullopt, mut_env));
    return MatchSingleInsideScalar(lhs, item_cv, saw_unknown);
  }

  const ConstTypeInfo item_ti = InferConstType(item_expr, env, pkg_envs);
  const bool item_fill = IsUnsizedFillExpr(item_expr);
  const uint32_t ctx_w =
      (lhs_fill && !item_fill)
          ? item_ti.width
          : ((!lhs_fill && item_fill) ? lhs_ti.width : std::max(lhs_ti.width, item_ti.width));
  const bool ctx_sg = lhs_ti.is_signed && item_ti.is_signed;
  SV_ASSIGN_OR_RETURN(ConstValue item_cv,
                      EvalElabConst(item_expr, env, pkg_envs, ctx_w, ctx_sg, mut_env));
  SV_ASSIGN_OR_RETURN(ConstValue lhs_cur,
                      EvalLhsInContext(lhs, lhs_expr, ctx_w, ctx_sg, env, pkg_envs, mut_env));
  return MatchSingleInsideScalar(lhs_cur, item_cv, saw_unknown);
}

}  // namespace

Logic4 PackStringLiteralToLogic4Elab(std::string_view s) {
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

std::string UnpackLogic4ToStringElab(const Logic4& lv) {
  // IEEE 1800-2023 §6.16: integral-to-string conversion zero-extends to a multiple of 8 bits
  // and extracts MSB-first bytes while dropping 0x00 bytes (unknown bits map to 0).
  const uint32_t width = lv.Width();
  const uint32_t num_bytes = (width + 7u) / 8u;
  std::string out;
  out.reserve(num_bytes);
  for (uint32_t idx = num_bytes; idx > 0u; --idx) {
    const uint32_t byte_lsb = (idx - 1u) * 8u;
    uint8_t ch = 0u;
    for (uint32_t b = 0u; b < 8u; ++b) {
      const uint32_t bit_pos = byte_lsb + b;
      if (bit_pos < width && lv.Bit(bit_pos) == Bit4::kOne) {
        ch |= static_cast<uint8_t>(1u << b);
      }
    }
    if (ch != 0u) {
      out.push_back(static_cast<char>(ch));
    }
  }
  return out;
}

std::optional<double> ConstValueToDoubleElab(const ConstValue& cv) noexcept {
  if (const auto* dv = std::get_if<double>(&cv); dv != nullptr) {
    return *dv;
  }
  if (const auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
    if (!lv->IsKnown()) {
      return std::nullopt;
    }
    const bool is_neg =
        lv->IsSigned() && lv->Width() > 0u && lv->Bit(lv->Width() - 1u) == Bit4::kOne;
    const Logic4 mag = is_neg ? Logic4::Zero(lv->Width(), false).Sub(*lv) : *lv;
    double acc = 0.0;
    const auto words = mag.ValWords();
    for (size_t i = 0; i < words.size(); ++i) {
      if (words[i] != 0u) {
        acc += std::ldexp(static_cast<double>(words[i]), static_cast<int>(i * 32u));
      }
    }
    return is_neg ? -acc : acc;
  }
  return std::nullopt;
}

Result<int64_t> EvalElabConstI64(const Expr& e, const ElabScopeEnv& env,
                                 const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  SV_ASSIGN_OR_RETURN(Logic4 lv, ExpectLogicConst(EvalElabConst(e, env, pkg_envs), e.loc));
  const auto wide = lv.Resize(64, lv.IsSigned()).ToU64();
  if (!wide.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "constant expression contains X/Z", e.loc));
  }
  return static_cast<int64_t>(*wide);
}

Result<Logic4> EvalElabInsideRanges(const ConstValue& lhs, const std::vector<InsideRange>& ranges,
                                    const ElabScopeEnv& env,
                                    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                                    SourceLoc loc, ElabScopeEnv* mut_env, const Expr* lhs_expr) {
  auto has_unknown_logic = [](const ConstValue& cv) noexcept -> bool {
    const auto* lv = std::get_if<Logic4>(&cv);
    return lv != nullptr && !lv->IsKnown();
  };

  const ConstTypeInfo lhs_ti =
      lhs_expr != nullptr ? InferConstType(*lhs_expr, env, pkg_envs) : InferConstValueType(lhs);
  const bool lhs_fill = lhs_expr != nullptr && IsUnsizedFillExpr(*lhs_expr);

  bool saw_unknown = false;
  for (const InsideRange& r : ranges) {
    if (r.low == nullptr) {
      continue;
    }
    if (r.high == nullptr) {
      SV_ASSIGN_OR_RETURN(const bool hit, EvalSingleInsideItem(lhs, lhs_expr, *r.low, env, pkg_envs,
                                                               mut_env, saw_unknown));
      if (hit) {
        return Logic4::FromU64(1u, 1u, false);
      }
      continue;
    }

    // IEEE 1800-2023 §11.4.13.1 tolerance ranges (`[val +:% pct]` and `[val +:- tol]`).
    if (r.is_tol_plus_pct || r.is_tol_plus_minus) {
      const ConstTypeInfo lo_ti = InferConstType(*r.low, env, pkg_envs);
      const bool lo_fill = IsUnsizedFillExpr(*r.low);
      const bool hi_fill = IsUnsizedFillExpr(*r.high);
      const std::optional<uint32_t> lo_w =
          lo_fill ? std::optional<uint32_t>{lhs_ti.width} : std::nullopt;
      const std::optional<uint32_t> hi_w =
          hi_fill ? std::optional<uint32_t>{std::max(lhs_ti.width, lo_ti.width)} : std::nullopt;
      SV_ASSIGN_OR_RETURN(ConstValue lo_cv,
                          EvalElabConst(*r.low, env, pkg_envs, lo_w, std::nullopt, mut_env));
      SV_ASSIGN_OR_RETURN(ConstValue hi_cv,
                          EvalElabConst(*r.high, env, pkg_envs, hi_w, std::nullopt, mut_env));
      const uint32_t lhs_ctx_w =
          (lhs_fill && !lo_fill) ? lo_ti.width : std::max(lhs_ti.width, lo_ti.width);
      const bool lhs_ctx_sg = lhs_ti.is_signed;
      SV_ASSIGN_OR_RETURN(ConstValue lhs_cur, EvalLhsInContext(lhs, lhs_expr, lhs_ctx_w, lhs_ctx_sg,
                                                               env, pkg_envs, mut_env));

      if (r.is_tol_plus_pct) {
        if (std::holds_alternative<double>(lhs_cur) || std::holds_alternative<double>(lo_cv) ||
            std::holds_alternative<double>(hi_cv)) {
          if (has_unknown_logic(lhs_cur) || has_unknown_logic(lo_cv) || has_unknown_logic(hi_cv)) {
            saw_unknown = true;
            continue;
          }
          const auto xd = ConstValueToDoubleElab(lhs_cur);
          const auto vd = ConstValueToDoubleElab(lo_cv);
          const auto pd = ConstValueToDoubleElab(hi_cv);
          if (xd.has_value() && vd.has_value() && pd.has_value()) {
            const double delta = std::abs(*vd) * (*pd) / 100.0;
            const double r_lo = *vd - delta;
            const double r_hi = *vd + delta;
            if (*xd >= r_lo && *xd <= r_hi) {
              return Logic4::FromU64(1u, 1u, false);
            }
          }
          continue;
        }
        const auto lhs_lv = ConstValueToLogic4(lhs_cur);
        const auto val_lv = ConstValueToLogic4(lo_cv);
        const auto pct_lv = ConstValueToLogic4(hi_cv);
        if (!lhs_lv.has_value() || !val_lv.has_value() || !pct_lv.has_value()) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "non-numeric tolerance range in 'inside'", loc));
        }
        if (!lhs_lv->IsKnown() || !val_lv->IsKnown() || !pct_lv->IsKnown()) {
          saw_unknown = true;
          continue;
        }
        const uint32_t w_mul = std::max(lhs_lv->Width(), val_lv->Width() + pct_lv->Width()) + 16u;
        const Logic4 lhs_w = lhs_lv->Resize(w_mul, lhs_lv->IsSigned()).Resize(w_mul, true);
        const Logic4 val_w = val_lv->Resize(w_mul, val_lv->IsSigned()).Resize(w_mul, true);
        const Logic4 pct_w = pct_lv->Resize(w_mul, pct_lv->IsSigned()).Resize(w_mul, true);
        const Logic4 hundred = Logic4::FromI64(w_mul, 100, true);
        const bool val_neg = val_w.Bit(w_mul - 1u) == Bit4::kOne;
        const Logic4 abs_val = val_neg ? Logic4::Zero(w_mul, true).Sub(val_w) : val_w;
        const Logic4 delta = abs_val.Mul(pct_w);
        const Logic4 lhs100 = lhs_w.Mul(hundred);
        const Logic4 val100 = val_w.Mul(hundred);
        const Logic4 lo_scaled = val100.Sub(delta);
        const Logic4 hi_scaled = val100.Add(delta);
        const Logic4 ge = EvalConstBinaryLogic(BinaryOp::kGe, lhs100, lo_scaled);
        const Logic4 le = EvalConstBinaryLogic(BinaryOp::kLe, lhs100, hi_scaled);
        const Logic4 in_r = EvalConstBinaryLogic(BinaryOp::kLogAnd, ge, le);
        if (in_r.IsTrue()) {
          return Logic4::FromU64(1u, 1u, false);
        }
        if (in_r.HasUnknown()) {
          saw_unknown = true;
        }
        continue;
      }

      // Absolute tolerance `[val +:- tol]`.
      if (std::holds_alternative<double>(lhs_cur) || std::holds_alternative<double>(lo_cv) ||
          std::holds_alternative<double>(hi_cv)) {
        if (has_unknown_logic(lhs_cur) || has_unknown_logic(lo_cv) || has_unknown_logic(hi_cv)) {
          saw_unknown = true;
          continue;
        }
        const auto xd = ConstValueToDoubleElab(lhs_cur);
        const auto vd = ConstValueToDoubleElab(lo_cv);
        const auto td = ConstValueToDoubleElab(hi_cv);
        if (xd.has_value() && vd.has_value() && td.has_value()) {
          if (*xd >= (*vd - *td) && *xd <= (*vd + *td)) {
            return Logic4::FromU64(1u, 1u, false);
          }
        }
        continue;
      }
      const auto lhs_lv = ConstValueToLogic4(lhs_cur);
      const auto val_lv = ConstValueToLogic4(lo_cv);
      const auto tol_lv = ConstValueToLogic4(hi_cv);
      if (!lhs_lv.has_value() || !val_lv.has_value() || !tol_lv.has_value()) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "non-numeric tolerance range in 'inside'", loc));
      }
      const uint32_t w = std::max({lhs_lv->Width(), val_lv->Width(), tol_lv->Width()}) + 2u;
      const Logic4 lhs_w = lhs_lv->Resize(w, lhs_lv->IsSigned()).Resize(w, true);
      const Logic4 val_w = val_lv->Resize(w, val_lv->IsSigned()).Resize(w, true);
      const Logic4 tol_w = tol_lv->Resize(w, tol_lv->IsSigned()).Resize(w, true);
      const Logic4 r_lo = val_w.Sub(tol_w);
      const Logic4 r_hi = val_w.Add(tol_w);
      const Logic4 ge = EvalConstBinaryLogic(BinaryOp::kGe, lhs_w, r_lo);
      const Logic4 le = EvalConstBinaryLogic(BinaryOp::kLe, lhs_w, r_hi);
      const Logic4 in_r = EvalConstBinaryLogic(BinaryOp::kLogAnd, ge, le);
      if (in_r.IsTrue()) {
        return Logic4::FromU64(1u, 1u, false);
      }
      if (in_r.HasUnknown()) {
        saw_unknown = true;
      }
      continue;
    }

    // Standard inclusive range `[lo:hi]` with context-determined width/signedness and optional `$`.
    const bool lo_is_unb = IsUnboundedExpr(*r.low, env, pkg_envs);
    const bool hi_is_unb = IsUnboundedExpr(*r.high, env, pkg_envs);
    const bool lo_fill = !lo_is_unb && IsUnsizedFillExpr(*r.low);
    const bool hi_fill = !hi_is_unb && IsUnsizedFillExpr(*r.high);

    uint32_t ctx_w = 0u;
    bool ctx_sg = lhs_ti.is_signed;
    if (!lhs_fill) {
      ctx_w = std::max(ctx_w, lhs_ti.width);
    }
    if (!lo_is_unb) {
      const ConstTypeInfo lo_ti = InferConstType(*r.low, env, pkg_envs);
      if (!lo_fill) {
        ctx_w = std::max(ctx_w, lo_ti.width);
      }
      ctx_sg = ctx_sg && lo_ti.is_signed;
    }
    if (!hi_is_unb) {
      const ConstTypeInfo hi_ti = InferConstType(*r.high, env, pkg_envs);
      if (!hi_fill) {
        ctx_w = std::max(ctx_w, hi_ti.width);
      }
      ctx_sg = ctx_sg && hi_ti.is_signed;
    }
    if (ctx_w == 0u) {
      ctx_w = 1u;
    }

    SV_ASSIGN_OR_RETURN(ConstValue lo_cv,
                        EvalElabConst(*r.low, env, pkg_envs, ctx_w, ctx_sg, mut_env));
    SV_ASSIGN_OR_RETURN(ConstValue hi_cv,
                        EvalElabConst(*r.high, env, pkg_envs, ctx_w, ctx_sg, mut_env));
    SV_ASSIGN_OR_RETURN(ConstValue lhs_cur,
                        EvalLhsInContext(lhs, lhs_expr, ctx_w, ctx_sg, env, pkg_envs, mut_env));

    const bool lo_unb = std::holds_alternative<UnboundedConst>(lo_cv);
    const bool hi_unb = std::holds_alternative<UnboundedConst>(hi_cv);
    if (lo_unb && hi_unb) {
      if (has_unknown_logic(lhs_cur)) {
        saw_unknown = true;
        continue;
      }
      if (const auto* d = std::get_if<double>(&lhs_cur); d != nullptr && std::isnan(*d)) {
        continue;
      }
      return Logic4::FromU64(1u, 1u, false);
    }
    if (std::holds_alternative<double>(lhs_cur) || std::holds_alternative<double>(lo_cv) ||
        std::holds_alternative<double>(hi_cv)) {
      const bool lhs_unk = has_unknown_logic(lhs_cur);
      const bool lo_unk = !lo_unb && has_unknown_logic(lo_cv);
      const bool hi_unk = !hi_unb && has_unknown_logic(hi_cv);
      const auto xd = ConstValueToDoubleElab(lhs_cur);
      const auto lo_d = lo_unb ? std::nullopt : ConstValueToDoubleElab(lo_cv);
      const auto hi_d = hi_unb ? std::nullopt : ConstValueToDoubleElab(hi_cv);

      Bit4 ge = Bit4::kZero;
      if (lo_unb) {
        ge = lhs_unk ? Bit4::kX : ((xd.has_value() && std::isnan(*xd)) ? Bit4::kZero : Bit4::kOne);
      } else if (lhs_unk || lo_unk) {
        ge = Bit4::kX;
      } else if (xd.has_value() && lo_d.has_value() && (*xd >= *lo_d)) {
        ge = Bit4::kOne;
      }

      Bit4 le = Bit4::kZero;
      if (hi_unb) {
        le = lhs_unk ? Bit4::kX : ((xd.has_value() && std::isnan(*xd)) ? Bit4::kZero : Bit4::kOne);
      } else if (lhs_unk || hi_unk) {
        le = Bit4::kX;
      } else if (xd.has_value() && hi_d.has_value() && (*xd <= *hi_d)) {
        le = Bit4::kOne;
      }

      if (ge == Bit4::kOne && le == Bit4::kOne) {
        return Logic4::FromU64(1u, 1u, false);
      }
      if (ge != Bit4::kZero && le != Bit4::kZero) {
        saw_unknown = true;
      }
      continue;
    }
    if (const auto* ls = std::get_if<std::string>(&lhs_cur);
        ls != nullptr && (lo_unb || std::holds_alternative<std::string>(lo_cv)) &&
        (hi_unb || std::holds_alternative<std::string>(hi_cv))) {
      const bool ge_ok = lo_unb || (*ls >= std::get<std::string>(lo_cv));
      const bool le_ok = hi_unb || (*ls <= std::get<std::string>(hi_cv));
      if (ge_ok && le_ok) {
        return Logic4::FromU64(1u, 1u, false);
      }
      continue;
    }
    const auto lhs_lv = ConstValueToLogic4(lhs_cur);
    if (!lhs_lv.has_value()) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "incompatible LHS type in 'inside' range", loc));
    }
    std::optional<Logic4> lo_lv;
    if (!lo_unb) {
      lo_lv = ConstValueToLogic4(lo_cv);
      if (!lo_lv.has_value()) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           "incompatible lower bound in 'inside' range", loc));
      }
    }
    std::optional<Logic4> hi_lv;
    if (!hi_unb) {
      hi_lv = ConstValueToLogic4(hi_cv);
      if (!hi_lv.has_value()) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           "incompatible upper bound in 'inside' range", loc));
      }
    }
    const uint32_t eff_w =
        std::max({ctx_w, lhs_lv->Width(), lo_lv.has_value() ? lo_lv->Width() : 0u,
                  hi_lv.has_value() ? hi_lv->Width() : 0u});
    const Logic4 lhs_eff = lhs_lv->Resize(eff_w, ctx_sg);
    Logic4 ge = Logic4::FromU64(1u, 1u, false);
    if (lo_lv.has_value()) {
      ge = EvalConstBinaryLogic(BinaryOp::kGe, lhs_eff, lo_lv->Resize(eff_w, ctx_sg));
    }
    Logic4 le = Logic4::FromU64(1u, 1u, false);
    if (hi_lv.has_value()) {
      le = EvalConstBinaryLogic(BinaryOp::kLe, lhs_eff, hi_lv->Resize(eff_w, ctx_sg));
    }
    const Logic4 in_r = EvalConstBinaryLogic(BinaryOp::kLogAnd, ge, le);
    if (in_r.IsTrue()) {
      return Logic4::FromU64(1u, 1u, false);
    }
    if (in_r.HasUnknown()) {
      saw_unknown = true;
    }
  }
  return saw_unknown ? Bit1Const(Bit4::kX) : Logic4::FromU64(1u, 0u, false);
}

Result<ConstValue> EvalElabInsideExpr(const InsideExpr& node, const ElabScopeEnv& env,
                                      const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                                      SourceLoc loc, ElabScopeEnv* mut_env) {
  if (node.value == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "missing LHS in constant 'inside' expression", loc));
  }
  SV_ASSIGN_OR_RETURN(ConstValue lhs, EvalElabConst(*node.value, env, pkg_envs, std::nullopt,
                                                    std::nullopt, mut_env));
  SV_ASSIGN_OR_RETURN(Logic4 res, EvalElabInsideRanges(lhs, node.ranges, env, pkg_envs, loc,
                                                       mut_env, node.value.get()));
  return ConstValue{std::move(res)};
}

Result<Logic4> EvalElabInsideItem(const ConstValue& lhs, const Expr& item, const ElabScopeEnv& env,
                                  const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                                  SourceLoc loc, ElabScopeEnv* mut_env, const Expr* lhs_expr) {
  if (const auto* ie = std::get_if<InsideExpr>(&item.node); ie != nullptr && ie->value == nullptr) {
    return EvalElabInsideRanges(lhs, ie->ranges, env, pkg_envs, loc, mut_env, lhs_expr);
  }
  bool saw_unknown = false;
  SV_ASSIGN_OR_RETURN(const bool hit, EvalSingleInsideItem(lhs, lhs_expr, item, env, pkg_envs,
                                                           mut_env, saw_unknown));
  if (hit) {
    return Logic4::FromU64(1u, 1u, false);
  }
  return saw_unknown ? Bit1Const(Bit4::kX) : Logic4::FromU64(1u, 0u, false);
}

Result<ConstValue> EvalTypedParamElab(
    const ParamDecl& param, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    const std::function<Result<ResolvedType>(const DataType&)>& resolve_type) {
  const bool has_explicit_type = !param.type.packed_dims.empty() ||
                                 param.type.kind != BaseTypeKind::kLogic || param.type.is_signed ||
                                 param.type.explicit_unsigned;
  std::optional<ResolvedType> target_rt;
  std::optional<uint32_t> ctx_w;
  if (has_explicit_type && param.type.kind != BaseTypeKind::kString &&
      param.type.kind != BaseTypeKind::kReal) {
    if (auto rt = resolve_type(param.type); rt.has_value()) {
      if (rt->kind != BaseTypeKind::kString && rt->kind != BaseTypeKind::kReal) {
        ctx_w = rt->width;
      }
      target_rt = std::move(*rt);
    }
  }
  SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(*param.default_value, env, pkg_envs, ctx_w));
  if (std::holds_alternative<UnboundedConst>(cv)) {
    return cv;
  }
  if (param.type.kind == BaseTypeKind::kString ||
      (target_rt.has_value() && target_rt->kind == BaseTypeKind::kString)) {
    if (const auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
      return ConstValue{UnpackLogic4ToStringElab(*lv)};
    }
    return cv;
  }
  if (param.type.kind == BaseTypeKind::kReal ||
      (target_rt.has_value() && target_rt->kind == BaseTypeKind::kReal)) {
    if (const auto dv = ConstToDoubleTwoState(cv); dv.has_value()) {
      return ConstValue{*dv};
    }
  }
  if (target_rt.has_value()) {
    if (const auto* dv = std::get_if<double>(&cv); dv != nullptr) {
      cv = Logic4::FromI64(target_rt->width, static_cast<int64_t>(std::llround(*dv)),
                           target_rt->is_signed);
    }
    if (const auto* sv = std::get_if<std::string>(&cv); sv != nullptr) {
      cv = PackStringLiteralToLogic4(*sv);
    }
    if (auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
      Logic4 sized = lv->Resize(target_rt->width, lv->IsSigned())
                         .Resize(target_rt->width, target_rt->is_signed);
      if (!target_rt->four_state) {
        sized = sized.ToTwoState();
      }
      cv = std::move(sized);
    }
  }
  return cv;
}

Result<ConstValue> EvalElabConst(const Expr& e, const ElabScopeEnv& env,
                                 const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                                 std::optional<uint32_t> ctx_width, std::optional<bool> ctx_signed,
                                 ElabScopeEnv* mut_env) {
  return std::visit(
      [&](const auto& node) -> Result<ConstValue> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IntLiteralExpr>) {
          Bit4 fb = Bit4::kZero;
          if (IsUnsizedFillRaw(node.raw, fb)) {
            return ConstValue{FillConstBits(ctx_width.value_or(1u), fb, false)};
          }
          auto parsed = Logic4::ParseSvLiteral(node.raw);
          if (!parsed.has_value()) {
            return std::unexpected(Error::Make(
                ErrorCode::kCompile,
                sv::Format("invalid SystemVerilog integer literal '{}'", node.raw), e.loc));
          }
          return ConstValue{std::move(*parsed)};
        } else if constexpr (std::is_same_v<T, RealLiteralExpr>) {
          return ConstValue{node.value};
        } else if constexpr (std::is_same_v<T, TimeLiteralExpr>) {
          // IEEE 1800-2023 §5.8 & §3.14.2: scale time literal to enclosing timeunit and round to
          // enclosing timeprecision.
          const std::string_view raw = node.raw;
          size_t unit_start = raw.size();
          while (unit_start > 0u) {
            const unsigned char ch = static_cast<unsigned char>(raw[unit_start - 1u]);
            if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) {
              --unit_start;
            } else {
              break;
            }
          }
          if (unit_start == 0u || unit_start == raw.size()) {
            return std::unexpected(Error::Make(
                ErrorCode::kCompile,
                sv::Format("invalid SystemVerilog time literal '{}'", node.raw), e.loc));
          }
          const std::string_view num_raw = raw.substr(0u, unit_start);
          const std::string_view unit = raw.substr(unit_start);
          const Timescale ts = env.FindTimescale().value_or(Timescale{});
          int32_t lit_exp = 0;
          if (unit == "s") {
            lit_exp = 0;
          } else if (unit == "ms") {
            lit_exp = -3;
          } else if (unit == "us") {
            lit_exp = -6;
          } else if (unit == "ns") {
            lit_exp = -9;
          } else if (unit == "ps") {
            lit_exp = -12;
          } else if (unit == "fs") {
            lit_exp = -15;
          } else if (unit == "step") {
            lit_exp = ts.precision_exp;
          } else {
            return std::unexpected(Error::Make(
                ErrorCode::kCompile,
                sv::Format("invalid SystemVerilog time literal '{}'", node.raw), e.loc));
          }
          std::string num_clean;
          num_clean.reserve(num_raw.size());
          bool is_plain_uint = true;
          for (const char ch : num_raw) {
            if (ch == '_') {
              continue;
            }
            if (ch < '0' || ch > '9') {
              is_plain_uint = false;
            }
            num_clean.push_back(ch);
          }
          if (num_clean.empty()) {
            return std::unexpected(Error::Make(
                ErrorCode::kCompile,
                sv::Format("invalid SystemVerilog time literal '{}'", node.raw), e.loc));
          }
          if (is_plain_uint && lit_exp >= ts.unit_exp) {
            uint64_t int_val = 0;
            bool ok = true;
            for (const char ch : num_clean) {
              const uint64_t digit = static_cast<uint64_t>(ch - '0');
              if (int_val > (std::numeric_limits<uint64_t>::max() - digit) / 10u) {
                ok = false;
                break;
              }
              int_val = int_val * 10u + digit;
            }
            const int32_t diff = lit_exp - ts.unit_exp;
            if (ok && diff >= 0 && diff <= 18) {
              uint64_t scale = 1u;
              for (int32_t i = 0; i < diff; ++i) {
                scale *= 10u;
              }
              if (int_val <= std::numeric_limits<uint64_t>::max() / scale) {
                return ConstValue{static_cast<double>(int_val * scale)};
              }
            }
          }
          char* end_ptr = nullptr;
          const double val = std::strtod(num_clean.c_str(), &end_ptr);
          if (end_ptr == num_clean.c_str() || *end_ptr != '\0') {
            return std::unexpected(Error::Make(
                ErrorCode::kCompile,
                sv::Format("invalid SystemVerilog time literal '{}'", node.raw), e.loc));
          }
          auto scale_pow10 = [](double v, int32_t exp10) noexcept -> double {
            if (exp10 == 0) {
              return v;
            }
            if (exp10 > 0) {
              return v * std::pow(10.0, static_cast<double>(exp10));
            }
            return v / std::pow(10.0, static_cast<double>(-exp10));
          };
          if (ts.unit_exp >= ts.precision_exp) {
            const double in_prec = scale_pow10(val, lit_exp - ts.precision_exp);
            const double rounded_prec = std::round(in_prec);
            return ConstValue{scale_pow10(rounded_prec, ts.precision_exp - ts.unit_exp)};
          }
          return ConstValue{scale_pow10(val, lit_exp - ts.unit_exp)};
        } else if constexpr (std::is_same_v<T, DollarExpr>) {
          return ConstValue{UnboundedConst{}};
        } else if constexpr (std::is_same_v<T, StringLiteralExpr>) {
          return ConstValue{node.value};
        } else if constexpr (std::is_same_v<T, IdentExpr>) {
          // Built-in IEEE 1800-2023 §9.7 `std::process::state` enum literals (`process::FINISHED`,
          // `std::process::RUNNING`, ...).
          const bool is_std_process_scope =
              (node.package_scope == "process" && node.scope_chain.size() <= 1u) ||
              (node.scope_chain.size() == 2u && node.scope_chain[0].name == "std" &&
               node.scope_chain[1].name == "process");
          if (is_std_process_scope) {
            if (node.name == "FINISHED")
              return ConstValue{Logic4::FromI64(32u, 0, true)};
            if (node.name == "RUNNING")
              return ConstValue{Logic4::FromI64(32u, 1, true)};
            if (node.name == "WAITING")
              return ConstValue{Logic4::FromI64(32u, 2, true)};
            if (node.name == "SUSPENDED")
              return ConstValue{Logic4::FromI64(32u, 3, true)};
            if (node.name == "KILLED")
              return ConstValue{Logic4::FromI64(32u, 4, true)};
          }
          const ElabScopeEnv* lookup =
              ResolveScopedConstEnv(node.package_scope, node.scope_chain, env, pkg_envs);
          if (lookup == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration,
                            sv::Format("unknown constant identifier '{}'", node.name), e.loc));
          }
          for (const ElabScopeEnv* cur = lookup; cur != nullptr; cur = cur->parent) {
            if (!cur->params.empty()) {
              if (const auto pit = cur->params.find(node.name); pit != cur->params.end()) {
                return pit->second;
              }
            }
            if (const auto* r = cur->RareOrNull(); r != nullptr) {
              if (!r->enums.empty()) {
                if (const auto eit = r->enums.find(node.name); eit != r->enums.end()) {
                  return ConstValue{eit->second};
                }
              }
              if (!r->aggregate_params.empty()) {
                if (const auto agit = r->aggregate_params.find(node.name);
                    agit != r->aggregate_params.end()) {
                  if (auto scalar = ToConstValue(agit->second); scalar.has_value()) {
                    return std::move(*scalar);
                  }
                }
              }
            }
          }
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration,
                          sv::Format("unknown constant identifier '{}'", node.name), e.loc)
                  .WithSuggestions(SuggestConstIdent(node.name, *lookup)));
        } else if constexpr (std::is_same_v<T, MemberExpr>) {
          SV_ASSIGN_OR_RETURN(AggregateConstValue agg,
                              EvalElabAggregateConst(e, env, pkg_envs, nullptr, nullptr, mut_env));
          if (auto scalar = ToConstValue(agg); scalar.has_value()) {
            return std::move(*scalar);
          }
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              sv::Format("member select '.{}' evaluated to a non-scalar aggregate", node.member),
              e.loc));
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          if (node.op == UnaryOp::kPreInc || node.op == UnaryOp::kPostInc ||
              node.op == UnaryOp::kPreDec || node.op == UnaryOp::kPostDec) {
            if (mut_env == nullptr || node.operand == nullptr) {
              return std::unexpected(Error::Make(
                  ErrorCode::kElaboration,
                  "increment/decrement is only allowed on mutable variables in constant functions",
                  e.loc));
            }
            SV_ASSIGN_OR_RETURN(
                Logic4 val, EvalConstIncDecElab(node.op, *node.operand, *mut_env, pkg_envs, e.loc));
            return ConstValue{std::move(val)};
          }
          const bool ctx_det = (node.op == UnaryOp::kPlus || node.op == UnaryOp::kMinus ||
                                node.op == UnaryOp::kBitNot);
          if (ctx_det) {
            const ConstTypeInfo oi = InferConstType(*node.operand, env, pkg_envs);
            const uint32_t w = std::max(ctx_width.value_or(0u), oi.width);
            const bool sg = ctx_signed.value_or(oi.is_signed);
            SV_ASSIGN_OR_RETURN(ConstValue ov,
                                EvalElabConst(*node.operand, env, pkg_envs, w, sg, mut_env));
            if (const auto* dv = std::get_if<double>(&ov);
                dv != nullptr && (node.op == UnaryOp::kPlus || node.op == UnaryOp::kMinus)) {
              return ConstValue{node.op == UnaryOp::kMinus ? -(*dv) : *dv};
            }
            SV_ASSIGN_OR_RETURN(Logic4 v, ExpectLogicConst(std::move(ov), e.loc));
            const uint32_t eff_w = std::max(w, v.Width());
            return ConstValue{EvalConstUnaryLogic(node.op, v.Resize(eff_w, sg))};
          }
          SV_ASSIGN_OR_RETURN(
              Logic4 v, ExpectLogicConst(EvalElabConst(*node.operand, env, pkg_envs, std::nullopt,
                                                       std::nullopt, mut_env),
                                         e.loc));
          return ConstValue{EvalConstUnaryLogic(node.op, v)};
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          // IEEE 1800-2023 §6.23 semantic type equality: `type(x) == type(y)` / `!=` / `===` /
          // `!==`.
          if (node.lhs != nullptr && node.rhs != nullptr &&
              (node.op == BinaryOp::kEq || node.op == BinaryOp::kCaseEq ||
               node.op == BinaryOp::kNeq || node.op == BinaryOp::kCaseNeq)) {
            const auto* ltop = std::get_if<TypeOpExpr>(&node.lhs->node);
            const auto* rtop = std::get_if<TypeOpExpr>(&node.rhs->node);
            if (ltop != nullptr && rtop != nullptr) {
              SV_ASSIGN_OR_RETURN(const ResolvedType lt, ResolveTypeOpElab(*ltop, env, pkg_envs));
              SV_ASSIGN_OR_RETURN(const ResolvedType rt, ResolveTypeOpElab(*rtop, env, pkg_envs));
              const bool eq = AreTypesMatchingElab(lt, rt);
              const bool res =
                  (node.op == BinaryOp::kEq || node.op == BinaryOp::kCaseEq) ? eq : !eq;
              return ConstValue{Logic4::FromU64(1u, res ? 1u : 0u, false)};
            }
          }
          const bool is_logical = (node.op == BinaryOp::kLogAnd || node.op == BinaryOp::kLogOr ||
                                   node.op == BinaryOp::kImplies || node.op == BinaryOp::kIff);
          const bool is_cmp = (node.op == BinaryOp::kEq || node.op == BinaryOp::kNeq ||
                               node.op == BinaryOp::kCaseEq || node.op == BinaryOp::kCaseNeq ||
                               node.op == BinaryOp::kWildEq || node.op == BinaryOp::kWildNeq ||
                               node.op == BinaryOp::kLt || node.op == BinaryOp::kLe ||
                               node.op == BinaryOp::kGt || node.op == BinaryOp::kGe);
          const bool is_shift = (node.op == BinaryOp::kShl || node.op == BinaryOp::kShr ||
                                 node.op == BinaryOp::kAShl || node.op == BinaryOp::kAShr);
          if (is_logical) {
            SV_ASSIGN_OR_RETURN(
                Logic4 a, ExpectLogicConst(EvalElabConst(*node.lhs, env, pkg_envs, std::nullopt,
                                                         std::nullopt, mut_env),
                                           e.loc));
            SV_ASSIGN_OR_RETURN(
                Logic4 b, ExpectLogicConst(EvalElabConst(*node.rhs, env, pkg_envs, std::nullopt,
                                                         std::nullopt, mut_env),
                                           e.loc));
            return ConstValue{EvalConstBinaryLogic(node.op, a, b)};
          }
          if (is_shift) {
            const ConstTypeInfo li = InferConstType(*node.lhs, env, pkg_envs);
            const uint32_t w = std::max(ctx_width.value_or(0u), li.width);
            const bool sg = ctx_signed.value_or(li.is_signed);
            SV_ASSIGN_OR_RETURN(
                Logic4 a,
                ExpectLogicConst(EvalElabConst(*node.lhs, env, pkg_envs, w, sg, mut_env), e.loc));
            SV_ASSIGN_OR_RETURN(
                Logic4 b, ExpectLogicConst(EvalElabConst(*node.rhs, env, pkg_envs, std::nullopt,
                                                         std::nullopt, mut_env),
                                           e.loc));
            const uint32_t eff_w = std::max(w, a.Width());
            return ConstValue{EvalConstBinaryLogic(node.op, a.Resize(eff_w, sg), b)};
          }
          if (node.op == BinaryOp::kPow) {
            const ConstTypeInfo li = InferConstType(*node.lhs, env, pkg_envs);
            const uint32_t w = std::max(ctx_width.value_or(0u), li.width);
            const bool sg = ctx_signed.value_or(li.is_signed);
            SV_ASSIGN_OR_RETURN(ConstValue lhs_cv,
                                EvalElabConst(*node.lhs, env, pkg_envs, w, sg, mut_env));
            SV_ASSIGN_OR_RETURN(
                ConstValue rhs_cv,
                EvalElabConst(*node.rhs, env, pkg_envs, std::nullopt, std::nullopt, mut_env));
            if (std::holds_alternative<double>(lhs_cv) || std::holds_alternative<double>(rhs_cv)) {
              const auto la = ConstToDoubleTwoState(lhs_cv);
              const auto rb = ConstToDoubleTwoState(rhs_cv);
              if (la.has_value() && rb.has_value()) {
                return ConstValue{std::pow(*la, *rb)};
              }
            }
            SV_ASSIGN_OR_RETURN(Logic4 a, ExpectLogicConst(std::move(lhs_cv), e.loc));
            SV_ASSIGN_OR_RETURN(Logic4 b, ExpectLogicConst(std::move(rhs_cv), e.loc));
            const uint32_t eff_w = std::max(w, a.Width());
            return ConstValue{EvalConstBinaryLogic(node.op, a.Resize(eff_w, sg), b)};
          }
          const ConstTypeInfo li = InferConstType(*node.lhs, env, pkg_envs);
          const ConstTypeInfo ri = InferConstType(*node.rhs, env, pkg_envs);
          const uint32_t w = is_cmp ? std::max(li.width, ri.width)
                                    : std::max({ctx_width.value_or(0u), li.width, ri.width});
          const bool sg = is_cmp ? (li.is_signed && ri.is_signed)
                                 : ctx_signed.value_or(li.is_signed && ri.is_signed);
          SV_ASSIGN_OR_RETURN(ConstValue lhs_cv,
                              EvalElabConst(*node.lhs, env, pkg_envs, w, sg, mut_env));
          SV_ASSIGN_OR_RETURN(ConstValue rhs_cv,
                              EvalElabConst(*node.rhs, env, pkg_envs, w, sg, mut_env));
          if (std::holds_alternative<double>(lhs_cv) || std::holds_alternative<double>(rhs_cv)) {
            const auto la = ConstToDoubleTwoState(lhs_cv);
            const auto rb = ConstToDoubleTwoState(rhs_cv);
            if (la.has_value() && rb.has_value()) {
              switch (node.op) {
                case BinaryOp::kAdd:
                  return ConstValue{*la + *rb};
                case BinaryOp::kSub:
                  return ConstValue{*la - *rb};
                case BinaryOp::kMul:
                  return ConstValue{*la * *rb};
                case BinaryOp::kDiv:
                  return ConstValue{*rb != 0.0 ? (*la / *rb) : 0.0};
                case BinaryOp::kPow:
                  return ConstValue{std::pow(*la, *rb)};
                case BinaryOp::kEq:
                case BinaryOp::kCaseEq:
                case BinaryOp::kWildEq:
                  return ConstValue{Logic4::FromU64(1u, (*la == *rb) ? 1u : 0u, false)};
                case BinaryOp::kNeq:
                case BinaryOp::kCaseNeq:
                case BinaryOp::kWildNeq:
                  return ConstValue{Logic4::FromU64(1u, (*la != *rb) ? 1u : 0u, false)};
                case BinaryOp::kLt:
                  return ConstValue{Logic4::FromU64(1u, (*la < *rb) ? 1u : 0u, false)};
                case BinaryOp::kLe:
                  return ConstValue{Logic4::FromU64(1u, (*la <= *rb) ? 1u : 0u, false)};
                case BinaryOp::kGt:
                  return ConstValue{Logic4::FromU64(1u, (*la > *rb) ? 1u : 0u, false)};
                case BinaryOp::kGe:
                  return ConstValue{Logic4::FromU64(1u, (*la >= *rb) ? 1u : 0u, false)};
                default:
                  break;
              }
            }
          }
          if (is_cmp) {
            const auto* ls = std::get_if<std::string>(&lhs_cv);
            const auto* rs = std::get_if<std::string>(&rhs_cv);
            if (ls != nullptr && rs != nullptr) {
              bool res = false;
              switch (node.op) {
                case BinaryOp::kEq:
                case BinaryOp::kCaseEq:
                case BinaryOp::kWildEq:
                  res = (*ls == *rs);
                  break;
                case BinaryOp::kNeq:
                case BinaryOp::kCaseNeq:
                case BinaryOp::kWildNeq:
                  res = (*ls != *rs);
                  break;
                case BinaryOp::kLt:
                  res = (*ls < *rs);
                  break;
                case BinaryOp::kLe:
                  res = (*ls <= *rs);
                  break;
                case BinaryOp::kGt:
                  res = (*ls > *rs);
                  break;
                case BinaryOp::kGe:
                  res = (*ls >= *rs);
                  break;
                default:
                  break;
              }
              return ConstValue{Logic4::FromU64(1u, res ? 1u : 0u, false)};
            }
          }
          SV_ASSIGN_OR_RETURN(Logic4 a, ExpectLogicConst(std::move(lhs_cv), e.loc));
          SV_ASSIGN_OR_RETURN(Logic4 b, ExpectLogicConst(std::move(rhs_cv), e.loc));
          const uint32_t eff_w = std::max({w, a.Width(), b.Width()});
          return ConstValue{
              EvalConstBinaryLogic(node.op, a.Resize(eff_w, sg), b.Resize(eff_w, sg))};
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          SV_ASSIGN_OR_RETURN(
              Logic4 c, ExpectLogicConst(EvalElabConst(*node.cond, env, pkg_envs, std::nullopt,
                                                       std::nullopt, mut_env),
                                         e.loc));
          const ConstTypeInfo ti = InferConstType(*node.then_expr, env, pkg_envs);
          const ConstTypeInfo ei = InferConstType(*node.else_expr, env, pkg_envs);
          const uint32_t w = std::max({ctx_width.value_or(0u), ti.width, ei.width});
          const bool sg = ctx_signed.value_or(ti.is_signed && ei.is_signed);
          if (c.IsTrue() || c.IsKnown()) {
            SV_ASSIGN_OR_RETURN(ConstValue res,
                                EvalElabConst(c.IsTrue() ? *node.then_expr : *node.else_expr, env,
                                              pkg_envs, w, sg, mut_env));
            if (auto* lv = std::get_if<Logic4>(&res); lv != nullptr) {
              *lv = lv->Resize(std::max(w, lv->Width()), sg);
            }
            return res;
          }
          SV_ASSIGN_OR_RETURN(
              Logic4 tv,
              ExpectLogicConst(EvalElabConst(*node.then_expr, env, pkg_envs, w, sg), e.loc));
          SV_ASSIGN_OR_RETURN(
              Logic4 ev,
              ExpectLogicConst(EvalElabConst(*node.else_expr, env, pkg_envs, w, sg), e.loc));
          const uint32_t eff_w = std::max({w, tv.Width(), ev.Width()});
          const Logic4 st = tv.Resize(eff_w, sg);
          const Logic4 se = ev.Resize(eff_w, sg);
          Logic4 out(eff_w, sg);
          for (uint32_t b = 0; b < eff_w; ++b) {
            const Bit4 bt = st.Bit(b);
            const Bit4 be = se.Bit(b);
            out.SetBit(b, (bt == be && (bt == Bit4::kZero || bt == Bit4::kOne)) ? bt : Bit4::kX);
          }
          return ConstValue{std::move(out)};
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          std::vector<std::pair<const Expr*, ConstValue>> evals;
          evals.reserve(node.elements.size());
          for (const ExprPtr& el : node.elements) {
            if (const auto* rep = std::get_if<ReplicateExpr>(&el->node); rep != nullptr) {
              if (rep->count == nullptr) {
                return std::unexpected(Error::Make(
                    ErrorCode::kElaboration, "missing replication count expression", el->loc));
              }
              SV_ASSIGN_OR_RETURN(const int64_t cnt, EvalElabConstI64(*rep->count, env, pkg_envs));
              if (cnt < 0) {
                return std::unexpected(Error::Make(
                    ErrorCode::kElaboration,
                    sv::Format("negative replication multiplier {} is illegal (IEEE 1800-2023 "
                               "§11.4.12.1)",
                               cnt),
                    el->loc));
              }
              if (cnt == 0) {
                continue;
              }
            }
            SV_ASSIGN_OR_RETURN(ConstValue ev, EvalElabConst(*el, env, pkg_envs, std::nullopt,
                                                             std::nullopt, mut_env));
            evals.emplace_back(el.get(), std::move(ev));
          }
          // IEEE 1800-2023 §6.16 Table 6-9: string concatenation when all operands evaluate to
          // strings and at least one is a non-literal `string` expression.
          bool all_strings = !evals.empty();
          bool has_non_literal_string = false;
          for (const auto& [el_ptr, cv] : evals) {
            if (std::holds_alternative<std::string>(cv)) {
              if (!std::holds_alternative<StringLiteralExpr>(el_ptr->node)) {
                has_non_literal_string = true;
              }
            } else {
              all_strings = false;
              break;
            }
          }
          if (all_strings && has_non_literal_string) {
            std::string joined;
            for (const auto& [_, cv] : evals) {
              joined += std::get<std::string>(cv);
            }
            return ConstValue{std::move(joined)};
          }
          std::vector<Logic4> parts;
          parts.reserve(evals.size());
          uint32_t total_w = 0;
          for (auto& [el_ptr, cv] : evals) {
            SV_ASSIGN_OR_RETURN(Logic4 pv,
                                ExpectLogicConst(Result<ConstValue>{std::move(cv)}, el_ptr->loc));
            total_w += pv.Width();
            parts.push_back(std::move(pv));
          }
          Logic4 out(std::max<uint32_t>(1u, total_w), false);
          uint32_t cursor = total_w;
          for (const Logic4& pv : parts) {
            cursor -= pv.Width();
            for (uint32_t b = 0; b < pv.Width(); ++b) {
              out.SetBit(cursor + b, pv.Bit(b));
            }
          }
          return ConstValue{std::move(out)};
        } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
          if (node.count == nullptr) {
            return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                               "missing replication count expression", e.loc));
          }
          SV_ASSIGN_OR_RETURN(const int64_t cnt, EvalElabConstI64(*node.count, env, pkg_envs));
          if (cnt < 0) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration,
                sv::Format("negative replication multiplier {} is illegal (IEEE 1800-2023 "
                           "§11.4.12.1)",
                           cnt),
                e.loc));
          }
          constexpr uint64_t kMaxReplicateBits = 1u << 20u;
          std::vector<std::pair<const Expr*, ConstValue>> evals;
          evals.reserve(node.elements.size());
          for (const ExprPtr& el : node.elements) {
            if (el == nullptr) {
              continue;
            }
            SV_ASSIGN_OR_RETURN(ConstValue ev, EvalElabConst(*el, env, pkg_envs, std::nullopt,
                                                             std::nullopt, mut_env));
            evals.emplace_back(el.get(), std::move(ev));
          }
          bool all_strings = !evals.empty();
          bool has_non_literal_string = false;
          for (const auto& [el_ptr, cv] : evals) {
            if (std::holds_alternative<std::string>(cv)) {
              if (!std::holds_alternative<StringLiteralExpr>(el_ptr->node)) {
                has_non_literal_string = true;
              }
            } else {
              all_strings = false;
              break;
            }
          }
          const auto n = static_cast<uint64_t>(cnt);
          if (all_strings && has_non_literal_string) {
            std::string unit_str;
            for (const auto& [_, cv] : evals) {
              unit_str += std::get<std::string>(cv);
            }
            if (n == 0u || unit_str.empty()) {
              return ConstValue{std::string{}};
            }
            if (n > (kMaxReplicateBits / 8u) / unit_str.size()) {
              return std::unexpected(Error::Make(
                  ErrorCode::kInvalidWidth,
                  sv::Format("constant string replication length ({} * {}) exceeds maximum", n,
                             unit_str.size()),
                  e.loc));
            }
            std::string out_str;
            out_str.reserve(unit_str.size() * static_cast<size_t>(n));
            for (uint64_t rep = 0; rep < n; ++rep) {
              out_str += unit_str;
            }
            return ConstValue{std::move(out_str)};
          }
          std::vector<Logic4> parts;
          parts.reserve(evals.size());
          uint64_t unit_w = 0;
          for (auto& [el_ptr, cv] : evals) {
            SV_ASSIGN_OR_RETURN(Logic4 pv,
                                ExpectLogicConst(Result<ConstValue>{std::move(cv)}, el_ptr->loc));
            unit_w += pv.Width();
            if (unit_w > kMaxReplicateBits) {
              return std::unexpected(Error::Make(ErrorCode::kInvalidWidth,
                                                 "constant replication inner width exceeds maximum",
                                                 e.loc));
            }
            parts.push_back(std::move(pv));
          }
          if (unit_w > 0u && n > kMaxReplicateBits / unit_w) {
            return std::unexpected(Error::Make(
                ErrorCode::kInvalidWidth,
                sv::Format("constant replication width ({} * {}) exceeds maximum", n, unit_w),
                e.loc));
          }
          const auto prod_w = static_cast<uint32_t>(unit_w * n);
          const uint32_t total_w = std::max<uint32_t>(1u, prod_w);
          Logic4 out(total_w, false);
          if (prod_w == 0u || parts.empty()) {
            return ConstValue{std::move(out)};
          }
          uint32_t cursor = prod_w;
          for (uint32_t rep = 0; rep < static_cast<uint32_t>(n); ++rep) {
            for (const Logic4& pv : parts) {
              cursor -= pv.Width();
              for (uint32_t b = 0; b < pv.Width(); ++b) {
                out.SetBit(cursor + b, pv.Bit(b));
              }
            }
          }
          return ConstValue{std::move(out)};
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          SV_ASSIGN_OR_RETURN(AggregateConstValue elem,
                              EvalElabAggregateConst(e, env, pkg_envs, nullptr, nullptr, mut_env));
          if (auto scalar = ToConstValue(elem); scalar.has_value()) {
            return std::move(*scalar);
          }
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration,
                          "array/map index expression evaluated to a non-scalar aggregate", e.loc));
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          if (auto pslice =
                  TryResolvePackedSlice(e, env, pkg_envs, /*require_value=*/true, mut_env);
              pslice.has_value() && pslice->value != nullptr) {
            return ConstValue{ExtractPackedBitsSigned(
                *pslice->value, pslice->bit_lsb, pslice->width, pslice->is_signed, pslice->oob)};
          }
          SV_ASSIGN_OR_RETURN(Logic4 base,
                              ExpectLogicConst(EvalElabConst(*node.base, env, pkg_envs), e.loc));
          int64_t lsb = 0;
          uint32_t width = 1;
          if (node.kind == SliceKind::kConstRange) {
            SV_ASSIGN_OR_RETURN(const int64_t hi, EvalElabConstI64(*node.lhs, env, pkg_envs));
            SV_ASSIGN_OR_RETURN(const int64_t lo, EvalElabConstI64(*node.rhs, env, pkg_envs));
            const auto span_opt = sv::base::CheckedRangeSpan(hi, lo);
            if (!span_opt.has_value()) {
              return std::unexpected(
                  Error::Make(ErrorCode::kInvalidWidth, "slice range exceeds maximum width"));
            }
            width = *span_opt;
            lsb = std::min(hi, lo);
          } else {
            SV_ASSIGN_OR_RETURN(const int64_t start, EvalElabConstI64(*node.lhs, env, pkg_envs));
            SV_ASSIGN_OR_RETURN(const int64_t w_i64, EvalElabConstI64(*node.rhs, env, pkg_envs));
            width = static_cast<uint32_t>(std::max<int64_t>(1, w_i64));
            lsb = (node.kind == SliceKind::kIndexedMinus)
                      ? (start - static_cast<int64_t>(width) + 1)
                      : start;
          }
          Logic4 out(width, false);
          for (uint32_t i = 0; i < width; ++i) {
            const int64_t bit = lsb + static_cast<int64_t>(i);
            out.SetBit(i, (bit < 0 || std::cmp_greater_equal(bit, base.Width()))
                              ? Bit4::kX
                              : base.Bit(static_cast<uint32_t>(bit)));
          }
          return ConstValue{std::move(out)};
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          if (const auto* id = std::get_if<IdentExpr>(&node.callee->node); id != nullptr) {
            if (id->name == "$signed" && node.args.size() == 1) {
              SV_ASSIGN_OR_RETURN(
                  Logic4 v, ExpectLogicConst(EvalElabConst(*node.args[0], env, pkg_envs), e.loc));
              return ConstValue{v.Resize(v.Width(), true)};
            }
            if (id->name == "$unsigned" && node.args.size() == 1) {
              SV_ASSIGN_OR_RETURN(
                  Logic4 v, ExpectLogicConst(EvalElabConst(*node.args[0], env, pkg_envs), e.loc));
              return ConstValue{v.Resize(v.Width(), false)};
            }
            if (id->name == "$isunbounded" && node.args.size() == 1 && node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(*node.args[0], env, pkg_envs));
              return ConstValue{
                  Logic4::FromU64(1, std::holds_alternative<UnboundedConst>(cv) ? 1u : 0u, false)};
            }
            if (id->name == "$rtoi" && node.args.size() == 1 && node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(*node.args[0], env, pkg_envs));
              const double dv = ConstToDoubleTwoState(cv).value_or(0.0);
              return ConstValue{Logic4::FromI64(32, static_cast<int64_t>(dv), true)};
            }
            if (id->name == "$itor" && node.args.size() == 1 && node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(*node.args[0], env, pkg_envs));
              return ConstValue{ConstToDoubleTwoState(cv).value_or(0.0)};
            }
            if (id->name == "$realtobits" && node.args.size() == 1 && node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(*node.args[0], env, pkg_envs));
              const double dv = ConstToDoubleTwoState(cv).value_or(0.0);
              return ConstValue{Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false)};
            }
            if (id->name == "$bitstoreal" && node.args.size() == 1 && node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(
                  Logic4 v, ExpectLogicConst(EvalElabConst(*node.args[0], env, pkg_envs), e.loc));
              return ConstValue{std::bit_cast<double>(v.Resize(64, false).ToU64().value_or(0))};
            }
            if (id->name == "$shortrealtobits" && node.args.size() == 1 &&
                node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(*node.args[0], env, pkg_envs));
              const auto fv = static_cast<float>(ConstToDoubleTwoState(cv).value_or(0.0));
              return ConstValue{Logic4::FromU64(32, std::bit_cast<uint32_t>(fv), false)};
            }
            if (id->name == "$bitstoshortreal" && node.args.size() == 1 &&
                node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(
                  Logic4 v, ExpectLogicConst(EvalElabConst(*node.args[0], env, pkg_envs), e.loc));
              const auto bits = static_cast<uint32_t>(v.Resize(32, false).ToU64().value_or(0));
              return ConstValue{static_cast<double>(std::bit_cast<float>(bits))};
            }
            // IEEE 1800-2023 §20.8.2 Real math system functions in constant expressions.
            if (node.args.size() == 1 && node.args[0] != nullptr &&
                (id->name == "$sin" || id->name == "$cos" || id->name == "$tan" ||
                 id->name == "$asin" || id->name == "$acos" || id->name == "$atan" ||
                 id->name == "$sinh" || id->name == "$cosh" || id->name == "$tanh" ||
                 id->name == "$asinh" || id->name == "$acosh" || id->name == "$atanh" ||
                 id->name == "$exp" || id->name == "$ln" || id->name == "$log10" ||
                 id->name == "$sqrt" || id->name == "$floor" || id->name == "$ceil")) {
              SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(*node.args[0], env, pkg_envs));
              const double x = ConstToDoubleTwoState(cv).value_or(0.0);
              double out = 0.0;
              if (id->name == "$sin")
                out = std::sin(x);
              else if (id->name == "$cos")
                out = std::cos(x);
              else if (id->name == "$tan")
                out = std::tan(x);
              else if (id->name == "$asin")
                out = std::asin(x);
              else if (id->name == "$acos")
                out = std::acos(x);
              else if (id->name == "$atan")
                out = std::atan(x);
              else if (id->name == "$sinh")
                out = std::sinh(x);
              else if (id->name == "$cosh")
                out = std::cosh(x);
              else if (id->name == "$tanh")
                out = std::tanh(x);
              else if (id->name == "$asinh")
                out = std::asinh(x);
              else if (id->name == "$acosh")
                out = std::acosh(x);
              else if (id->name == "$atanh")
                out = std::atanh(x);
              else if (id->name == "$exp")
                out = std::exp(x);
              else if (id->name == "$ln")
                out = std::log(x);
              else if (id->name == "$log10")
                out = std::log10(x);
              else if (id->name == "$sqrt")
                out = std::sqrt(x);
              else if (id->name == "$floor")
                out = std::floor(x);
              else if (id->name == "$ceil")
                out = std::ceil(x);
              return ConstValue{out};
            }
            if (node.args.size() == 2 && node.args[0] != nullptr && node.args[1] != nullptr &&
                (id->name == "$pow" || id->name == "$atan2" || id->name == "$hypot")) {
              SV_ASSIGN_OR_RETURN(ConstValue cv0, EvalElabConst(*node.args[0], env, pkg_envs));
              SV_ASSIGN_OR_RETURN(ConstValue cv1, EvalElabConst(*node.args[1], env, pkg_envs));
              const double a = ConstToDoubleTwoState(cv0).value_or(0.0);
              const double b = ConstToDoubleTwoState(cv1).value_or(0.0);
              if (id->name == "$pow")
                return ConstValue{std::pow(a, b)};
              if (id->name == "$atan2")
                return ConstValue{std::atan2(a, b)};
              return ConstValue{std::hypot(a, b)};
            }
            if (id->name == "$clog2" && node.args.size() == 1) {
              SV_ASSIGN_OR_RETURN(const int64_t v, EvalElabConstI64(*node.args[0], env, pkg_envs));
              const uint32_t res = (v <= 1) ? 0u : Clog2U64(static_cast<uint64_t>(v));
              return ConstValue{Logic4::FromU64(32, res, true)};
            }
            // IEEE 1800-2023 §20.9 bit-vector system functions in constant expressions.
            if (id->name == "$countones" && node.args.size() == 1 && node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(
                  Logic4 v, ExpectLogicConst(EvalElabConst(*node.args[0], env, pkg_envs), e.loc));
              uint64_t ones = 0;
              for (uint32_t b = 0; b < v.Width(); ++b) {
                if (v.Bit(b) == Bit4::kOne) {
                  ++ones;
                }
              }
              return ConstValue{Logic4::FromU64(32, ones, true)};
            }
            if (id->name == "$countbits" && node.args.size() >= 2 && node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(
                  Logic4 v, ExpectLogicConst(EvalElabConst(*node.args[0], env, pkg_envs), e.loc));
              std::vector<Bit4> targets;
              targets.reserve(node.args.size() - 1u);
              for (size_t ai = 1; ai < node.args.size(); ++ai) {
                if (node.args[ai] == nullptr) {
                  continue;
                }
                SV_ASSIGN_OR_RETURN(
                    Logic4 cb,
                    ExpectLogicConst(EvalElabConst(*node.args[ai], env, pkg_envs), e.loc));
                targets.push_back(cb.Width() > 0 ? cb.Bit(0) : Bit4::kZero);
              }
              uint64_t matched = 0;
              for (uint32_t b = 0; b < v.Width(); ++b) {
                const Bit4 bit = v.Bit(b);
                if (std::ranges::find(targets, bit) != targets.end()) {
                  ++matched;
                }
              }
              return ConstValue{Logic4::FromU64(32, matched, true)};
            }
            if ((id->name == "$onehot" || id->name == "$onehot0") && node.args.size() == 1 &&
                node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(
                  Logic4 v, ExpectLogicConst(EvalElabConst(*node.args[0], env, pkg_envs), e.loc));
              uint64_t ones = 0;
              for (uint32_t b = 0; b < v.Width(); ++b) {
                if (v.Bit(b) == Bit4::kOne) {
                  ++ones;
                }
              }
              const bool ok = (id->name == "$onehot") ? (ones == 1u) : (ones <= 1u);
              return ConstValue{Logic4::FromU64(1, ok ? 1u : 0u, false)};
            }
            if (id->name == "$isunknown" && node.args.size() == 1 && node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(
                  Logic4 v, ExpectLogicConst(EvalElabConst(*node.args[0], env, pkg_envs), e.loc));
              return ConstValue{Logic4::FromU64(1, !v.IsKnown() ? 1u : 0u, false)};
            }
            // IEEE 1800-2023 §20.6.1 `$typename(type_or_expr)` constant evaluation.
            if (id->name == "$typename" && node.args.size() == 1 && node.args[0] != nullptr) {
              if (const auto* ta = std::get_if<TypeArgExpr>(&node.args[0]->node);
                  ta != nullptr && ta->type != nullptr) {
                SV_ASSIGN_OR_RETURN(ResolvedType rt, ResolveDataTypeElab(*ta->type, env, pkg_envs));
                return ConstValue{FormatResolvedType(rt)};
              }
              if (const auto* tid = std::get_if<IdentExpr>(&node.args[0]->node); tid != nullptr) {
                const ElabScopeEnv* lookup = &env;
                if (!tid->package_scope.empty()) {
                  if (const auto pit = pkg_envs.find(tid->package_scope); pit != pkg_envs.end()) {
                    lookup = &pit->second;
                  }
                }
                if (const ResolvedType* tv = lookup->FindTypedef(tid->name); tv != nullptr) {
                  return ConstValue{FormatResolvedType(*tv)};
                }
              }
              const ResolvedType rt = InferExprResolvedTypeElab(*node.args[0], env, pkg_envs);
              return ConstValue{FormatResolvedType(rt)};
            }
            if (id->name == "$low" || id->name == "$high" || id->name == "$left" ||
                id->name == "$right" || id->name == "$size" || id->name == "$dimensions" ||
                id->name == "$unpacked_dimensions" || id->name == "$increment") {
              const bool is_dim_count =
                  (id->name == "$dimensions" || id->name == "$unpacked_dimensions");
              const bool arity_ok = is_dim_count
                                        ? (node.args.size() == 1u && node.args[0] != nullptr)
                                        : (node.args.size() >= 1u && node.args.size() <= 2u &&
                                           node.args[0] != nullptr &&
                                           (node.args.size() == 1u || node.args[1] != nullptr));
              if (!arity_ok) {
                return std::unexpected(
                    Error::Make(ErrorCode::kElaboration,
                                sv::Format("invalid argument count ({}) for array query '{}'",
                                           node.args.size(), id->name),
                                e.loc));
              }
              std::vector<ArrayQueryDim> dims;
              size_t unpacked_count = 0u;
              SV_RETURN_IF_ERROR(CollectArrayQueryDims(*node.args[0], env, pkg_envs, mut_env, dims,
                                                       unpacked_count));
              if (id->name == "$dimensions") {
                return ConstValue{Logic4::FromI64(32u, static_cast<int64_t>(dims.size()), true)};
              }
              if (id->name == "$unpacked_dimensions") {
                return ConstValue{Logic4::FromI64(32u, static_cast<int64_t>(unpacked_count), true)};
              }
              int64_t dim = 1;
              if (node.args.size() == 2u) {
                SV_ASSIGN_OR_RETURN(ConstValue dim_cv,
                                    EvalElabConst(*node.args[1], env, pkg_envs, std::nullopt,
                                                  std::nullopt, mut_env));
                SV_ASSIGN_OR_RETURN(Logic4 dim_lv,
                                    ExpectLogicConst(std::move(dim_cv), node.args[1]->loc));
                if (!dim_lv.IsKnown()) {
                  return ConstValue{Logic4::AllX(32u, true)};
                }
                const auto wide = dim_lv.Resize(64, dim_lv.IsSigned()).ToU64();
                if (!wide.has_value()) {
                  return ConstValue{Logic4::AllX(32u, true)};
                }
                dim = static_cast<int64_t>(*wide);
              }
              if (dim < 1 || static_cast<size_t>(dim) > dims.size()) {
                return ConstValue{Logic4::AllX(32u, true)};
              }
              const ArrayQueryDim& d = dims[static_cast<size_t>(dim - 1)];
              if (d.is_assoc) {
                if (id->name == "$size") {
                  return ConstValue{Logic4::FromI64(32u, d.size, true)};
                }
                return ConstValue{Logic4::AllX(32u, true)};
              }
              int64_t ans = 0;
              if (id->name == "$size") {
                ans = d.size;
              } else if (d.is_variable && d.size == 0) {
                ans = (id->name == "$left" || id->name == "$low") ? 0 : -1;
              } else if (id->name == "$left") {
                ans = d.left;
              } else if (id->name == "$right") {
                ans = d.right;
              } else if (id->name == "$low") {
                ans = std::min(d.left, d.right);
              } else if (id->name == "$high") {
                ans = std::max(d.left, d.right);
              } else {
                ans = (d.left >= d.right) ? 1 : -1;
              }
              return ConstValue{Logic4::FromI64(32u, ans, true)};
            }
            if (id->name == "$bits" && node.args.size() == 1 && node.args[0] != nullptr) {
              if (const auto* ta = std::get_if<TypeArgExpr>(&node.args[0]->node);
                  ta != nullptr && ta->type != nullptr) {
                SV_ASSIGN_OR_RETURN(const uint32_t w,
                                    EvalTypeBitWidthElab(*ta->type, env, pkg_envs));
                return ConstValue{Logic4::FromU64(32, w, true)};
              }
              if (const auto* tid = std::get_if<IdentExpr>(&node.args[0]->node); tid != nullptr) {
                const ElabScopeEnv* lookup =
                    ResolveScopedConstEnv(tid->package_scope, tid->scope_chain, env, pkg_envs);
                for (const ElabScopeEnv* cur = lookup; cur != nullptr; cur = cur->parent) {
                  const auto* r = cur->RareOrNull();
                  if (r != nullptr) {
                    if ((!r->var_types.empty() && r->var_types.contains(tid->name)) ||
                        (!r->array_params.empty() && r->array_params.contains(tid->name)) ||
                        (!r->aggregate_params.empty() && r->aggregate_params.contains(tid->name))) {
                      break;
                    }
                    if (!r->typedefs.empty()) {
                      if (const auto tit = r->typedefs.find(tid->name); tit != r->typedefs.end()) {
                        uint64_t total_bits = tit->second.width;
                        for (const ResolvedUnpackedDim& ud : tit->second.unpacked_dims) {
                          if ((ud.kind == RangeDim::Kind::kRange ||
                               ud.kind == RangeDim::Kind::kSize) &&
                              ud.count > 0u) {
                            if (total_bits <= std::numeric_limits<uint64_t>::max() / ud.count) {
                              total_bits *= ud.count;
                            }
                          }
                        }
                        return ConstValue{Logic4::FromU64(32, total_bits, true)};
                      }
                    }
                  }
                  if (!cur->params.empty()) {
                    if (const auto pit2 = cur->params.find(tid->name); pit2 != cur->params.end()) {
                      if (const auto* lv = std::get_if<Logic4>(&pit2->second); lv != nullptr) {
                        return ConstValue{Logic4::FromU64(32, lv->Width(), true)};
                      }
                      break;
                    }
                  }
                  if (r != nullptr && !r->enums.empty()) {
                    if (const auto eit = r->enums.find(tid->name); eit != r->enums.end()) {
                      return ConstValue{Logic4::FromU64(32, eit->second.Width(), true)};
                    }
                  }
                }
              }
              const InferredExprTypeElab full_rt =
                  InferExprTypeWithUnpackedElab(*node.args[0], env, pkg_envs);
              uint64_t total_bits = full_rt.type.width > 0u ? full_rt.type.width : 32u;
              for (const ResolvedUnpackedDim& ud : full_rt.unpacked_dims) {
                if ((ud.kind == RangeDim::Kind::kRange || ud.kind == RangeDim::Kind::kSize) &&
                    ud.count > 0u) {
                  if (total_bits <= std::numeric_limits<uint64_t>::max() / ud.count) {
                    total_bits *= ud.count;
                  }
                }
              }
              return ConstValue{Logic4::FromU64(32, total_bits, true)};
            }
            if ((id->name == "$sformatf" || id->name == "$psprintf") && !node.args.empty() &&
                node.args[0] != nullptr) {
              constexpr size_t kMaxSformatfLen = 1u << 17u;
              SV_ASSIGN_OR_RETURN(
                  ConstValue fcv,
                  EvalElabConst(*node.args[0], env, pkg_envs, std::nullopt, std::nullopt, mut_env));
              std::string fmt_storage;
              if (const auto* s = std::get_if<std::string>(&fcv); s != nullptr) {
                fmt_storage = *s;
              } else if (const auto* lv = std::get_if<Logic4>(&fcv); lv != nullptr) {
                fmt_storage = UnpackLogic4ToStringElab(*lv);
              } else {
                return std::unexpected(Error::Make(
                    ErrorCode::kElaboration,
                    sv::Format("{} format argument must be a constant string", id->name), e.loc));
              }
              const std::string& fstr = fmt_storage;
              std::string out;
              size_t ai = 1u;
              for (size_t i = 0u; i < fstr.size(); ++i) {
                if (fstr[i] != '%' || i + 1u >= fstr.size()) {
                  out.push_back(fstr[i]);
                  if (out.size() > kMaxSformatfLen) {
                    return std::unexpected(Error::Make(
                        ErrorCode::kInvalidWidth,
                        sv::Format("constant {} output exceeds maximum size", id->name), e.loc));
                  }
                  continue;
                }
                if (fstr[i + 1u] == '%') {
                  out.push_back('%');
                  ++i;
                  continue;
                }
                ++i;
                bool has_width = false;
                bool zero_pad = false;
                size_t min_width = 0u;
                while (i < fstr.size() && (fstr[i] == '-' || fstr[i] == '+')) {
                  ++i;
                }
                if (i < fstr.size() && fstr[i] == '0') {
                  has_width = true;
                  zero_pad = true;
                  ++i;
                }
                while (i < fstr.size() && fstr[i] >= '0' && fstr[i] <= '9') {
                  has_width = true;
                  const auto digit = static_cast<size_t>(fstr[i] - '0');
                  if (min_width > (kMaxSformatfLen - digit) / 10u) {
                    return std::unexpected(Error::Make(
                        ErrorCode::kInvalidWidth,
                        sv::Format("constant {} field width exceeds maximum size", id->name),
                        e.loc));
                  }
                  min_width = min_width * 10u + digit;
                  ++i;
                }
                if (i < fstr.size() && fstr[i] == '.') {
                  ++i;
                  while (i < fstr.size() && fstr[i] >= '0' && fstr[i] <= '9') {
                    ++i;
                  }
                }
                if (i >= fstr.size() || ai >= node.args.size() || node.args[ai] == nullptr) {
                  return std::unexpected(Error::Make(
                      ErrorCode::kElaboration,
                      sv::Format("invalid {} specifier in constant expression", id->name), e.loc));
                }
                const char sp =
                    static_cast<char>(std::tolower(static_cast<unsigned char>(fstr[i])));
                SV_ASSIGN_OR_RETURN(ConstValue acv,
                                    EvalElabConst(*node.args[ai++], env, pkg_envs, std::nullopt,
                                                  std::nullopt, mut_env));
                auto fmt_logic_radix = [&](const Logic4& lv, uint32_t group_bits) -> std::string {
                  static constexpr char kHex[] = "0123456789abcdef";
                  const uint32_t width = std::max<uint32_t>(1u, lv.Width());
                  const uint32_t num_digits = (width + group_bits - 1u) / group_bits;
                  std::string s;
                  s.reserve(num_digits);
                  for (uint32_t d = num_digits; d > 0u; --d) {
                    const uint32_t lsb = (d - 1u) * group_bits;
                    uint32_t val = 0u;
                    bool all_x = true;
                    bool all_z = true;
                    bool any_x = false;
                    bool any_z = false;
                    for (uint32_t b = 0u; b < group_bits; ++b) {
                      const Bit4 bit = (lsb + b < lv.Width()) ? lv.Bit(lsb + b) : Bit4::kZero;
                      if (bit == Bit4::kOne) {
                        val |= (1u << b);
                        all_x = false;
                        all_z = false;
                      } else if (bit == Bit4::kZero) {
                        all_x = false;
                        all_z = false;
                      } else if (bit == Bit4::kX) {
                        any_x = true;
                        all_z = false;
                      } else {
                        any_z = true;
                        all_x = false;
                      }
                    }
                    if (all_x) {
                      s.push_back('x');
                    } else if (any_x) {
                      s.push_back('X');
                    } else if (all_z) {
                      s.push_back('z');
                    } else if (any_z) {
                      s.push_back('Z');
                    } else {
                      s.push_back(kHex[val]);
                    }
                  }
                  if (has_width) {
                    size_t first_nz = 0u;
                    while (first_nz + 1u < s.size() && s[first_nz] == '0') {
                      ++first_nz;
                    }
                    s.erase(0u, first_nz);
                    if (min_width > s.size()) {
                      s.insert(0u, min_width - s.size(), '0');
                    }
                  }
                  return s;
                };
                auto fmt_logic_dec = [&](const Logic4& lv) -> std::string {
                  if (!lv.IsKnown()) {
                    bool all_x = true;
                    bool all_z = true;
                    for (uint32_t b = 0u; b < lv.Width(); ++b) {
                      const Bit4 bit = lv.Bit(b);
                      if (bit != Bit4::kX)
                        all_x = false;
                      if (bit != Bit4::kZ)
                        all_z = false;
                    }
                    return all_x ? "x" : (all_z ? "z" : "X");
                  }
                  const bool neg =
                      lv.IsSigned() && lv.Width() > 0u && lv.Bit(lv.Width() - 1u) == Bit4::kOne;
                  const Logic4 mag = neg ? Logic4::Zero(lv.Width(), false).Sub(lv) : lv;
                  const uint32_t nw = (mag.Width() + 31u) / 32u;
                  std::vector<uint32_t> limbs(nw, 0u);
                  for (uint32_t b = 0u; b < mag.Width(); ++b) {
                    if (mag.Bit(b) == Bit4::kOne) {
                      limbs[b / 32u] |= (1u << (b % 32u));
                    }
                  }
                  while (!limbs.empty() && limbs.back() == 0u) {
                    limbs.pop_back();
                  }
                  std::string s;
                  if (limbs.empty()) {
                    s = "0";
                  } else {
                    while (!limbs.empty()) {
                      uint64_t rem = 0u;
                      for (size_t k = limbs.size(); k > 0u; --k) {
                        const uint64_t cur = (rem << 32u) | limbs[k - 1u];
                        limbs[k - 1u] = static_cast<uint32_t>(cur / 10u);
                        rem = cur % 10u;
                      }
                      s.push_back(static_cast<char>('0' + rem));
                      while (!limbs.empty() && limbs.back() == 0u) {
                        limbs.pop_back();
                      }
                    }
                    std::reverse(s.begin(), s.end());
                  }
                  if (neg) {
                    s.insert(0u, 1u, '-');
                  }
                  if (min_width > s.size()) {
                    if (zero_pad && !s.empty() && s[0] == '-') {
                      s.insert(1u, min_width - s.size(), '0');
                    } else {
                      s.insert(0u, min_width - s.size(), zero_pad ? '0' : ' ');
                    }
                  }
                  return s;
                };
                if (sp == 's') {
                  if (const auto* s = std::get_if<std::string>(&acv)) {
                    out += *s;
                  } else if (const auto* lv = std::get_if<Logic4>(&acv)) {
                    out += UnpackLogic4ToStringElab(*lv);
                  } else {
                    return std::unexpected(Error::Make(
                        ErrorCode::kElaboration,
                        sv::Format("non-string argument for %s in constant {}", id->name), e.loc));
                  }
                } else if (sp == 'c') {
                  SV_ASSIGN_OR_RETURN(Logic4 lv, ExpectLogicConst(std::move(acv), e.loc));
                  uint8_t ch = 0u;
                  for (uint32_t b = 0u; b < 8u && b < lv.Width(); ++b) {
                    if (lv.Bit(b) == Bit4::kOne) {
                      ch |= static_cast<uint8_t>(1u << b);
                    }
                  }
                  if (ch != 0u) {
                    out.push_back(static_cast<char>(ch));
                  }
                } else if (sp == 'd') {
                  SV_ASSIGN_OR_RETURN(Logic4 lv, ExpectLogicConst(std::move(acv), e.loc));
                  out += fmt_logic_dec(lv);
                } else if (sp == 'h' || sp == 'x') {
                  SV_ASSIGN_OR_RETURN(Logic4 lv, ExpectLogicConst(std::move(acv), e.loc));
                  out += fmt_logic_radix(lv, 4u);
                } else if (sp == 'o') {
                  SV_ASSIGN_OR_RETURN(Logic4 lv, ExpectLogicConst(std::move(acv), e.loc));
                  out += fmt_logic_radix(lv, 3u);
                } else if (sp == 'b') {
                  SV_ASSIGN_OR_RETURN(Logic4 lv, ExpectLogicConst(std::move(acv), e.loc));
                  out += fmt_logic_radix(lv, 1u);
                } else if (sp == 'f' || sp == 'g') {
                  const auto dv = ConstValueToDoubleElab(acv);
                  if (!dv.has_value()) {
                    return std::unexpected(Error::Make(
                        ErrorCode::kElaboration,
                        sv::Format("invalid numeric argument in constant {}", id->name), e.loc));
                  }
                  out += sv::Format("{}", *dv);
                } else {
                  return std::unexpected(Error::Make(
                      ErrorCode::kElaboration,
                      sv::Format("unsupported specifier in constant {}", id->name), e.loc));
                }
                if (out.size() > kMaxSformatfLen) {
                  return std::unexpected(Error::Make(
                      ErrorCode::kInvalidWidth,
                      sv::Format("constant {} output exceeds maximum size", id->name), e.loc));
                }
              }
              return ConstValue{std::move(out)};
            }
            return EvalElabConstFuncCall(node, *id, env, pkg_envs, e.loc, 0, mut_env);
          }
          if (const auto* mem = std::get_if<MemberExpr>(&node.callee->node); mem != nullptr) {
            SV_ASSIGN_OR_RETURN(AggregateConstValue res,
                                EvalAggregateMethodCall(node, *mem, env, pkg_envs, e.loc, mut_env));
            if (auto scalar = ToConstValue(res); scalar.has_value()) {
              return std::move(*scalar);
            }
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration,
                sv::Format("method '.{}()' returned a non-scalar aggregate", mem->member), e.loc));
          }
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration, "unsupported function call in constant expression", e.loc));
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          if (node.target_type == "const") {
            return EvalElabConst(*node.operand, env, pkg_envs, ctx_width, ctx_signed, mut_env);
          }
          if (node.target_type == "real" || (node.target_data_type != nullptr &&
                                             node.target_data_type->kind == BaseTypeKind::kReal)) {
            SV_ASSIGN_OR_RETURN(
                ConstValue inner,
                EvalElabConst(*node.operand, env, pkg_envs, std::nullopt, std::nullopt, mut_env));
            return ConstValue{ConstToDoubleTwoState(inner).value_or(0.0)};
          }
          std::optional<uint32_t> target_w;
          std::optional<bool> target_sg;
          bool to_two_state = false;
          if (node.target_data_type != nullptr) {
            const DataType& tdt = *node.target_data_type;
            SV_ASSIGN_OR_RETURN(const uint32_t w, EvalTypeBitWidthElab(tdt, env, pkg_envs));
            target_w = std::max<uint32_t>(1u, w);
            if (tdt.kind == BaseTypeKind::kNamed) {
              const ElabScopeEnv* lookup = &env;
              if (!tdt.package_name.empty()) {
                if (const auto pit = pkg_envs.find(tdt.package_name); pit != pkg_envs.end()) {
                  lookup = &pit->second;
                }
              }
              if (const ResolvedType* tv = lookup->FindTypedef(tdt.type_name); tv != nullptr) {
                target_sg = tv->is_signed;
                to_two_state = !tv->four_state;
              } else {
                target_sg = tdt.is_signed;
              }
            } else {
              target_sg = tdt.is_signed;
              to_two_state = (tdt.kind == BaseTypeKind::kBit || tdt.kind == BaseTypeKind::kByte ||
                              tdt.kind == BaseTypeKind::kShortint ||
                              tdt.kind == BaseTypeKind::kInt || tdt.kind == BaseTypeKind::kLongint);
            }
          } else if (node.target_type == "signed") {
            target_sg = true;
          } else if (node.target_type == "unsigned") {
            target_sg = false;
          } else if (node.target_type == "byte") {
            target_w = 8u;
            target_sg = true;
            to_two_state = true;
          } else if (node.target_type == "shortint") {
            target_w = 16u;
            target_sg = true;
            to_two_state = true;
          } else if (node.target_type == "int") {
            target_w = 32u;
            target_sg = true;
            to_two_state = true;
          } else if (node.target_type == "integer") {
            target_w = 32u;
            target_sg = true;
          } else if (node.target_type == "longint") {
            target_w = 64u;
            target_sg = true;
            to_two_state = true;
          } else if (node.target_type == "bit") {
            target_w = 1u;
            target_sg = false;
            to_two_state = true;
          } else if (node.target_type == "logic") {
            target_w = 1u;
            target_sg = false;
          } else if (!node.target_type.empty()) {
            const ElabScopeEnv* lookup = &env;
            if (!node.package_scope.empty()) {
              if (const auto pit = pkg_envs.find(node.package_scope); pit != pkg_envs.end()) {
                lookup = &pit->second;
              }
            }
            if (const ResolvedType* tv = lookup->FindTypedef(node.target_type); tv != nullptr) {
              target_w = tv->width;
              target_sg = tv->is_signed;
              to_two_state = !tv->four_state;
            } else if (const ConstValue* pv = lookup->FindParam(node.target_type); pv != nullptr) {
              if (const auto* lv = std::get_if<Logic4>(pv); lv != nullptr) {
                if (const auto u = lv->ToU64(); u.has_value() && *u > 0u) {
                  target_w = static_cast<uint32_t>(*u);
                }
              }
            }
          } else if (node.width_expr != nullptr) {
            SV_ASSIGN_OR_RETURN(const int64_t w, EvalElabConstI64(*node.width_expr, env, pkg_envs));
            target_w = static_cast<uint32_t>(std::max<int64_t>(1, w));
          }
          SV_ASSIGN_OR_RETURN(ConstValue inner, EvalElabConst(*node.operand, env, pkg_envs,
                                                              target_w, std::nullopt, mut_env));
          if (auto* lv = std::get_if<Logic4>(&inner); lv != nullptr) {
            const uint32_t w = target_w.value_or(lv->Width());
            const bool sg = target_sg.value_or(lv->IsSigned());
            Logic4 out = lv->Resize(w, lv->IsSigned()).Resize(w, sg);
            if (to_two_state) {
              out = out.ToTwoState();
            }
            return ConstValue{std::move(out)};
          }
          return inner;
        } else if constexpr (std::is_same_v<T, InsideExpr>) {
          return EvalElabInsideExpr(node, env, pkg_envs, e.loc, mut_env);
        } else if constexpr (std::is_same_v<T, AssignExpr>) {
          SV_ASSIGN_OR_RETURN(ConstValue rv,
                              EvalElabConst(*node.rhs, env, pkg_envs, ctx_width, ctx_signed));
          if (node.compound_op.has_value()) {
            SV_ASSIGN_OR_RETURN(Logic4 lv, ExpectLogicConst(EvalElabConst(*node.lhs, env, pkg_envs,
                                                                          ctx_width, ctx_signed),
                                                            e.loc));
            SV_ASSIGN_OR_RETURN(Logic4 rlv, ExpectLogicConst(std::move(rv), e.loc));
            return ConstValue{EvalConstBinaryLogic(*node.compound_op, lv, rlv)};
          }
          return rv;
        } else {
          return EvalElabComplexExpr(e, env, pkg_envs, mut_env);
        }
      },
      e.node);
}

Result<ResolvedType> ResolveStructOrUnionElab(
    const DataType& dt, const std::function<Result<ResolvedType>(const DataType&)>& resolve_field,
    const std::function<Result<int64_t>(const Expr&)>& eval_i64) {
  ResolvedType rt;
  rt.kind = dt.kind;
  rt.net_kind = dt.net_kind;
  rt.drive_strength = dt.drive_strength;
  rt.charge_strength = dt.charge_strength;
  rt.is_signed = dt.is_signed;
  rt.is_packed = dt.is_packed;
  rt.type_name = dt.type_name;
  rt.modport_name = dt.modport_name;

  std::vector<ResolvedType> field_types;
  std::vector<std::vector<ResolvedUnpackedDim>> field_udims;
  field_types.reserve(dt.struct_fields.size());
  field_udims.reserve(dt.struct_fields.size());
  bool any_four_state = false;
  for (const StructFieldDecl& f : dt.struct_fields) {
    std::vector<ResolvedUnpackedDim> udims;
    if (!f.unpacked_dims.empty()) {
      for (const RangeDim& d : f.unpacked_dims) {
        ResolvedUnpackedDim rd;
        rd.kind = d.kind;
        rd.assoc_key_type = d.assoc_key_type;
        if (d.kind == RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr && eval_i64) {
          SV_ASSIGN_OR_RETURN(const int64_t hi, eval_i64(*d.msb));
          SV_ASSIGN_OR_RETURN(const int64_t lo, eval_i64(*d.lsb));
          rd.left = static_cast<int32_t>(hi);
          rd.right = static_cast<int32_t>(lo);
          const auto span_opt = sv::base::CheckedRangeSpan(hi, lo);
          if (!span_opt.has_value()) {
            return std::unexpected(Error::Make(ErrorCode::kInvalidWidth,
                                               "struct field array range exceeds maximum size"));
          }
          rd.count = *span_opt;
        } else if (d.kind == RangeDim::Kind::kSize && d.msb != nullptr && eval_i64) {
          SV_ASSIGN_OR_RETURN(const int64_t sz, eval_i64(*d.msb));
          rd.left = 0;
          rd.right = static_cast<int32_t>(std::max<int64_t>(0, sz - 1));
          rd.count = static_cast<uint32_t>(std::max<int64_t>(0, sz));
        }
        udims.push_back(std::move(rd));
      }
    }
    field_udims.push_back(std::move(udims));

    if (f.type->kind == BaseTypeKind::kVoid) {
      ResolvedType vt;
      vt.kind = BaseTypeKind::kVoid;
      vt.width = 0;
      vt.four_state = false;
      field_types.push_back(std::move(vt));
      continue;
    }
    SV_ASSIGN_OR_RETURN(ResolvedType ft, resolve_field(*f.type));
    if (!ft.unpacked_dims.empty()) {
      field_udims.back().insert(field_udims.back().end(), ft.unpacked_dims.begin(),
                                ft.unpacked_dims.end());
      ft.unpacked_dims.clear();
    }
    any_four_state = any_four_state || ft.four_state;
    field_types.push_back(std::move(ft));
  }

  if (dt.kind == BaseTypeKind::kStructPacked) {
    uint32_t total_bits = 0;
    for (const ResolvedType& ft : field_types) {
      total_bits += ft.width;
    }
    uint32_t cursor = total_bits;
    for (size_t i = 0; i < dt.struct_fields.size(); ++i) {
      const ResolvedType& ft = field_types[i];
      cursor -= ft.width;
      rt.struct_fields.push_back(ResolvedStructField{
          .name = dt.struct_fields[i].name,
          .lsb_offset = cursor,
          .width = ft.width,
          .is_signed = ft.is_signed,
          .is_packed = ft.is_packed,
          .four_state = ft.four_state,
          .is_real = (ft.kind == BaseTypeKind::kReal),
          .is_shortreal = ft.is_shortreal,
          .is_string = (ft.kind == BaseTypeKind::kString),
          .is_void = (ft.kind == BaseTypeKind::kVoid),
          .is_union = ft.is_union,
          .tag_index = 0,
          .packed_elem_width = ft.packed_elem_width,
          .packed_elem_signed_mask = ft.packed_elem_signed_mask,
          .packed_dims = ft.packed_dims,
          .sub_fields = ft.struct_fields,
          .unpacked_dims = std::move(field_udims[i]),
          .default_init = dt.struct_fields[i].default_init.get(),
      });
    }
    rt.width = std::max<uint32_t>(1, total_bits);
    rt.msb = static_cast<int32_t>(rt.width - 1);
    rt.lsb = 0;
    rt.four_state = any_four_state;
    return rt;
  }

  // Packed union (`union packed`), Unpacked union (`union`), or Tagged union (`union tagged`,
  // §7.3).
  rt.is_union = true;
  uint32_t max_payload = 0;
  for (const ResolvedType& ft : field_types) {
    if (ft.kind != BaseTypeKind::kVoid) {
      max_payload = std::max(max_payload, ft.width);
    }
  }
  if (dt.kind == BaseTypeKind::kUnionTagged) {
    rt.is_tagged_union = true;
    const auto num_members = static_cast<uint32_t>(dt.struct_fields.size());
    rt.tag_width = std::max<uint32_t>(1u, Clog2U64(num_members));
    rt.tag_lsb = max_payload;
    for (size_t i = 0; i < dt.struct_fields.size(); ++i) {
      const ResolvedType& ft = field_types[i];
      const bool is_void_m = (ft.kind == BaseTypeKind::kVoid);
      rt.struct_fields.push_back(ResolvedStructField{
          .name = dt.struct_fields[i].name,
          .lsb_offset = 0,
          .width = is_void_m ? 0u : ft.width,
          .is_signed = ft.is_signed,
          .is_packed = ft.is_packed,
          .four_state = ft.four_state,
          .is_real = (ft.kind == BaseTypeKind::kReal),
          .is_shortreal = ft.is_shortreal,
          .is_string = (ft.kind == BaseTypeKind::kString),
          .is_void = is_void_m,
          .is_union = ft.is_union,
          .tag_index = static_cast<uint32_t>(i),
          .packed_elem_width = ft.packed_elem_width,
          .packed_elem_signed_mask = ft.packed_elem_signed_mask,
          .packed_dims = ft.packed_dims,
          .sub_fields = ft.struct_fields,
          .unpacked_dims = std::move(field_udims[i]),
          .default_init = dt.struct_fields[i].default_init.get(),
      });
    }
    rt.width = std::max<uint32_t>(1u, rt.tag_width + max_payload);
    rt.msb = static_cast<int32_t>(rt.width - 1);
    rt.lsb = 0;
    rt.four_state = any_four_state;
    return rt;
  }

  // Packed or unpacked union (`union [packed]`): all members alias at bit 0.
  for (size_t i = 0; i < dt.struct_fields.size(); ++i) {
    const ResolvedType& ft = field_types[i];
    rt.struct_fields.push_back(ResolvedStructField{
        .name = dt.struct_fields[i].name,
        .lsb_offset = 0,
        .width = ft.width,
        .is_signed = ft.is_signed,
        .is_packed = ft.is_packed,
        .four_state = ft.four_state,
        .is_real = (ft.kind == BaseTypeKind::kReal),
        .is_shortreal = ft.is_shortreal,
        .is_string = (ft.kind == BaseTypeKind::kString),
        .is_void = (ft.kind == BaseTypeKind::kVoid),
        .is_union = ft.is_union,
        .tag_index = 0,
        .packed_elem_width = ft.packed_elem_width,
        .packed_elem_signed_mask = ft.packed_elem_signed_mask,
        .packed_dims = ft.packed_dims,
        .sub_fields = ft.struct_fields,
        .unpacked_dims = std::move(field_udims[i]),
        .default_init = dt.struct_fields[i].default_init.get(),
    });
  }
  rt.width = std::max<uint32_t>(1u, max_payload);
  rt.msb = static_cast<int32_t>(rt.width - 1);
  rt.lsb = 0;
  rt.four_state = any_four_state;
  return rt;
}

Result<std::vector<ResolvedUnpackedDim>> ResolveUnpackedDimsElab(
    const CompactVector<RangeDim>& dims, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  std::vector<ResolvedUnpackedDim> out;
  out.reserve(dims.size());
  for (const RangeDim& d : dims) {
    ResolvedUnpackedDim rd;
    rd.kind = d.kind;
    rd.assoc_key_type = d.assoc_key_type;
    if (d.kind == RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
      SV_ASSIGN_OR_RETURN(const int64_t hi, EvalElabConstI64(*d.msb, env, pkg_envs));
      SV_ASSIGN_OR_RETURN(const int64_t lo, EvalElabConstI64(*d.lsb, env, pkg_envs));
      rd.left = static_cast<int32_t>(hi);
      rd.right = static_cast<int32_t>(lo);
      const auto span_opt = sv::base::CheckedRangeSpan(hi, lo);
      if (!span_opt.has_value()) {
        return std::unexpected(
            Error::Make(ErrorCode::kInvalidWidth, "unpacked dimension range exceeds maximum size"));
      }
      rd.count = *span_opt;
    } else if (d.kind == RangeDim::Kind::kSize && d.msb != nullptr) {
      SV_ASSIGN_OR_RETURN(const int64_t sz, EvalElabConstI64(*d.msb, env, pkg_envs));
      rd.left = 0;
      rd.right = static_cast<int32_t>(std::max<int64_t>(0, sz - 1));
      rd.count = static_cast<uint32_t>(std::max<int64_t>(0, sz));
    }
    out.push_back(std::move(rd));
  }
  return out;
}

Result<ResolvedType> ResolveDataTypeElab(
    const DataType& dt, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  ResolvedType rt;
  rt.kind = dt.kind;
  rt.net_kind = dt.net_kind;
  rt.drive_strength = dt.drive_strength;
  rt.charge_strength = dt.charge_strength;
  rt.is_signed = dt.is_signed;
  rt.type_name = dt.type_name;
  rt.modport_name = dt.modport_name;

  if (dt.is_type_op && dt.type_op_expr != nullptr) {
    InferredExprTypeElab inferred = InferExprTypeWithUnpackedElab(*dt.type_op_expr, env, pkg_envs);
    inferred.type.unpacked_dims = std::move(inferred.unpacked_dims);
    if (dt.net_kind != NetKind::kNone) {
      inferred.type.net_kind = dt.net_kind;
    }
    return inferred.type;
  }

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
      rt.is_packed = false;
      rt.four_state = false;
      rt.is_shortreal = dt.is_shortreal;
      break;
    case BaseTypeKind::kString:
    case BaseTypeKind::kEvent:
    case BaseTypeKind::kChandle:
    case BaseTypeKind::kVoid:
    case BaseTypeKind::kVirtualInterface:
      rt.width = 64;
      rt.is_packed = false;
      rt.four_state = false;
      break;
    case BaseTypeKind::kEnum:
      if (dt.enum_base != nullptr) {
        SV_ASSIGN_OR_RETURN(rt, ResolveDataTypeElab(*dt.enum_base, env, pkg_envs));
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
      break;
    case BaseTypeKind::kStructPacked:
    case BaseTypeKind::kUnionPacked:
    case BaseTypeKind::kUnionTagged: {
      SV_ASSIGN_OR_RETURN(
          rt, ResolveStructOrUnionElab(
                  dt, [&](const DataType& fdt) { return ResolveDataTypeElab(fdt, env, pkg_envs); },
                  [&](const Expr& ex) { return EvalElabConstI64(ex, env, pkg_envs); }));
      break;
    }
    case BaseTypeKind::kNamed: {
      const ElabScopeEnv* lookup = &env;
      if (!dt.package_name.empty() || !dt.scope_segments.empty()) {
        if (dt.scope_segments.empty()) {
          lookup = ResolveScopedConstEnv(dt.package_name, std::span<const ScopeSegmentView>{}, env,
                                         pkg_envs);
        } else if (dt.package_name.empty() || (dt.scope_segments[0].name == dt.package_name &&
                                               dt.scope_segments[0].param_args.empty())) {
          lookup = ResolveScopedConstEnv(
              "", std::span<const ScopeSegment>(dt.scope_segments.data(), dt.scope_segments.size()),
              env, pkg_envs);
        } else {
          std::vector<ScopeSegmentView> combined;
          combined.reserve(dt.scope_segments.size() + 1u);
          combined.push_back(ScopeSegmentView{.name = dt.package_name, .param_args = {}});
          for (const ScopeSegment& s : dt.scope_segments) {
            combined.push_back(ScopeSegmentView{
                .name = s.name,
                .param_args =
                    std::span<const ClassParamArg>(s.param_args.data(), s.param_args.size()),
            });
          }
          lookup = ResolveScopedConstEnv("", combined, env, pkg_envs);
        }
      }
      if (lookup != nullptr) {
        if (const ResolvedType* tv = lookup->FindTypedef(dt.type_name); tv != nullptr) {
          rt = *tv;
          break;
        }
      }
      rt.width = 32;
      rt.four_state = false;
      break;
    }
  }

  if (!dt.packed_dims.empty()) {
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
        SV_ASSIGN_OR_RETURN(const int64_t hi, EvalElabConstI64(*d.msb, env, pkg_envs));
        SV_ASSIGN_OR_RETURN(const int64_t lo, EvalElabConstI64(*d.lsb, env, pkg_envs));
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
        SV_ASSIGN_OR_RETURN(const int64_t sz, EvalElabConstI64(*d.msb, env, pkg_envs));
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
    for (const auto& existing : rt.packed_dims) {
      new_packed_dims.push_back(existing);
    }
    rt.packed_dims = std::move(new_packed_dims);
    rt.width = std::max<uint32_t>(1u, packed_mult);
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
  }
  return rt;
}

namespace {

ResolvedType FieldToResolvedType(const ResolvedStructField& sf) {
  return StructFieldAsResolvedType(sf);
}

AggregateConstValue MakeDefaultForDims(
    const ResolvedType& rt, const std::vector<ResolvedUnpackedDim>& dims, size_t dim_idx,
    const ElabScopeEnv& env, const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  if (dim_idx < dims.size()) {
    const ResolvedUnpackedDim& d = dims[dim_idx];
    if (d.kind == RangeDim::Kind::kAssociative) {
      return AggregateConstValue::MakeAssoc(
          AssocValue{.key_type = d.assoc_key_type, .entries = {}});
    }
    if (d.kind == RangeDim::Kind::kQueue) {
      return AggregateConstValue::MakeArray(ArrayValue{.left_bound = 0,
                                                       .right_bound = -1,
                                                       .is_queue = true,
                                                       .is_dynamic = false,
                                                       .elements = {}});
    }
    if (d.kind == RangeDim::Kind::kDynamic) {
      return AggregateConstValue::MakeArray(ArrayValue{.left_bound = 0,
                                                       .right_bound = -1,
                                                       .is_queue = false,
                                                       .is_dynamic = true,
                                                       .elements = {}});
    }
    ArrayValue arr;
    arr.left_bound = d.left;
    arr.right_bound = d.count > 0u ? d.right : -1;
    arr.elements.reserve(d.count);
    for (uint32_t i = 0; i < d.count; ++i) {
      arr.elements.push_back(MakeDefaultForDims(rt, dims, dim_idx + 1u, env, pkg_envs));
    }
    return AggregateConstValue::MakeArray(std::move(arr));
  }
  if (!rt.is_packed && !rt.struct_fields.empty()) {
    if (rt.is_union) {
      UnionValue uv;
      uv.type_name = rt.type_name;
      const ResolvedStructField& f0 = rt.struct_fields.front();
      uv.active_field = f0.name;
      uv.value = MakeDefaultForDims(FieldToResolvedType(f0), f0.unpacked_dims, 0u, env, pkg_envs);
      return AggregateConstValue::MakeUnion(std::move(uv));
    }
    StructValue sv;
    sv.type_name = rt.type_name;
    sv.fields.reserve(rt.struct_fields.size());
    for (const ResolvedStructField& sf : rt.struct_fields) {
      const ResolvedType frt = FieldToResolvedType(sf);
      if (sf.default_init != nullptr) {
        if (auto init_v =
                EvalElabAggregateConst(*sf.default_init, env, pkg_envs, &frt,
                                       sf.unpacked_dims.empty() ? nullptr : &sf.unpacked_dims);
            init_v.has_value()) {
          sv.fields.emplace_back(sf.name, std::move(*init_v));
          continue;
        }
      }
      sv.fields.emplace_back(sf.name, MakeDefaultForDims(frt, sf.unpacked_dims, 0u, env, pkg_envs));
    }
    return AggregateConstValue::MakeStruct(std::move(sv));
  }
  if (rt.kind == BaseTypeKind::kString) {
    return AggregateConstValue::MakeString({});
  }
  if (rt.kind == BaseTypeKind::kReal) {
    return AggregateConstValue::MakeDouble(0.0);
  }
  return AggregateConstValue::MakeLogic(
      Logic4::Zero(std::max<uint32_t>(1u, rt.width), rt.is_signed));
}

}  // namespace

AggregateConstValue MakeDefaultAggregateValue(
    const ResolvedType& rt, const std::vector<ResolvedUnpackedDim>& dims, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  return MakeDefaultForDims(rt, dims, 0u, env, pkg_envs);
}

std::optional<PackedSliceRef> TryResolvePackedSlice(
    const Expr& e, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, bool require_value,
    ElabScopeEnv* mut_env) {
  if (const auto* id = std::get_if<IdentExpr>(&e.node); id != nullptr) {
    const ElabScopeEnv* lookup =
        ResolveScopedConstEnv(id->package_scope, id->scope_chain, env, pkg_envs);
    if (lookup == nullptr) {
      return std::nullopt;
    }
    const Logic4* lv = nullptr;
    const ResolvedType* ptv = nullptr;
    for (const ElabScopeEnv* cur = lookup; cur != nullptr; cur = cur->parent) {
      const auto* r = cur->RareOrNull();
      if (r != nullptr &&
          ((!r->aggregate_params.empty() && r->aggregate_params.contains(id->name)) ||
           (!r->array_params.empty() && r->array_params.contains(id->name)))) {
        return std::nullopt;
      }
      const ConstValue* found_param = nullptr;
      if (!cur->params.empty()) {
        if (const auto pit2 = cur->params.find(id->name); pit2 != cur->params.end()) {
          found_param = &pit2->second;
        }
      }
      const ResolvedType* found_pt = nullptr;
      if (r != nullptr && !r->param_types.empty()) {
        if (const auto ptit = r->param_types.find(id->name); ptit != r->param_types.end()) {
          found_pt = &ptit->second;
        }
      }
      if (found_param != nullptr || found_pt != nullptr) {
        if (found_param != nullptr) {
          lv = std::get_if<Logic4>(found_param);
        }
        ptv = found_pt;
        break;
      }
    }
    if (require_value && lv == nullptr) {
      return std::nullopt;
    }
    PackedSliceRef out;
    out.root_name = id->name;
    out.root_pkg = id->package_scope;
    out.value = lv;
    out.bit_lsb = 0;
    if (ptv != nullptr) {
      if (!ptv->is_packed) {
        return std::nullopt;
      }
      out.sub_type = *ptv;
      out.width = std::max<uint32_t>(1u, out.sub_type.width);
      out.is_signed = out.sub_type.is_signed;
      if (out.sub_type.packed_dims.empty() && out.sub_type.struct_fields.empty() &&
          out.width > 1u) {
        out.sub_type.packed_dims.emplace_back(out.sub_type.msb, out.sub_type.lsb);
      }
      return out;
    }
    if (lv != nullptr) {
      out.width = std::max<uint32_t>(1u, lv->Width());
      out.is_signed = lv->IsSigned();
      out.sub_type.kind = BaseTypeKind::kLogic;
      out.sub_type.width = out.width;
      out.sub_type.msb = static_cast<int32_t>(out.width - 1u);
      out.sub_type.lsb = 0;
      out.sub_type.is_signed = out.is_signed;
      out.sub_type.is_packed = true;
      if (out.width > 1u) {
        out.sub_type.packed_dims.emplace_back(out.sub_type.msb, out.sub_type.lsb);
      }
      return out;
    }
    return std::nullopt;
  }

  if (const auto* mem = std::get_if<MemberExpr>(&e.node); mem != nullptr && mem->base != nullptr) {
    auto base_opt = TryResolvePackedSlice(*mem->base, env, pkg_envs, require_value, mut_env);
    if (!base_opt.has_value()) {
      return std::nullopt;
    }
    PackedSliceRef cur = std::move(*base_opt);
    if (!cur.sub_type.is_packed || cur.sub_type.struct_fields.empty() ||
        !cur.sub_type.packed_dims.empty()) {
      return std::nullopt;
    }
    const ResolvedStructField* matched = nullptr;
    for (const ResolvedStructField& sf : cur.sub_type.struct_fields) {
      if (sf.name == mem->member) {
        matched = &sf;
        break;
      }
    }
    if (matched == nullptr) {
      return std::nullopt;
    }
    cur.bit_lsb += static_cast<int64_t>(matched->lsb_offset);
    cur.width = std::max<uint32_t>(1u, matched->width);
    cur.is_signed = matched->is_signed;
    cur.sub_type = StructFieldAsResolvedType(*matched);
    if (cur.sub_type.packed_dims.empty() && cur.sub_type.struct_fields.empty() && cur.width > 1u) {
      cur.sub_type.packed_dims.emplace_back(cur.sub_type.msb, cur.sub_type.lsb);
    }
    return cur;
  }

  if (const auto* ix = std::get_if<IndexExpr>(&e.node);
      ix != nullptr && ix->base != nullptr && ix->index != nullptr) {
    auto base_opt = TryResolvePackedSlice(*ix->base, env, pkg_envs, require_value, mut_env);
    if (!base_opt.has_value()) {
      return std::nullopt;
    }
    PackedSliceRef cur = std::move(*base_opt);
    int64_t idx = 0;
    bool idx_known = true;
    if (require_value) {
      auto iv = EvalElabConst(*ix->index, env, pkg_envs, std::nullopt, std::nullopt, mut_env);
      if (!iv.has_value()) {
        return std::nullopt;
      }
      const auto* ilv = std::get_if<Logic4>(&(*iv));
      if (ilv == nullptr) {
        return std::nullopt;
      }
      if (!ilv->IsKnown()) {
        cur.oob = true;
        idx_known = false;
      } else {
        const auto wide = ilv->Resize(64, ilv->IsSigned()).ToU64();
        if (!wide.has_value()) {
          cur.oob = true;
          idx_known = false;
        } else {
          idx = static_cast<int64_t>(*wide);
        }
      }
    }

    if (!cur.sub_type.packed_dims.empty()) {
      const auto [d_msb, d_lsb] = cur.sub_type.packed_dims.front();
      const uint32_t span = std::max<uint32_t>(1u, sv::base::ClampedRangeSpan(d_msb, d_lsb));
      const uint32_t elem_w = std::max<uint32_t>(1u, cur.width / span);
      if (require_value && idx_known) {
        int64_t elem_pos = 0;
        if (d_msb >= d_lsb) {
          if (idx < d_lsb || idx > d_msb) {
            cur.oob = true;
          } else {
            elem_pos = idx - static_cast<int64_t>(d_lsb);
          }
        } else {
          if (idx < d_msb || idx > d_lsb) {
            cur.oob = true;
          } else {
            elem_pos = static_cast<int64_t>(d_lsb) - idx;
          }
        }
        cur.bit_lsb += elem_pos * static_cast<int64_t>(elem_w);
      }
      cur.sub_type.packed_dims.erase(cur.sub_type.packed_dims.begin());
      const bool elem_signed = (cur.sub_type.packed_elem_signed_mask & 1ULL) != 0u;
      cur.sub_type.packed_elem_signed_mask >>= 1u;
      cur.width = elem_w;
      cur.is_signed = elem_signed;
      cur.sub_type.width = elem_w;
      cur.sub_type.is_signed = elem_signed;
      if (!cur.sub_type.packed_dims.empty()) {
        const auto [n_msb, n_lsb] = cur.sub_type.packed_dims.front();
        const uint32_t n_span = std::max<uint32_t>(1u, sv::base::ClampedRangeSpan(n_msb, n_lsb));
        cur.sub_type.msb = n_msb;
        cur.sub_type.lsb = n_lsb;
        cur.sub_type.packed_elem_width =
            (cur.sub_type.packed_dims.size() > 1u || !cur.sub_type.struct_fields.empty())
                ? std::max<uint32_t>(1u, elem_w / n_span)
                : 0u;
      } else {
        cur.sub_type.msb = static_cast<int32_t>(elem_w - 1u);
        cur.sub_type.lsb = 0;
        cur.sub_type.packed_elem_width = 0u;
      }
      return cur;
    }

    // Indexing individual bit of a packed struct or 1-bit scalar.
    if (require_value && idx_known) {
      if (idx < 0 || std::cmp_greater_equal(idx, cur.width)) {
        cur.oob = true;
      } else {
        cur.bit_lsb += idx;
      }
    }
    cur.width = 1u;
    cur.is_signed = false;
    cur.sub_type.width = 1u;
    cur.sub_type.msb = 0;
    cur.sub_type.lsb = 0;
    cur.sub_type.is_signed = false;
    cur.sub_type.packed_elem_width = 0u;
    cur.sub_type.packed_elem_signed_mask = 0u;
    cur.sub_type.struct_fields.clear();
    return cur;
  }

  if (const auto* sl = std::get_if<SliceExpr>(&e.node);
      sl != nullptr && sl->base != nullptr && sl->lhs != nullptr && sl->rhs != nullptr) {
    auto base_opt = TryResolvePackedSlice(*sl->base, env, pkg_envs, require_value, mut_env);
    if (!base_opt.has_value()) {
      return std::nullopt;
    }
    PackedSliceRef cur = std::move(*base_opt);
    const auto rhs_r = EvalElabConstI64(*sl->rhs, env, pkg_envs);
    if (!rhs_r.has_value()) {
      return std::nullopt;
    }
    const auto lhs_r = EvalElabConstI64(*sl->lhs, env, pkg_envs);
    if (!lhs_r.has_value() && (require_value || sl->kind == SliceKind::kConstRange)) {
      return std::nullopt;
    }
    const int64_t lhs_val = lhs_r.value_or(0);
    int32_t d_msb = static_cast<int32_t>(cur.width - 1u);
    int32_t d_lsb = 0;
    uint32_t elem_w = 1u;
    if (!cur.sub_type.packed_dims.empty()) {
      d_msb = cur.sub_type.packed_dims.front().first;
      d_lsb = cur.sub_type.packed_dims.front().second;
      const uint32_t span = std::max<uint32_t>(1u, sv::base::ClampedRangeSpan(d_msb, d_lsb));
      elem_w = std::max<uint32_t>(1u, cur.width / span);
    }
    const bool ascending = (d_msb < d_lsb);
    int64_t low_elem_pos = 0;
    uint32_t elem_cnt = 1u;
    if (sl->kind == SliceKind::kConstRange) {
      const auto span_opt = sv::base::CheckedRangeSpan(lhs_val, *rhs_r);
      if (!span_opt.has_value()) {
        return std::nullopt;
      }
      elem_cnt = *span_opt;
      if (!ascending) {
        low_elem_pos = std::min(lhs_val, *rhs_r) - static_cast<int64_t>(d_lsb);
      } else {
        low_elem_pos = static_cast<int64_t>(d_lsb) - std::max(lhs_val, *rhs_r);
      }
    } else if (sl->kind == SliceKind::kIndexedPlus) {
      if (*rhs_r > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        return std::nullopt;
      }
      elem_cnt = static_cast<uint32_t>(std::max<int64_t>(1, *rhs_r));
      if (!ascending) {
        low_elem_pos = lhs_val - static_cast<int64_t>(d_lsb);
      } else {
        low_elem_pos = static_cast<int64_t>(d_lsb) - (lhs_val + static_cast<int64_t>(elem_cnt) - 1);
      }
    } else {
      if (*rhs_r > static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        return std::nullopt;
      }
      elem_cnt = static_cast<uint32_t>(std::max<int64_t>(1, *rhs_r));
      if (!ascending) {
        low_elem_pos = (lhs_val - static_cast<int64_t>(elem_cnt) + 1) - static_cast<int64_t>(d_lsb);
      } else {
        low_elem_pos = static_cast<int64_t>(d_lsb) - lhs_val;
      }
    }
    const uint64_t wide_slice_w = static_cast<uint64_t>(elem_cnt) * static_cast<uint64_t>(elem_w);
    if (wide_slice_w == 0u || wide_slice_w > std::numeric_limits<uint32_t>::max()) {
      return std::nullopt;
    }
    const uint32_t slice_w = static_cast<uint32_t>(wide_slice_w);
    cur.bit_lsb += low_elem_pos * static_cast<int64_t>(elem_w);
    cur.width = slice_w;
    cur.is_signed = false;
    cur.sub_type.width = slice_w;
    cur.sub_type.is_signed = false;
    if (!cur.sub_type.packed_dims.empty()) {
      cur.sub_type.packed_dims.front() = {static_cast<int32_t>(elem_cnt - 1u), 0};
      cur.sub_type.packed_elem_width = (elem_w > 1u) ? elem_w : 0u;
    } else {
      cur.sub_type.struct_fields.clear();
      cur.sub_type.packed_elem_width = 0u;
      cur.sub_type.packed_elem_signed_mask = 0u;
    }
    cur.sub_type.msb = static_cast<int32_t>(slice_w - 1u);
    cur.sub_type.lsb = 0;
    return cur;
  }

  return std::nullopt;
}

Result<AggregateConstValue*> ResolveAggregateLvalueElab(
    const Expr& lhs, ElabScopeEnv& mut_env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  if (const auto* id = std::get_if<IdentExpr>(&lhs.node); id != nullptr) {
    if (auto* r = mut_env.MutableRareOrNull(); r != nullptr) {
      if (!r->aggregate_params.empty()) {
        if (const auto it = r->aggregate_params.find(id->name); it != r->aggregate_params.end()) {
          return &it->second;
        }
      }
      if (!r->array_params.empty()) {
        if (const auto ait = r->array_params.find(id->name); ait != r->array_params.end()) {
          ArrayValue arr;
          arr.left_bound = 0;
          arr.right_bound = ait->second.empty() ? -1 : static_cast<int32_t>(ait->second.size()) - 1;
          arr.elements.reserve(ait->second.size());
          for (const ConstValue& cv : ait->second) {
            arr.elements.push_back(FromConstValue(cv));
          }
          auto [ins_it, _] = r->aggregate_params.insert_or_assign(
              id->name, AggregateConstValue::MakeArray(std::move(arr)));
          return &ins_it->second;
        }
      }
    }
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        sv::Format("aggregate variable '{}' not found in constant scope", id->name), lhs.loc));
  }
  if (const auto* mem = std::get_if<MemberExpr>(&lhs.node);
      mem != nullptr && mem->base != nullptr) {
    SV_ASSIGN_OR_RETURN(AggregateConstValue * base,
                        ResolveAggregateLvalueElab(*mem->base, mut_env, pkg_envs));
    if (auto* st = base->AsStruct(); st != nullptr) {
      if (AggregateConstValue* fld = LookupAggregateFieldMut(*base, mem->member); fld != nullptr) {
        return fld;
      }
      st->fields.emplace_back(mem->member, AggregateConstValue{});
      return &st->fields.back().second;
    }
    if (auto* un = base->AsUnion(); un != nullptr) {
      un->active_field = mem->member;
      return &un->value;
    }
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        sv::Format("cannot select member '.{}' on non-struct/union lvalue", mem->member), lhs.loc));
  }
  if (const auto* ix = std::get_if<IndexExpr>(&lhs.node);
      ix != nullptr && ix->base != nullptr && ix->index != nullptr) {
    SV_ASSIGN_OR_RETURN(AggregateConstValue * base,
                        ResolveAggregateLvalueElab(*ix->base, mut_env, pkg_envs));
    if (base->IsAssoc()) {
      SV_ASSIGN_OR_RETURN(
          AggregateConstValue kv,
          EvalElabAggregateConst(*ix->index, mut_env, pkg_envs, nullptr, nullptr, &mut_env));
      const std::string key = CanonicalAssocKey(kv);
      AggregateConstValue* slot = IndexAggregateMut(*base, key);
      if (slot == nullptr) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           "failed to index associative array lvalue", lhs.loc));
      }
      return slot;
    }
    if (auto* arr = base->AsArray(); arr != nullptr) {
      SV_ASSIGN_OR_RETURN(
          AggregateConstValue iv,
          EvalElabAggregateConst(*ix->index, mut_env, pkg_envs, nullptr, nullptr, &mut_env));
      int64_t idx = 0;
      if (iv.IsUnbounded()) {
        idx = arr->EffectiveRightBound();
      } else {
        auto sc = ToConstValue(iv);
        if (!sc.has_value()) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "non-scalar array index lvalue", lhs.loc));
        }
        SV_ASSIGN_OR_RETURN(Logic4 lv, ExpectLogicConst(std::move(*sc), ix->index->loc));
        const auto wide = lv.Resize(64, lv.IsSigned()).ToU64();
        if (!wide.has_value()) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "array index contains X/Z", ix->index->loc));
        }
        idx = static_cast<int64_t>(*wide);
      }
      AggregateConstValue* slot = IndexAggregateMut(*base, idx);
      if (slot == nullptr) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration,
                        sv::Format("constant array lvalue index {} out of bounds", idx), lhs.loc));
      }
      return slot;
    }
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "cannot index non-array aggregate lvalue", lhs.loc));
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "unsupported aggregate lvalue expression", lhs.loc));
}

Result<AggregateConstValue> EvalElabAggregateConst(
    const Expr& e, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, const ResolvedType* target_type,
    const std::vector<ResolvedUnpackedDim>* target_dims, ElabScopeEnv* mut_env) {
  return std::visit(
      [&](const auto& node) -> Result<AggregateConstValue> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IdentExpr>) {
          const ElabScopeEnv* lookup =
              ResolveScopedConstEnv(node.package_scope, node.scope_chain, env, pkg_envs);
          if (lookup == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration,
                            sv::Format("unknown constant identifier '{}'", node.name), e.loc));
          }
          for (const ElabScopeEnv* cur = lookup; cur != nullptr; cur = cur->parent) {
            const auto* r = cur->RareOrNull();
            if (r != nullptr) {
              if (!r->aggregate_params.empty()) {
                if (const auto agit = r->aggregate_params.find(node.name);
                    agit != r->aggregate_params.end()) {
                  return agit->second;
                }
              }
              if (!r->array_params.empty()) {
                if (const auto ait = r->array_params.find(node.name);
                    ait != r->array_params.end()) {
                  ArrayValue arr;
                  arr.left_bound = 0;
                  arr.right_bound =
                      ait->second.empty() ? -1 : static_cast<int32_t>(ait->second.size()) - 1;
                  arr.elements.reserve(ait->second.size());
                  for (const ConstValue& cv : ait->second) {
                    arr.elements.push_back(FromConstValue(cv));
                  }
                  return AggregateConstValue::MakeArray(std::move(arr));
                }
              }
            }
            if (!cur->params.empty()) {
              if (const auto pit = cur->params.find(node.name); pit != cur->params.end()) {
                return FromConstValue(pit->second);
              }
            }
            if (r != nullptr && !r->enums.empty()) {
              if (const auto eit = r->enums.find(node.name); eit != r->enums.end()) {
                return AggregateConstValue::MakeLogic(eit->second);
              }
            }
          }
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration,
                          sv::Format("unknown constant identifier '{}'", node.name), e.loc)
                  .WithSuggestions(SuggestConstIdent(node.name, *lookup)));
        } else if constexpr (std::is_same_v<T, AssignPatternExpr>) {
          const bool use_packed =
              (target_dims == nullptr || target_dims->empty()) && target_type != nullptr &&
              target_type->is_packed &&
              (!target_type->struct_fields.empty() || target_type->packed_elem_width > 0u);
          if (use_packed) {
            SV_ASSIGN_OR_RETURN(ConstValue cv,
                                EvalElabAssignPattern(node, target_type, env, pkg_envs, e.loc));
            return FromConstValue(std::move(cv));
          }
          return EvalElabAggregateAssignPattern(node, target_type, target_dims, env, pkg_envs,
                                                e.loc, mut_env);
        } else if constexpr (std::is_same_v<T, MemberExpr>) {
          if (auto pslice =
                  TryResolvePackedSlice(e, env, pkg_envs, /*require_value=*/true, mut_env);
              pslice.has_value() && pslice->value != nullptr) {
            return AggregateConstValue::MakeLogic(ExtractPackedBitsSigned(
                *pslice->value, pslice->bit_lsb, pslice->width, pslice->is_signed, pslice->oob));
          }
          if (node.base == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration, "null base in constant member select", e.loc));
          }
          SV_ASSIGN_OR_RETURN(
              AggregateConstValue base,
              EvalElabAggregateConst(*node.base, env, pkg_envs, nullptr, nullptr, mut_env));
          if (const AggregateConstValue* fld = LookupAggregateField(base, node.member);
              fld != nullptr) {
            return *fld;
          }
          // Unpacked array of packed structs (`cmd_t arr[N]; arr[i].field`).
          if (const auto* blv = base.AsLogic(); blv != nullptr) {
            if (auto elem_rt = TryLookupUnpackedElemPackedType(*node.base, env, pkg_envs);
                elem_rt.has_value()) {
              for (const ResolvedStructField& sf : elem_rt->struct_fields) {
                if (sf.name == node.member) {
                  return AggregateConstValue::MakeLogic(ExtractPackedBitsSigned(
                      *blv, static_cast<int64_t>(sf.lsb_offset), sf.width, sf.is_signed, false));
                }
              }
            }
          }
          if ((node.member == "size" || node.member == "num") &&
              (base.IsArray() || base.IsAssoc())) {
            return AggregateConstValue::MakeLogic(
                Logic4::FromI64(32u, static_cast<int64_t>(AggregateSize(base)), true));
          }
          if (node.member == "len" && base.IsString()) {
            return AggregateConstValue::MakeLogic(
                Logic4::FromI64(32u, static_cast<int64_t>(base.AsString()->size()), true));
          }
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration,
                          sv::Format("unknown constant aggregate field '{}'", node.member), e.loc));
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          if (node.base == nullptr || node.index == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration, "malformed constant index expression", e.loc));
          }
          if (auto pslice =
                  TryResolvePackedSlice(e, env, pkg_envs, /*require_value=*/true, mut_env);
              pslice.has_value() && pslice->value != nullptr) {
            return AggregateConstValue::MakeLogic(ExtractPackedBitsSigned(
                *pslice->value, pslice->bit_lsb, pslice->width, pslice->is_signed, pslice->oob));
          }
          SV_ASSIGN_OR_RETURN(
              AggregateConstValue base,
              EvalElabAggregateConst(*node.base, env, pkg_envs, nullptr, nullptr, mut_env));
          if (base.IsAssoc()) {
            SV_ASSIGN_OR_RETURN(
                AggregateConstValue kv,
                EvalElabAggregateConst(*node.index, env, pkg_envs, nullptr, nullptr, mut_env));
            const std::string key = CanonicalAssocKey(kv);
            if (const AggregateConstValue* found = IndexAggregate(base, key); found != nullptr) {
              return *found;
            }
            return AggregateConstValue::MakeLogic(Logic4::Zero(32u, true));
          }
          if (const auto* arr = base.AsArray(); arr != nullptr) {
            SV_ASSIGN_OR_RETURN(
                AggregateConstValue iv,
                EvalElabAggregateConst(*node.index, env, pkg_envs, nullptr, nullptr, mut_env));
            int64_t idx = 0;
            if (iv.IsUnbounded()) {
              idx = arr->EffectiveRightBound();
            } else {
              auto sc = ToConstValue(iv);
              if (!sc.has_value()) {
                return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                                   "non-scalar array index", node.index->loc));
              }
              SV_ASSIGN_OR_RETURN(Logic4 lv, ExpectLogicConst(std::move(*sc), node.index->loc));
              const auto wide = lv.Resize(64, lv.IsSigned()).ToU64();
              if (!wide.has_value()) {
                return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                                   "array index contains X/Z", node.index->loc));
              }
              idx = static_cast<int64_t>(*wide);
            }
            if (const AggregateConstValue* found = IndexAggregate(base, idx); found != nullptr) {
              return *found;
            }
            return AggregateConstValue::MakeLogic(Logic4::Zero(32u, false));
          }
          if (const auto* sv = base.AsString(); sv != nullptr) {
            SV_ASSIGN_OR_RETURN(const int64_t idx, EvalElabConstI64(*node.index, env, pkg_envs));
            if (idx < 0 || static_cast<size_t>(idx) >= sv->size()) {
              return AggregateConstValue::MakeLogic(Logic4::Zero(8u, false));
            }
            return AggregateConstValue::MakeLogic(
                Logic4::FromU64(8u, static_cast<uint8_t>((*sv)[static_cast<size_t>(idx)]), false));
          }
          if (const auto* lv = base.AsLogic(); lv != nullptr) {
            SV_ASSIGN_OR_RETURN(const int64_t idx, EvalElabConstI64(*node.index, env, pkg_envs));
            if (idx < 0 || std::cmp_greater_equal(idx, lv->Width())) {
              return AggregateConstValue::MakeLogic(Logic4::AllX(1u, false));
            }
            return AggregateConstValue::MakeLogic(Bit1Const(lv->Bit(static_cast<uint32_t>(idx))));
          }
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "cannot index non-indexable constant", e.loc));
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          if (node.base == nullptr || node.lhs == nullptr || node.rhs == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration, "malformed constant slice expression", e.loc));
          }
          if (auto pslice =
                  TryResolvePackedSlice(e, env, pkg_envs, /*require_value=*/true, mut_env);
              pslice.has_value() && pslice->value != nullptr) {
            return AggregateConstValue::MakeLogic(ExtractPackedBitsSigned(
                *pslice->value, pslice->bit_lsb, pslice->width, pslice->is_signed, pslice->oob));
          }
          SV_ASSIGN_OR_RETURN(
              AggregateConstValue base,
              EvalElabAggregateConst(*node.base, env, pkg_envs, nullptr, nullptr, mut_env));
          if (const auto* arr = base.AsArray(); arr != nullptr) {
            auto eval_bound = [&](const Expr& be) -> Result<int64_t> {
              SV_ASSIGN_OR_RETURN(ConstValue bcv, EvalElabConst(be, env, pkg_envs, std::nullopt,
                                                                std::nullopt, mut_env));
              if (std::holds_alternative<UnboundedConst>(bcv)) {
                return arr->EffectiveRightBound();
              }
              SV_ASSIGN_OR_RETURN(Logic4 lv, ExpectLogicConst(std::move(bcv), be.loc));
              const auto wide = lv.Resize(64, lv.IsSigned()).ToU64();
              if (!wide.has_value()) {
                return std::unexpected(
                    Error::Make(ErrorCode::kElaboration, "slice bound contains X/Z", be.loc));
              }
              return static_cast<int64_t>(*wide);
            };
            SV_ASSIGN_OR_RETURN(const int64_t lhs_v, eval_bound(*node.lhs));
            SV_ASSIGN_OR_RETURN(const int64_t rhs_v, eval_bound(*node.rhs));
            int64_t left_i = lhs_v;
            int64_t right_i = rhs_v;
            if (node.kind == SliceKind::kIndexedPlus) {
              const int64_t w = std::max<int64_t>(1, rhs_v);
              left_i = lhs_v;
              right_i = lhs_v + w - 1;
            } else if (node.kind == SliceKind::kIndexedMinus) {
              const int64_t w = std::max<int64_t>(1, rhs_v);
              left_i = lhs_v - w + 1;
              right_i = lhs_v;
            }
            SV_ASSIGN_OR_RETURN(ArrayValue sliced,
                                SliceAggregateArray(base, left_i, right_i, e.loc));
            return AggregateConstValue::MakeArray(std::move(sliced));
          }
          SV_ASSIGN_OR_RETURN(ConstValue cv,
                              EvalElabConst(e, env, pkg_envs, std::nullopt, std::nullopt, mut_env));
          return FromConstValue(std::move(cv));
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          if (node.callee == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration, "null callee in constant expression", e.loc));
          }
          if (const auto* mem = std::get_if<MemberExpr>(&node.callee->node); mem != nullptr) {
            return EvalAggregateMethodCall(node, *mem, env, pkg_envs, e.loc, mut_env);
          }
          if (const auto* id = std::get_if<IdentExpr>(&node.callee->node); id != nullptr) {
            if (!id->name.empty() && id->name[0] == '$') {
              SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(e, env, pkg_envs, std::nullopt,
                                                               std::nullopt, mut_env));
              return FromConstValue(std::move(cv));
            }
            return EvalElabConstFuncCallAggregate(node, *id, env, pkg_envs, e.loc, 0, mut_env);
          }
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration, "unsupported function call in constant expression", e.loc));
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          SV_ASSIGN_OR_RETURN(
              Logic4 c, ExpectLogicConst(EvalElabConst(*node.cond, env, pkg_envs, std::nullopt,
                                                       std::nullopt, mut_env),
                                         e.loc));
          if (c.IsTrue() || c.IsKnown()) {
            return EvalElabAggregateConst(c.IsTrue() ? *node.then_expr : *node.else_expr, env,
                                          pkg_envs, target_type, target_dims, mut_env);
          }
          SV_ASSIGN_OR_RETURN(ConstValue cv,
                              EvalElabConst(e, env, pkg_envs, std::nullopt, std::nullopt, mut_env));
          return FromConstValue(std::move(cv));
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          // IEEE 1800-2023 §10.10: unpacked array concatenation (`{T8, T4}`, `{T8, elem}`) when
          // targeting an unpacked array/queue/dynamic array or when any operand is an unpacked
          // array; otherwise fall back to packed bit concatenation.
          const bool unpacked_target = (target_dims != nullptr && !target_dims->empty());
          std::vector<AggregateConstValue> evaluated;
          evaluated.reserve(node.elements.size());
          bool any_array = false;
          uint32_t max_rank = 0;
          for (const ExprPtr& el : node.elements) {
            if (el == nullptr) {
              continue;
            }
            SV_ASSIGN_OR_RETURN(
                AggregateConstValue ev,
                EvalElabAggregateConst(*el, env, pkg_envs, nullptr, nullptr, mut_env));
            const uint32_t rk = AggregateArrayRank(ev);
            if (rk > 0u) {
              any_array = true;
              max_rank = std::max(max_rank, rk);
            }
            evaluated.push_back(std::move(ev));
          }
          if (unpacked_target || any_array) {
            ArrayValue out;
            const uint32_t target_rank = unpacked_target
                                             ? static_cast<uint32_t>(target_dims->size())
                                             : std::max<uint32_t>(1u, max_rank);
            const bool leaf_scalar = (!unpacked_target || target_dims->size() == 1u);
            if (unpacked_target) {
              const ResolvedUnpackedDim& d0 = (*target_dims)[0];
              out.is_queue = (d0.kind == RangeDim::Kind::kQueue);
              out.is_dynamic = (d0.kind == RangeDim::Kind::kDynamic);
              out.left_bound = (out.is_queue || out.is_dynamic) ? 0 : d0.left;
              out.right_bound =
                  (out.is_queue || out.is_dynamic) ? -1 : (d0.count > 0u ? d0.right : -1);
            } else {
              out.left_bound = 0;
            }
            for (AggregateConstValue& ev : evaluated) {
              const uint32_t rk = AggregateArrayRank(ev);
              if (ev.IsArray() && rk == target_rank) {
                for (AggregateConstValue& sub : ev.AsArray()->elements) {
                  out.elements.push_back(leaf_scalar
                                             ? CoerceConcatScalar(std::move(sub), target_type)
                                             : std::move(sub));
                }
              } else {
                out.elements.push_back(leaf_scalar ? CoerceConcatScalar(std::move(ev), target_type)
                                                   : std::move(ev));
              }
            }
            if (!unpacked_target || out.is_queue || out.is_dynamic || out.right_bound < 0) {
              out.left_bound = 0;
              out.right_bound =
                  out.elements.empty() ? -1 : static_cast<int32_t>(out.elements.size()) - 1;
            }
            return AggregateConstValue::MakeArray(std::move(out));
          }
          SV_ASSIGN_OR_RETURN(ConstValue cv,
                              EvalElabConst(e, env, pkg_envs, std::nullopt, std::nullopt, mut_env));
          return FromConstValue(std::move(cv));
        } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
          // IEEE 1800-2023 §10.10 / §11.4.12.1: unpacked array replication (`{N{SUB_ARR}}`,
          // `{N{e0, e1}}`) when targeting an unpacked array/queue/dynamic array or when any
          // operand evaluates to an unpacked array; otherwise fall back to packed/string
          // replication.
          constexpr uint32_t kMaxReplicateDepth = 16u;
          constexpr size_t kMaxReplicateElements = 4096u;
          struct ReplicateDepthGuard {
            uint32_t& depth;
            explicit ReplicateDepthGuard(uint32_t& d) noexcept : depth(d) { ++depth; }
            ~ReplicateDepthGuard() noexcept { --depth; }
          };
          static thread_local uint32_t replicate_depth = 0u;
          if (replicate_depth >= kMaxReplicateDepth) {
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration,
                            "unpacked array replication nesting depth limit exceeded", e.loc));
          }
          ReplicateDepthGuard depth_guard(replicate_depth);

          if (node.count == nullptr) {
            return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                               "missing replication count expression", e.loc));
          }
          SV_ASSIGN_OR_RETURN(const int64_t cnt, EvalElabConstI64(*node.count, env, pkg_envs));
          if (cnt < 0) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration,
                sv::Format("negative replication multiplier {} is illegal (IEEE 1800-2023 "
                           "§11.4.12.1)",
                           cnt),
                e.loc));
          }
          const bool unpacked_target = (target_dims != nullptr && !target_dims->empty());
          std::vector<AggregateConstValue> evaluated;
          evaluated.reserve(node.elements.size());
          bool any_array = false;
          uint32_t max_rank = 0;
          for (const ExprPtr& el : node.elements) {
            if (el == nullptr) {
              continue;
            }
            SV_ASSIGN_OR_RETURN(
                AggregateConstValue ev,
                EvalElabAggregateConst(*el, env, pkg_envs, nullptr, nullptr, mut_env));
            const uint32_t rk = AggregateArrayRank(ev);
            if (rk > 0u) {
              any_array = true;
              max_rank = std::max(max_rank, rk);
            }
            evaluated.push_back(std::move(ev));
          }
          if (unpacked_target || any_array) {
            ArrayValue out;
            const uint32_t target_rank = unpacked_target
                                             ? static_cast<uint32_t>(target_dims->size())
                                             : std::max<uint32_t>(1u, max_rank);
            const bool leaf_scalar = (!unpacked_target || target_dims->size() == 1u);
            if (unpacked_target) {
              const ResolvedUnpackedDim& d0 = (*target_dims)[0];
              out.is_queue = (d0.kind == RangeDim::Kind::kQueue);
              out.is_dynamic = (d0.kind == RangeDim::Kind::kDynamic);
              out.left_bound = (out.is_queue || out.is_dynamic) ? 0 : d0.left;
              out.right_bound =
                  (out.is_queue || out.is_dynamic) ? -1 : (d0.count > 0u ? d0.right : -1);
            } else {
              out.left_bound = 0;
            }
            std::vector<AggregateConstValue> unit;
            for (AggregateConstValue& ev : evaluated) {
              const uint32_t rk = AggregateArrayRank(ev);
              if (ev.IsArray() && rk == target_rank) {
                const auto& sub_elems = ev.AsArray()->elements;
                if (sub_elems.size() > kMaxReplicateElements - unit.size()) {
                  return std::unexpected(
                      Error::Make(ErrorCode::kElaboration,
                                  "unpacked array replication element limit exceeded", e.loc));
                }
                for (AggregateConstValue& sub : ev.AsArray()->elements) {
                  unit.push_back(leaf_scalar ? CoerceConcatScalar(std::move(sub), target_type)
                                             : std::move(sub));
                }
              } else {
                if (unit.size() >= kMaxReplicateElements) {
                  return std::unexpected(
                      Error::Make(ErrorCode::kElaboration,
                                  "unpacked array replication element limit exceeded", e.loc));
                }
                unit.push_back(leaf_scalar ? CoerceConcatScalar(std::move(ev), target_type)
                                           : std::move(ev));
              }
            }
            const auto repeat_count = static_cast<uint64_t>(cnt);
            if (repeat_count > 0u && !unit.empty()) {
              if (repeat_count > kMaxReplicateElements / unit.size()) {
                return std::unexpected(
                    Error::Make(ErrorCode::kElaboration,
                                "unpacked array replication element limit exceeded", e.loc));
              }
              out.elements.reserve(static_cast<size_t>(repeat_count) * unit.size());
              for (uint64_t r = 0; r < repeat_count; ++r) {
                if (r + 1u == repeat_count) {
                  for (AggregateConstValue& item : unit) {
                    out.elements.push_back(std::move(item));
                  }
                } else {
                  for (const AggregateConstValue& item : unit) {
                    out.elements.push_back(item);
                  }
                }
              }
            }
            if (!unpacked_target || out.is_queue || out.is_dynamic || out.right_bound < 0) {
              out.left_bound = 0;
              out.right_bound =
                  out.elements.empty() ? -1 : static_cast<int32_t>(out.elements.size()) - 1;
            }
            return AggregateConstValue::MakeArray(std::move(out));
          }
          SV_ASSIGN_OR_RETURN(ConstValue cv,
                              EvalElabConst(e, env, pkg_envs, std::nullopt, std::nullopt, mut_env));
          return FromConstValue(std::move(cv));
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          if (node.target_type == "const") {
            return EvalElabAggregateConst(*node.operand, env, pkg_envs, target_type, target_dims,
                                          mut_env);
          }
          SV_ASSIGN_OR_RETURN(ConstValue cv,
                              EvalElabConst(e, env, pkg_envs, std::nullopt, std::nullopt, mut_env));
          return FromConstValue(std::move(cv));
        } else {
          SV_ASSIGN_OR_RETURN(ConstValue cv,
                              EvalElabConst(e, env, pkg_envs, std::nullopt, std::nullopt, mut_env));
          return FromConstValue(std::move(cv));
        }
      },
      e.node);
}

const ElabScopeEnv* ResolveScopedConstEnv(
    std::string_view package_scope, std::span<const ScopeSegmentView> scope_chain,
    const ElabScopeEnv& env, const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  if (package_scope.empty() && scope_chain.empty()) {
    return &env;
  }

  ClassConstTable* cct = env.FindClassConstTable();

  auto invoke_lazy_single = [&](std::string_view seg_name) -> const ElabScopeEnv* {
    if (cct == nullptr || !cct->lazy_resolve) {
      return nullptr;
    }
    if (!scope_chain.empty()) {
      return cct->lazy_resolve(scope_chain, env);
    }
    const ScopeSegmentView single_seg{.name = seg_name, .param_args = {}};
    return cct->lazy_resolve(std::span<const ScopeSegmentView>(&single_seg, 1u), env);
  };

  // Case 1: Single unparameterized scope segment (`pkg::X`, `Cls::PARAM`, `alias_t::PARAM`,
  // `$unit::X`). Keep package (`pkg_envs`) and class (`ClassConstTable`) namespaces isolated:
  //   1. `$unit` -> root compilation-unit scope.
  //   2. Direct/local class or typedef alias (or explicit `import pkg::Cls;`) in `env`.
  //   3. Package in `pkg_envs` (so wildcard imports never silently hijack a package name).
  //   4. Wildcard-imported class or typedef alias (`import pkg::*;`) in `env`.
  //   5. Lazy class resolver fallback (unmaterialized or default-parameterized class).
  const bool is_single_unparam =
      scope_chain.empty() || (scope_chain.size() == 1u && scope_chain[0].param_args.empty());
  if (is_single_unparam) {
    const std::string_view seg_name = !scope_chain.empty() ? scope_chain[0].name : package_scope;
    if (seg_name.empty()) {
      return &env;
    }
    if (seg_name == "$unit") {
      const ElabScopeEnv* root = &env;
      while (root->parent != nullptr) {
        root = root->parent;
      }
      return root;
    }
    const ScopedConstAlias* innermost =
        env.FindScopedConstAlias(seg_name, /*include_wildcard=*/true);
    if (innermost != nullptr && !innermost->is_wildcard) {
      if (cct != nullptr) {
        if (const ElabScopeEnv* hit = cct->Find(innermost->target_key); hit != nullptr) {
          return hit;
        }
        if (const ElabScopeEnv* hit = invoke_lazy_single(seg_name); hit != nullptr) {
          return hit;
        }
      }
    }
    if (const auto pit = pkg_envs.find(std::string(seg_name)); pit != pkg_envs.end()) {
      return &pit->second;
    }
    if (innermost != nullptr) {
      if (cct != nullptr) {
        if (const ElabScopeEnv* hit = cct->Find(innermost->target_key); hit != nullptr) {
          return hit;
        }
      }
    }
    if (const ElabScopeEnv* hit = invoke_lazy_single(seg_name); hit != nullptr) {
      return hit;
    }
    return nullptr;
  }

  // Case 2: Multi-segment chain (`pkg::Cls::PARAM`, `pkg::alias_t::PARAM`,
  // `pkg::Cls#(N)::Inner#(M)::PARAM`) or parameterized single segment (`Cls#(N)::PARAM`).
  if (cct != nullptr) {
    if (scope_chain.size() == 2u && scope_chain[0].param_args.empty() &&
        scope_chain[1].param_args.empty() &&
        env.FindScopedConstAlias(scope_chain[0].name, /*include_wildcard=*/false) == nullptr) {
      if (const auto pit = pkg_envs.find(std::string(scope_chain[0].name)); pit != pkg_envs.end()) {
        if (const ScopedConstAlias* alias =
                pit->second.FindScopedConstAlias(scope_chain[1].name, /*include_wildcard=*/true);
            alias != nullptr) {
          if (const ElabScopeEnv* hit = cct->Find(alias->target_key); hit != nullptr) {
            return hit;
          }
        }
      }
    }
    if (cct->lazy_resolve) {
      return cct->lazy_resolve(scope_chain, env);
    }
  }
  return nullptr;
}

const ElabScopeEnv* ResolveScopedConstEnv(
    std::string_view package_scope, std::span<const ScopeSegment> scope_chain,
    const ElabScopeEnv& env, const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  if (scope_chain.empty()) {
    return ResolveScopedConstEnv(package_scope, std::span<const ScopeSegmentView>{}, env, pkg_envs);
  }
  std::vector<ScopeSegmentView> views;
  views.reserve(scope_chain.size());
  for (const ScopeSegment& s : scope_chain) {
    views.push_back(ScopeSegmentView{
        .name = s.name,
        .param_args = std::span<const ClassParamArg>(s.param_args.data(), s.param_args.size()),
    });
  }
  return ResolveScopedConstEnv(package_scope, views, env, pkg_envs);
}

Result<uint32_t> EvalTypeBitWidthElab(
    const DataType& dt, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  uint32_t base_w = 1;
  if (dt.is_type_op && dt.type_op_expr != nullptr) {
    const InferredExprTypeElab inferred =
        InferExprTypeWithUnpackedElab(*dt.type_op_expr, env, pkg_envs);
    uint64_t total_bits = inferred.type.width;
    for (const ResolvedUnpackedDim& ud : inferred.unpacked_dims) {
      if ((ud.kind == RangeDim::Kind::kRange || ud.kind == RangeDim::Kind::kSize) &&
          ud.count > 0u) {
        if (total_bits <= std::numeric_limits<uint32_t>::max() / ud.count) {
          total_bits *= ud.count;
        }
      }
    }
    return static_cast<uint32_t>(total_bits);
  }
  switch (dt.kind) {
    case BaseTypeKind::kLogic:
    case BaseTypeKind::kBit:
      base_w = 1;
      break;
    case BaseTypeKind::kByte:
      base_w = 8;
      break;
    case BaseTypeKind::kShortint:
      base_w = 16;
      break;
    case BaseTypeKind::kInt:
    case BaseTypeKind::kInteger:
      base_w = 32;
      break;
    case BaseTypeKind::kLongint:
    case BaseTypeKind::kTime:
    case BaseTypeKind::kReal:
      base_w = 64;
      break;
    case BaseTypeKind::kVoid:
      base_w = 0;
      break;
    case BaseTypeKind::kEnum:
      if (dt.enum_base != nullptr) {
        SV_ASSIGN_OR_RETURN(base_w, EvalTypeBitWidthElab(*dt.enum_base, env, pkg_envs));
      } else {
        base_w = 32;
      }
      break;
    case BaseTypeKind::kStructPacked: {
      uint32_t sum = 0;
      for (const StructFieldDecl& f : dt.struct_fields) {
        SV_ASSIGN_OR_RETURN(const uint32_t fw, EvalTypeBitWidthElab(*f.type, env, pkg_envs));
        sum += fw;
      }
      base_w = std::max<uint32_t>(1u, sum);
      break;
    }
    case BaseTypeKind::kUnionPacked:
    case BaseTypeKind::kUnionTagged: {
      uint32_t max_w = 0;
      for (const StructFieldDecl& f : dt.struct_fields) {
        if (f.type->kind == BaseTypeKind::kVoid) {
          continue;
        }
        SV_ASSIGN_OR_RETURN(const uint32_t fw, EvalTypeBitWidthElab(*f.type, env, pkg_envs));
        max_w = std::max(max_w, fw);
      }
      if (dt.kind == BaseTypeKind::kUnionTagged) {
        const uint32_t tw = std::max<uint32_t>(1u, Clog2U64(dt.struct_fields.size()));
        base_w = std::max<uint32_t>(1u, tw + max_w);
      } else {
        base_w = std::max<uint32_t>(1u, max_w);
      }
      break;
    }
    case BaseTypeKind::kNamed: {
      const ElabScopeEnv* lookup = &env;
      if (!dt.package_name.empty() || !dt.scope_segments.empty()) {
        if (dt.scope_segments.empty()) {
          lookup = ResolveScopedConstEnv(dt.package_name, std::span<const ScopeSegmentView>{}, env,
                                         pkg_envs);
        } else if (dt.package_name.empty() || (dt.scope_segments[0].name == dt.package_name &&
                                               dt.scope_segments[0].param_args.empty())) {
          lookup = ResolveScopedConstEnv(
              "", std::span<const ScopeSegment>(dt.scope_segments.data(), dt.scope_segments.size()),
              env, pkg_envs);
        } else {
          std::vector<ScopeSegmentView> combined;
          combined.reserve(dt.scope_segments.size() + 1u);
          combined.push_back(ScopeSegmentView{.name = dt.package_name, .param_args = {}});
          for (const ScopeSegment& s : dt.scope_segments) {
            combined.push_back(ScopeSegmentView{
                .name = s.name,
                .param_args =
                    std::span<const ClassParamArg>(s.param_args.data(), s.param_args.size()),
            });
          }
          lookup = ResolveScopedConstEnv("", combined, env, pkg_envs);
        }
      }
      if (lookup != nullptr) {
        if (const ResolvedType* tv = lookup->FindTypedef(dt.type_name); tv != nullptr) {
          uint64_t total_bits = tv->width;
          for (const ResolvedUnpackedDim& ud : tv->unpacked_dims) {
            if ((ud.kind == RangeDim::Kind::kRange || ud.kind == RangeDim::Kind::kSize) &&
                ud.count > 0u) {
              if (total_bits <= std::numeric_limits<uint32_t>::max() / ud.count) {
                total_bits *= ud.count;
              }
            }
          }
          base_w = static_cast<uint32_t>(total_bits);
          break;
        }
      }
      base_w = 32;
      break;
    }
    default:
      base_w = 32;
      break;
  }
  uint32_t total = base_w;
  if (!dt.packed_dims.empty()) {
    if (dt.kind == BaseTypeKind::kLogic || dt.kind == BaseTypeKind::kBit) {
      total = 1;
    }
    for (const RangeDim& d : dt.packed_dims) {
      if (d.kind == RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
        SV_ASSIGN_OR_RETURN(const int64_t hi, EvalElabConstI64(*d.msb, env, pkg_envs));
        SV_ASSIGN_OR_RETURN(const int64_t lo, EvalElabConstI64(*d.lsb, env, pkg_envs));
        const auto span_opt = sv::base::CheckedRangeSpan(hi, lo);
        if (!span_opt.has_value()) {
          return std::unexpected(
              Error::Make(ErrorCode::kInvalidWidth, "$bits dimension range exceeds maximum width"));
        }
        total *= *span_opt;
      } else if (d.kind == RangeDim::Kind::kSize && d.msb != nullptr) {
        SV_ASSIGN_OR_RETURN(const int64_t sz, EvalElabConstI64(*d.msb, env, pkg_envs));
        total *= static_cast<uint32_t>(std::max<int64_t>(1, sz));
      }
    }
  }
  return total;
}

ResolvedType InferExprResolvedTypeElab(
    const Expr& expr, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  auto make_vec = [](uint32_t width, bool is_signed, bool four_state) {
    ResolvedType rt;
    rt.kind = four_state ? BaseTypeKind::kLogic : BaseTypeKind::kBit;
    rt.width = std::max<uint32_t>(1u, width);
    rt.msb = static_cast<int32_t>(rt.width - 1u);
    rt.lsb = 0;
    rt.is_signed = is_signed;
    rt.is_packed = true;
    rt.four_state = four_state;
    return rt;
  };
  return std::visit(
      [&](const auto& node) -> ResolvedType {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IntLiteralExpr>) {
          Bit4 fb = Bit4::kZero;
          if (IsUnsizedFillRaw(node.raw, fb)) {
            return make_vec(1u, false, true);
          }
          if (node.raw.find('\'') == std::string::npos) {
            ResolvedType rt = make_vec(32u, true, false);
            rt.kind = BaseTypeKind::kInt;
            return rt;
          }
          if (auto parsed = Logic4::ParseSvLiteral(node.raw); parsed.has_value()) {
            return make_vec(parsed->Width(), parsed->IsSigned(), true);
          }
          return make_vec(32u, true, false);
        } else if constexpr (std::is_same_v<T, RealLiteralExpr>) {
          ResolvedType rt;
          rt.kind = BaseTypeKind::kReal;
          rt.width = 64u;
          rt.is_signed = true;
          rt.is_packed = false;
          rt.four_state = false;
          return rt;
        } else if constexpr (std::is_same_v<T, TimeLiteralExpr>) {
          ResolvedType rt = make_vec(64u, false, true);
          rt.kind = BaseTypeKind::kTime;
          return rt;
        } else if constexpr (std::is_same_v<T, StringLiteralExpr>) {
          ResolvedType rt;
          rt.kind = BaseTypeKind::kString;
          rt.width = 64u;
          rt.is_packed = false;
          rt.four_state = false;
          return rt;
        } else if constexpr (std::is_same_v<T, IdentExpr>) {
          const bool is_std_process_scope =
              (node.package_scope == "process" && node.scope_chain.size() <= 1u) ||
              (node.scope_chain.size() == 2u && node.scope_chain[0].name == "std" &&
               node.scope_chain[1].name == "process");
          if (is_std_process_scope &&
              (node.name == "FINISHED" || node.name == "RUNNING" || node.name == "WAITING" ||
               node.name == "SUSPENDED" || node.name == "KILLED")) {
            ResolvedType rt;
            rt.kind = BaseTypeKind::kEnum;
            rt.width = 32u;
            rt.is_signed = true;
            rt.four_state = false;
            rt.type_name = "std::process::state";
            return rt;
          }
          const ElabScopeEnv* lookup =
              ResolveScopedConstEnv(node.package_scope, node.scope_chain, env, pkg_envs);
          for (const ElabScopeEnv* cur = lookup; cur != nullptr; cur = cur->parent) {
            const auto* r = cur->RareOrNull();
            if (r != nullptr) {
              if (!r->var_types.empty()) {
                if (const auto vit = r->var_types.find(node.name); vit != r->var_types.end()) {
                  return vit->second;
                }
              }
              if (!r->param_types.empty()) {
                if (const auto ptit = r->param_types.find(node.name);
                    ptit != r->param_types.end()) {
                  return ptit->second;
                }
              }
            }
            if (!cur->params.empty()) {
              if (const auto pit2 = cur->params.find(node.name); pit2 != cur->params.end()) {
                if (const auto* lv = std::get_if<Logic4>(&pit2->second); lv != nullptr) {
                  return make_vec(lv->Width(), lv->IsSigned(), true);
                }
                if (std::holds_alternative<double>(pit2->second)) {
                  ResolvedType rt;
                  rt.kind = BaseTypeKind::kReal;
                  rt.width = 64u;
                  rt.is_signed = true;
                  rt.is_packed = false;
                  rt.four_state = false;
                  return rt;
                }
                if (std::holds_alternative<std::string>(pit2->second)) {
                  ResolvedType rt;
                  rt.kind = BaseTypeKind::kString;
                  rt.width = 64u;
                  rt.is_packed = false;
                  rt.four_state = false;
                  return rt;
                }
              }
            }
            if (r != nullptr) {
              if (!r->enums.empty()) {
                if (const auto eit = r->enums.find(node.name); eit != r->enums.end()) {
                  return make_vec(eit->second.Width(), eit->second.IsSigned(), true);
                }
              }
              if (!r->typedefs.empty()) {
                if (const auto tit = r->typedefs.find(node.name); tit != r->typedefs.end()) {
                  return tit->second;
                }
              }
            }
          }
          return make_vec(1u, false, true);
        } else if constexpr (std::is_same_v<T, MemberExpr> || std::is_same_v<T, SliceExpr> ||
                             std::is_same_v<T, IndexExpr>) {
          return InferExprTypeWithUnpackedElab(expr, env, pkg_envs).type;
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          ResolvedType op = node.operand != nullptr
                                ? InferExprResolvedTypeElab(*node.operand, env, pkg_envs)
                                : make_vec(1u, false, true);
          if (node.op == UnaryOp::kPlus || node.op == UnaryOp::kMinus ||
              node.op == UnaryOp::kBitNot) {
            return op;
          }
          return make_vec(1u, false, op.four_state);
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          ResolvedType lt = node.lhs != nullptr
                                ? InferExprResolvedTypeElab(*node.lhs, env, pkg_envs)
                                : make_vec(1u, false, true);
          const ResolvedType rt = node.rhs != nullptr
                                      ? InferExprResolvedTypeElab(*node.rhs, env, pkg_envs)
                                      : make_vec(1u, false, true);
          const bool four = lt.four_state || rt.four_state;
          switch (node.op) {
            case BinaryOp::kLogAnd:
            case BinaryOp::kLogOr:
            case BinaryOp::kImplies:
            case BinaryOp::kIff:
            case BinaryOp::kEq:
            case BinaryOp::kNeq:
            case BinaryOp::kCaseEq:
            case BinaryOp::kCaseNeq:
            case BinaryOp::kWildEq:
            case BinaryOp::kWildNeq:
            case BinaryOp::kLt:
            case BinaryOp::kLe:
            case BinaryOp::kGt:
            case BinaryOp::kGe:
              return make_vec(1u, false, four);
            case BinaryOp::kShl:
            case BinaryOp::kShr:
            case BinaryOp::kAShl:
            case BinaryOp::kAShr:
            case BinaryOp::kPow:
              return lt;
            default: {
              if (lt.kind == BaseTypeKind::kReal || rt.kind == BaseTypeKind::kReal) {
                ResolvedType rr;
                rr.kind = BaseTypeKind::kReal;
                rr.is_shortreal =
                    (lt.kind == BaseTypeKind::kReal && rt.kind == BaseTypeKind::kReal &&
                     lt.is_shortreal && rt.is_shortreal);
                rr.width = rr.is_shortreal ? 32u : 64u;
                rr.is_signed = true;
                rr.is_packed = false;
                rr.four_state = false;
                return rr;
              }
              return make_vec(std::max(lt.width, rt.width), lt.is_signed && rt.is_signed, four);
            }
          }
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          const ResolvedType tt = node.then_expr != nullptr
                                      ? InferExprResolvedTypeElab(*node.then_expr, env, pkg_envs)
                                      : make_vec(1u, false, true);
          const ResolvedType et = node.else_expr != nullptr
                                      ? InferExprResolvedTypeElab(*node.else_expr, env, pkg_envs)
                                      : make_vec(1u, false, true);
          return make_vec(std::max(tt.width, et.width), tt.is_signed && et.is_signed,
                          tt.four_state || et.four_state);
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          uint32_t sum = 0u;
          bool four = false;
          for (const ExprPtr& el : node.elements) {
            if (el != nullptr) {
              const ResolvedType elt = InferExprResolvedTypeElab(*el, env, pkg_envs);
              sum += elt.width;
              four = four || elt.four_state;
            }
          }
          return make_vec(std::max<uint32_t>(1u, sum), false, four);
        } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
          const int64_t cnt =
              node.count != nullptr ? EvalElabConstI64(*node.count, env, pkg_envs).value_or(1) : 1;
          uint32_t unit = 0u;
          bool four = false;
          for (const ExprPtr& el : node.elements) {
            if (el != nullptr) {
              const ResolvedType elt = InferExprResolvedTypeElab(*el, env, pkg_envs);
              unit += elt.width;
              four = four || elt.four_state;
            }
          }
          const uint32_t w =
              static_cast<uint32_t>(std::max<int64_t>(1, cnt)) * std::max<uint32_t>(1u, unit);
          return make_vec(w, false, four);
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          if (node.target_data_type != nullptr) {
            if (auto crt = ResolveDataTypeElab(*node.target_data_type, env, pkg_envs);
                crt.has_value()) {
              return *crt;
            }
          }
          if (node.target_type == "signed" || node.target_type == "unsigned") {
            ResolvedType op = node.operand != nullptr
                                  ? InferExprResolvedTypeElab(*node.operand, env, pkg_envs)
                                  : make_vec(32u, true, true);
            op.is_signed = (node.target_type == "signed");
            return op;
          }
          if (!node.target_type.empty()) {
            DataType dt;
            dt.kind = BaseTypeKind::kNamed;
            dt.type_name = node.target_type;
            dt.package_name = node.package_scope;
            if (node.target_type == "int") {
              dt.kind = BaseTypeKind::kInt;
            } else if (node.target_type == "byte") {
              dt.kind = BaseTypeKind::kByte;
            } else if (node.target_type == "shortint") {
              dt.kind = BaseTypeKind::kShortint;
            } else if (node.target_type == "longint") {
              dt.kind = BaseTypeKind::kLongint;
            } else if (node.target_type == "integer") {
              dt.kind = BaseTypeKind::kInteger;
            } else if (node.target_type == "bit") {
              dt.kind = BaseTypeKind::kBit;
            } else if (node.target_type == "logic") {
              dt.kind = BaseTypeKind::kLogic;
            } else if (node.target_type == "real") {
              dt.kind = BaseTypeKind::kReal;
            }
            if (auto crt = ResolveDataTypeElab(dt, env, pkg_envs); crt.has_value()) {
              return *crt;
            }
          }
          if (node.width_expr != nullptr) {
            if (auto w = EvalElabConstI64(*node.width_expr, env, pkg_envs); w.has_value()) {
              const ResolvedType op = node.operand != nullptr
                                          ? InferExprResolvedTypeElab(*node.operand, env, pkg_envs)
                                          : make_vec(1u, false, true);
              return make_vec(static_cast<uint32_t>(std::max<int64_t>(1, *w)), op.is_signed,
                              op.four_state);
            }
          }
          return make_vec(32u, true, true);
        } else if constexpr (std::is_same_v<T, TypeArgExpr>) {
          if (node.type != nullptr) {
            if (auto rt = ResolveDataTypeElab(*node.type, env, pkg_envs); rt.has_value()) {
              return *rt;
            }
          }
          return make_vec(1u, false, true);
        } else if constexpr (std::is_same_v<T, TypeOpExpr>) {
          if (auto rt = ResolveTypeOpElab(node, env, pkg_envs); rt.has_value()) {
            return *rt;
          }
          return make_vec(1u, false, true);
        } else if constexpr (std::is_same_v<T, InsideExpr>) {
          return make_vec(1u, false, true);
        } else {
          return make_vec(32u, true, false);
        }
      },
      expr.node);
}

InferredExprTypeElab InferExprTypeWithUnpackedElab(
    const Expr& expr, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  auto make_vec = [](uint32_t width, bool is_signed, bool four_state) {
    ResolvedType rt;
    rt.kind = four_state ? BaseTypeKind::kLogic : BaseTypeKind::kBit;
    rt.width = std::max<uint32_t>(1u, width);
    rt.msb = static_cast<int32_t>(rt.width - 1u);
    rt.lsb = 0;
    rt.is_signed = is_signed;
    rt.is_packed = true;
    rt.four_state = four_state;
    return rt;
  };
  if (const auto* id = std::get_if<IdentExpr>(&expr.node); id != nullptr) {
    const ElabScopeEnv* lookup =
        ResolveScopedConstEnv(id->package_scope, id->scope_chain, env, pkg_envs);
    for (const ElabScopeEnv* cur = lookup; cur != nullptr; cur = cur->parent) {
      const auto* r = cur->RareOrNull();
      if (r != nullptr) {
        if (!r->var_types.empty()) {
          if (const auto vit = r->var_types.find(id->name); vit != r->var_types.end()) {
            std::vector<ResolvedUnpackedDim> combined_udims;
            if (!r->var_unpacked_dims.empty()) {
              if (const auto uit = r->var_unpacked_dims.find(id->name);
                  uit != r->var_unpacked_dims.end()) {
                combined_udims = uit->second;
              }
            }
            ResolvedType vt = vit->second;
            if (!vt.unpacked_dims.empty()) {
              combined_udims.insert(combined_udims.end(), vt.unpacked_dims.begin(),
                                    vt.unpacked_dims.end());
              vt.unpacked_dims.clear();
            }
            return InferredExprTypeElab{
                .type = std::move(vt),
                .unpacked_dims = std::move(combined_udims),
            };
          }
        }
        if (!r->aggregate_params.empty()) {
          if (const auto agit = r->aggregate_params.find(id->name);
              agit != r->aggregate_params.end() &&
              (agit->second.IsArray() || agit->second.IsAssoc())) {
            std::vector<ResolvedUnpackedDim> udims;
            const AggregateConstValue* a_cur = &agit->second;
            while (a_cur != nullptr && (a_cur->IsArray() || a_cur->IsAssoc())) {
              if (const auto* arr = a_cur->AsArray(); arr != nullptr) {
                ResolvedUnpackedDim rd;
                if (arr->is_queue) {
                  rd.kind = RangeDim::Kind::kQueue;
                } else if (arr->is_dynamic) {
                  rd.kind = RangeDim::Kind::kDynamic;
                } else {
                  rd.kind = RangeDim::Kind::kRange;
                }
                rd.left = arr->left_bound;
                rd.right = static_cast<int32_t>(arr->EffectiveRightBound());
                rd.count = static_cast<uint32_t>(arr->elements.size());
                udims.push_back(std::move(rd));
                a_cur = !arr->elements.empty() ? &arr->elements.front() : nullptr;
              } else if (const auto* assoc = a_cur->AsAssoc(); assoc != nullptr) {
                ResolvedUnpackedDim rd;
                rd.kind = RangeDim::Kind::kAssociative;
                rd.assoc_key_type = assoc->key_type;
                rd.count = static_cast<uint32_t>(assoc->entries.size());
                udims.push_back(std::move(rd));
                a_cur = !assoc->entries.empty() ? &assoc->entries.begin()->second : nullptr;
              }
            }
            ResolvedType elem_rt;
            bool found_pt = false;
            if (!r->param_types.empty()) {
              if (const auto ptit = r->param_types.find(id->name); ptit != r->param_types.end()) {
                elem_rt = ptit->second;
                found_pt = true;
              }
            }
            if (!found_pt && a_cur != nullptr) {
              if (const auto* lv = a_cur->AsLogic(); lv != nullptr) {
                elem_rt = make_vec(lv->Width(), lv->IsSigned(), true);
              } else if (a_cur->IsString()) {
                elem_rt.kind = BaseTypeKind::kString;
                elem_rt.width = 64u;
                elem_rt.is_packed = false;
                elem_rt.four_state = false;
              } else if (a_cur->IsDouble()) {
                elem_rt.kind = BaseTypeKind::kReal;
                elem_rt.width = 64u;
                elem_rt.is_signed = true;
                elem_rt.is_packed = false;
                elem_rt.four_state = false;
              }
            }
            return InferredExprTypeElab{.type = std::move(elem_rt),
                                        .unpacked_dims = std::move(udims)};
          }
        }
        if (!r->array_params.empty()) {
          if (const auto ait = r->array_params.find(id->name); ait != r->array_params.end()) {
            std::vector<ResolvedUnpackedDim> udims;
            const auto cnt = static_cast<uint32_t>(ait->second.size());
            udims.push_back(ResolvedUnpackedDim{
                .kind = RangeDim::Kind::kRange,
                .left = 0,
                .right = cnt > 0u ? static_cast<int32_t>(cnt) - 1 : -1,
                .count = cnt,
                .assoc_key_type = {},
            });
            ResolvedType elem_rt;
            bool found_pt = false;
            if (!r->param_types.empty()) {
              if (const auto ptit = r->param_types.find(id->name); ptit != r->param_types.end()) {
                elem_rt = ptit->second;
                found_pt = true;
              }
            }
            if (!found_pt && !ait->second.empty()) {
              if (const auto* lv = std::get_if<Logic4>(&ait->second.front()); lv != nullptr) {
                elem_rt = make_vec(lv->Width(), lv->IsSigned(), true);
              }
            }
            return InferredExprTypeElab{.type = std::move(elem_rt),
                                        .unpacked_dims = std::move(udims)};
          }
        }
      }
      if ((!cur->params.empty() && cur->params.contains(id->name)) ||
          (r != nullptr && ((!r->param_types.empty() && r->param_types.contains(id->name)) ||
                            (!r->enums.empty() && r->enums.contains(id->name)) ||
                            (!r->typedefs.empty() && r->typedefs.contains(id->name))))) {
        break;
      }
    }
    ResolvedType rt = InferExprResolvedTypeElab(expr, env, pkg_envs);
    std::vector<ResolvedUnpackedDim> udims = std::move(rt.unpacked_dims);
    rt.unpacked_dims.clear();
    return InferredExprTypeElab{.type = std::move(rt), .unpacked_dims = std::move(udims)};
  }
  if (const auto* mem = std::get_if<MemberExpr>(&expr.node); mem != nullptr) {
    if (mem->base != nullptr) {
      const InferredExprTypeElab bt = InferExprTypeWithUnpackedElab(*mem->base, env, pkg_envs);
      if (bt.unpacked_dims.empty() && bt.type.packed_dims.empty()) {
        for (const ResolvedStructField& sf : bt.type.struct_fields) {
          if (sf.name == mem->member) {
            return InferredExprTypeElab{.type = FieldToResolvedType(sf),
                                        .unpacked_dims = sf.unpacked_dims};
          }
        }
      }
    }
    if (const ResolveHierTypeFn* hier_fn = env.FindResolveHierType();
        hier_fn != nullptr && *hier_fn) {
      auto format_hier_path = [&](const Expr& node, auto& self) -> std::optional<std::string> {
        if (const auto* id = std::get_if<IdentExpr>(&node.node); id != nullptr) {
          if (!id->package_scope.empty() || !id->scope_chain.empty()) {
            return std::nullopt;
          }
          return id->name;
        }
        if (const auto* m = std::get_if<MemberExpr>(&node.node);
            m != nullptr && m->base != nullptr) {
          auto base_s = self(*m->base, self);
          if (!base_s.has_value()) {
            return std::nullopt;
          }
          *base_s += '.';
          *base_s += m->member;
          return base_s;
        }
        if (const auto* ix = std::get_if<IndexExpr>(&node.node);
            ix != nullptr && ix->base != nullptr && ix->index != nullptr) {
          auto base_s = self(*ix->base, self);
          if (!base_s.has_value()) {
            return std::nullopt;
          }
          auto idx_v = EvalElabConstI64(*ix->index, env, pkg_envs);
          if (!idx_v.has_value()) {
            return std::nullopt;
          }
          *base_s += '[';
          *base_s += std::to_string(*idx_v);
          *base_s += ']';
          return base_s;
        }
        return std::nullopt;
      };
      if (auto hpath = format_hier_path(expr, format_hier_path); hpath.has_value()) {
        if (auto resolved = (*hier_fn)(*hpath); resolved.has_value()) {
          return std::move(*resolved);
        }
      }
    }
    return InferredExprTypeElab{.type = make_vec(1u, false, true), .unpacked_dims = {}};
  }
  if (const auto* sl = std::get_if<SliceExpr>(&expr.node); sl != nullptr) {
    InferredExprTypeElab bt =
        sl->base != nullptr
            ? InferExprTypeWithUnpackedElab(*sl->base, env, pkg_envs)
            : InferredExprTypeElab{.type = make_vec(1u, false, true), .unpacked_dims = {}};
    uint32_t span = 1u;
    if (sl->kind == SliceKind::kConstRange && sl->lhs != nullptr && sl->rhs != nullptr) {
      const auto hi = EvalElabConstI64(*sl->lhs, env, pkg_envs);
      const auto lo = EvalElabConstI64(*sl->rhs, env, pkg_envs);
      if (hi.has_value() && lo.has_value()) {
        span = sv::base::ClampedRangeSpan(*hi, *lo);
      }
    } else if (sl->rhs != nullptr) {
      const auto rw = EvalElabConstI64(*sl->rhs, env, pkg_envs);
      if (rw.has_value() && *rw > 0) {
        span = static_cast<uint32_t>(*rw);
      }
    }
    if (!bt.unpacked_dims.empty()) {
      bt.unpacked_dims.front() = ResolvedUnpackedDim{
          .kind = RangeDim::Kind::kRange,
          .left = static_cast<int32_t>(span > 0u ? span - 1u : 0u),
          .right = 0,
          .count = span,
          .assoc_key_type = {},
      };
      return bt;
    }
    const bool has_sub_elem =
        !bt.type.packed_dims.empty() &&
        (bt.type.packed_dims.size() > 1u || bt.type.packed_elem_width > 0u ||
         !bt.type.struct_fields.empty() || bt.type.packed_elem_signed_mask != 0u);
    if (has_sub_elem) {
      const auto [d_msb, d_lsb] = bt.type.packed_dims.front();
      const uint32_t d_span = std::max<uint32_t>(1u, sv::base::ClampedRangeSpan(d_msb, d_lsb));
      const uint32_t elem_w = bt.type.packed_elem_width > 0u
                                  ? bt.type.packed_elem_width
                                  : std::max<uint32_t>(1u, bt.type.width / d_span);
      ResolvedType sub = std::move(bt.type);
      sub.packed_dims.front() = {static_cast<int32_t>(span > 0u ? span - 1u : 0u), 0};
      const uint64_t wide = static_cast<uint64_t>(span) * static_cast<uint64_t>(elem_w);
      sub.width = static_cast<uint32_t>(
          std::clamp<uint64_t>(wide, 1u, std::numeric_limits<uint32_t>::max()));
      sub.msb = static_cast<int32_t>(sub.width - 1u);
      sub.lsb = 0;
      sub.is_signed = false;
      sub.packed_elem_width =
          (sub.packed_dims.size() > 1u || !sub.struct_fields.empty() || elem_w > 1u) ? elem_w : 0u;
      return InferredExprTypeElab{.type = std::move(sub), .unpacked_dims = {}};
    }
    return InferredExprTypeElab{.type = make_vec(span, false, bt.type.four_state),
                                .unpacked_dims = {}};
  }
  if (const auto* idx = std::get_if<IndexExpr>(&expr.node); idx != nullptr) {
    InferredExprTypeElab bt =
        idx->base != nullptr
            ? InferExprTypeWithUnpackedElab(*idx->base, env, pkg_envs)
            : InferredExprTypeElab{.type = make_vec(1u, false, true), .unpacked_dims = {}};
    if (!bt.unpacked_dims.empty()) {
      bt.unpacked_dims.erase(bt.unpacked_dims.begin());
      return bt;
    }
    const bool has_sub_elem =
        !bt.type.packed_dims.empty() &&
        (bt.type.packed_dims.size() > 1u || bt.type.packed_elem_width > 0u ||
         !bt.type.struct_fields.empty() || bt.type.packed_elem_signed_mask != 0u);
    if (has_sub_elem) {
      const auto [d_msb, d_lsb] = bt.type.packed_dims.front();
      const uint32_t d_span = std::max<uint32_t>(1u, sv::base::ClampedRangeSpan(d_msb, d_lsb));
      const uint32_t elem_w = bt.type.packed_elem_width > 0u
                                  ? bt.type.packed_elem_width
                                  : std::max<uint32_t>(1u, bt.type.width / d_span);
      const bool elem_signed = (bt.type.packed_elem_signed_mask & 1ULL) != 0u;
      ResolvedType sub = std::move(bt.type);
      sub.packed_dims.erase(sub.packed_dims.begin());
      sub.packed_elem_signed_mask >>= 1u;
      sub.width = elem_w;
      sub.is_signed = elem_signed;
      if (!sub.packed_dims.empty()) {
        const auto [n_msb, n_lsb] = sub.packed_dims.front();
        const uint32_t n_span = std::max<uint32_t>(1u, sv::base::ClampedRangeSpan(n_msb, n_lsb));
        const bool still_multi =
            sub.packed_dims.size() > 1u || !sub.struct_fields.empty() || elem_w > n_span;
        sub.msb = still_multi ? static_cast<int32_t>(elem_w - 1u) : n_msb;
        sub.lsb = still_multi ? 0 : n_lsb;
        sub.packed_elem_width = still_multi ? std::max<uint32_t>(1u, elem_w / n_span) : 0u;
      } else {
        sub.msb = static_cast<int32_t>(elem_w - 1u);
        sub.lsb = 0;
        sub.packed_elem_width = 0u;
      }
      return InferredExprTypeElab{.type = std::move(sub), .unpacked_dims = {}};
    }
    return InferredExprTypeElab{.type = make_vec(1u, false, bt.type.four_state),
                                .unpacked_dims = {}};
  }
  ResolvedType rt = InferExprResolvedTypeElab(expr, env, pkg_envs);
  std::vector<ResolvedUnpackedDim> udims = std::move(rt.unpacked_dims);
  rt.unpacked_dims.clear();
  return InferredExprTypeElab{.type = std::move(rt), .unpacked_dims = std::move(udims)};
}

Result<ResolvedType> ResolveTypeOpElab(
    const TypeOpExpr& top, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  if (top.data_type != nullptr) {
    return ResolveDataTypeElab(*top.data_type, env, pkg_envs);
  }
  if (top.expr != nullptr) {
    if (const auto* id = std::get_if<IdentExpr>(&top.expr->node); id != nullptr) {
      const ElabScopeEnv* lookup = &env;
      if (!id->package_scope.empty()) {
        if (const auto pit = pkg_envs.find(id->package_scope); pit != pkg_envs.end()) {
          lookup = &pit->second;
        }
      }
      if (const ResolvedType* tv = lookup->FindTypedef(id->name); tv != nullptr) {
        return *tv;
      }
    }
    InferredExprTypeElab inferred = InferExprTypeWithUnpackedElab(*top.expr, env, pkg_envs);
    inferred.type.unpacked_dims = std::move(inferred.unpacked_dims);
    return inferred.type;
  }
  return ResolvedType{};
}

bool AreTypesMatchingElab(const ResolvedType& a, const ResolvedType& b) noexcept {
  auto canonical_kind = [](const ResolvedType& rt) noexcept -> BaseTypeKind {
    switch (rt.kind) {
      case BaseTypeKind::kBit:
      case BaseTypeKind::kByte:
      case BaseTypeKind::kShortint:
      case BaseTypeKind::kInt:
      case BaseTypeKind::kLongint:
        return BaseTypeKind::kBit;
      case BaseTypeKind::kLogic:
      case BaseTypeKind::kInteger:
      case BaseTypeKind::kTime:
        return BaseTypeKind::kLogic;
      default:
        return rt.kind;
    }
  };
  const BaseTypeKind ka = canonical_kind(a);
  const BaseTypeKind kb = canonical_kind(b);
  if (ka != kb) {
    return false;
  }
  if (a.width != b.width || a.is_signed != b.is_signed || a.four_state != b.four_state ||
      a.is_packed != b.is_packed || a.is_shortreal != b.is_shortreal || a.is_union != b.is_union ||
      a.is_tagged_union != b.is_tagged_union) {
    return false;
  }
  if (ka == BaseTypeKind::kNamed || ka == BaseTypeKind::kVirtualInterface) {
    if (a.type_name != b.type_name || a.modport_name != b.modport_name) {
      return false;
    }
  }
  if (a.struct_fields.size() != b.struct_fields.size()) {
    return false;
  }
  for (size_t i = 0; i < a.struct_fields.size(); ++i) {
    const ResolvedStructField& fa = a.struct_fields[i];
    const ResolvedStructField& fb = b.struct_fields[i];
    if (fa.name != fb.name || fa.width != fb.width || fa.lsb_offset != fb.lsb_offset ||
        fa.is_signed != fb.is_signed || fa.four_state != fb.four_state ||
        fa.is_packed != fb.is_packed) {
      return false;
    }
  }
  if (a.enum_members.size() != b.enum_members.size()) {
    return false;
  }
  for (size_t i = 0; i < a.enum_members.size(); ++i) {
    if (a.enum_members[i].first != b.enum_members[i].first ||
        a.enum_members[i].second != b.enum_members[i].second) {
      return false;
    }
  }
  if (a.unpacked_dims.size() != b.unpacked_dims.size()) {
    return false;
  }
  for (size_t i = 0; i < a.unpacked_dims.size(); ++i) {
    const ResolvedUnpackedDim& da = a.unpacked_dims[i];
    const ResolvedUnpackedDim& db = b.unpacked_dims[i];
    if (da.kind != db.kind || da.left != db.left || da.right != db.right || da.count != db.count ||
        da.assoc_key_type != db.assoc_key_type) {
      return false;
    }
  }
  return true;
}

}  // namespace sv::sema::detail
