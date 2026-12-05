#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "elab_eval.hpp"
#include "sv/base/format.hpp"

namespace sv::sema::detail {

using namespace sv::syntax;
using sv::syntax::NetKind;

namespace {

constexpr uint32_t kMaxConstFuncDepth = 32;
constexpr uint32_t kMaxConstFuncSteps = 4096;

void PackBitsAt(Logic4& dst, const Logic4& src, uint32_t lsb_offset, uint32_t width) noexcept {
  const Logic4 resized = src.Resize(width, false);
  for (uint32_t b = 0; b < width && (lsb_offset + b) < dst.Width(); ++b) {
    dst.SetBit(lsb_offset + b, resized.Bit(b));
  }
}

Logic4 ExtractBitsAt(const Logic4& src, uint32_t lsb_offset, uint32_t width) {
  Logic4 out = Logic4::Zero(std::max<uint32_t>(1u, width), false);
  for (uint32_t b = 0; b < width; ++b) {
    const uint32_t idx = lsb_offset + b;
    out.SetBit(b, idx < src.Width() ? src.Bit(idx) : Bit4::kZero);
  }
  return out;
}

Result<ConstValue> EvalPatternForStruct(
    const AssignPatternExpr& pat, const ResolvedType& rt, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc) {
  Logic4 out = Logic4::Zero(rt.width, rt.is_signed);

  // Apply explicit `default:` item first if present.
  for (const PatternItem& item : pat.items) {
    if (item.key.has_value() && *item.key == "default" && item.value != nullptr) {
      SV_ASSIGN_OR_RETURN(ConstValue dv, EvalElabConst(*item.value, env, pkg_envs));
      if (const auto* lv = std::get_if<Logic4>(&dv); lv != nullptr) {
        for (const ResolvedStructField& f : rt.struct_fields) {
          PackBitsAt(out, *lv, f.lsb_offset, f.width);
        }
      }
      break;
    }
  }

  size_t pos_idx = 0;
  for (const PatternItem& item : pat.items) {
    if (item.value == nullptr) {
      continue;
    }
    if (item.key.has_value() && *item.key == "default") {
      continue;
    }
    const ResolvedStructField* field = nullptr;
    if (item.key.has_value()) {
      const std::string& key_name = item.key.value();
      for (const ResolvedStructField& f : rt.struct_fields) {
        if (f.name == key_name) {
          field = &f;
          break;
        }
      }
    } else if (pos_idx < rt.struct_fields.size()) {
      field = &rt.struct_fields[pos_idx++];
    }
    if (field == nullptr) {
      continue;
    }
    ConstValue fv;
    if (const auto* nested = std::get_if<AssignPatternExpr>(&item.value->node);
        nested != nullptr && !field->sub_fields.empty()) {
      ResolvedType sub_rt;
      sub_rt.width = field->width;
      sub_rt.is_signed = field->is_signed;
      sub_rt.struct_fields = field->sub_fields;
      sub_rt.packed_elem_width = field->packed_elem_width;
      SV_ASSIGN_OR_RETURN(fv, EvalElabAssignPattern(*nested, &sub_rt, env, pkg_envs, loc));
    } else {
      SV_ASSIGN_OR_RETURN(fv, EvalElabConst(*item.value, env, pkg_envs));
    }
    if (const auto* lv = std::get_if<Logic4>(&fv); lv != nullptr) {
      PackBitsAt(out, *lv, field->lsb_offset, field->width);
    }
  }
  return ConstValue{std::move(out)};
}

enum class FlowKind : uint8_t { kNormal, kReturn, kBreak, kContinue };

struct ConstExecState {
  ElabScopeEnv env;
  const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs;
  uint32_t depth = 0;
  uint32_t steps = 0;
  FlowKind flow = FlowKind::kNormal;
  std::optional<ConstValue> ret_val;
};

Status ExecConstStmt(const Stmt& stmt, ConstExecState& st);

Result<int64_t> ApplyCompoundI64(BinaryOp op, int64_t a, int64_t b) {
  switch (op) {
    case BinaryOp::kAdd:
      return a + b;
    case BinaryOp::kSub:
      return a - b;
    case BinaryOp::kMul:
      return a * b;
    case BinaryOp::kDiv:
      return b != 0 ? (a / b) : 0;
    case BinaryOp::kMod:
      return b != 0 ? (a % b) : 0;
    case BinaryOp::kBitAnd:
      return static_cast<int64_t>(static_cast<uint64_t>(a) & static_cast<uint64_t>(b));
    case BinaryOp::kBitOr:
      return static_cast<int64_t>(static_cast<uint64_t>(a) | static_cast<uint64_t>(b));
    case BinaryOp::kBitXor:
      return static_cast<int64_t>(static_cast<uint64_t>(a) ^ static_cast<uint64_t>(b));
    case BinaryOp::kShl:
    case BinaryOp::kAShl:
      return static_cast<int64_t>(static_cast<uint64_t>(a) << (static_cast<uint64_t>(b) & 63u));
    case BinaryOp::kShr:
      return static_cast<int64_t>(static_cast<uint64_t>(a) >> (static_cast<uint64_t>(b) & 63u));
    default:
      return b;
  }
}

Status ExecConstStmt(const Stmt& stmt, ConstExecState& st) {
  if (st.flow != FlowKind::kNormal) {
    return OkStatus();
  }
  if (++st.steps > kMaxConstFuncSteps) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "constant function exceeded step limit", stmt.loc));
  }
  return std::visit(
      [&](const auto& node) -> Status {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, EmptyStmt>) {
          return OkStatus();
        } else if constexpr (std::is_same_v<T, BlockStmt>) {
          for (const VarDecl& lv : node.local_vars) {
            if (lv.init != nullptr) {
              SV_ASSIGN_OR_RETURN(ConstValue iv, EvalElabConst(*lv.init, st.env, st.pkg_envs));
              st.env.params.insert_or_assign(lv.name, std::move(iv));
            } else {
              st.env.params.insert_or_assign(lv.name, Logic4::Zero(32, true));
            }
          }
          for (const StmtPtr& sub : node.stmts) {
            if (sub != nullptr) {
              SV_RETURN_IF_ERROR(ExecConstStmt(*sub, st));
              if (st.flow != FlowKind::kNormal) {
                break;
              }
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
          if (node.lhs == nullptr || node.rhs == nullptr) {
            return OkStatus();
          }
          SV_ASSIGN_OR_RETURN(ConstValue rv, EvalElabConst(*node.rhs, st.env, st.pkg_envs));
          if (const auto* id = std::get_if<IdentExpr>(&node.lhs->node); id != nullptr) {
            if (node.compound_op.has_value()) {
              SV_ASSIGN_OR_RETURN(const int64_t cur,
                                  EvalElabConstI64(*node.lhs, st.env, st.pkg_envs));
              SV_ASSIGN_OR_RETURN(const int64_t rhs_i,
                                  EvalElabConstI64(*node.rhs, st.env, st.pkg_envs));
              SV_ASSIGN_OR_RETURN(const int64_t nv,
                                  ApplyCompoundI64(*node.compound_op, cur, rhs_i));
              st.env.params.insert_or_assign(id->name, Logic4::FromI64(64, nv, true));
            } else {
              st.env.params.insert_or_assign(id->name, std::move(rv));
            }
            return OkStatus();
          }
          return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                             "unsupported lvalue in constant function", stmt.loc));
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
          if (node.expr == nullptr) {
            return OkStatus();
          }
          if (const auto* ae = std::get_if<AssignExpr>(&node.expr->node);
              ae != nullptr && ae->lhs != nullptr && ae->rhs != nullptr) {
            if (const auto* id = std::get_if<IdentExpr>(&ae->lhs->node); id != nullptr) {
              if (ae->compound_op.has_value()) {
                SV_ASSIGN_OR_RETURN(const int64_t cur,
                                    EvalElabConstI64(*ae->lhs, st.env, st.pkg_envs));
                SV_ASSIGN_OR_RETURN(const int64_t rhs_i,
                                    EvalElabConstI64(*ae->rhs, st.env, st.pkg_envs));
                SV_ASSIGN_OR_RETURN(const int64_t nv,
                                    ApplyCompoundI64(*ae->compound_op, cur, rhs_i));
                st.env.params.insert_or_assign(id->name, Logic4::FromI64(64, nv, true));
              } else {
                SV_ASSIGN_OR_RETURN(ConstValue rv, EvalElabConst(*ae->rhs, st.env, st.pkg_envs));
                st.env.params.insert_or_assign(id->name, std::move(rv));
              }
              return OkStatus();
            }
          }
          if (const auto* u = std::get_if<UnaryExpr>(&node.expr->node); u != nullptr) {
            if (u->operand != nullptr) {
              if (const auto* id = std::get_if<IdentExpr>(&u->operand->node); id != nullptr) {
                if (u->op == UnaryOp::kPreInc || u->op == UnaryOp::kPostInc ||
                    u->op == UnaryOp::kPreDec || u->op == UnaryOp::kPostDec) {
                  SV_ASSIGN_OR_RETURN(const int64_t cur,
                                      EvalElabConstI64(*u->operand, st.env, st.pkg_envs));
                  const int64_t delta =
                      (u->op == UnaryOp::kPreInc || u->op == UnaryOp::kPostInc) ? 1 : -1;
                  st.env.params.insert_or_assign(id->name, Logic4::FromI64(64, cur + delta, true));
                  return OkStatus();
                }
              }
            }
          }
          if (const auto* call = std::get_if<CallExpr>(&node.expr->node);
              call != nullptr && call->callee != nullptr) {
            if (const auto* cid = std::get_if<IdentExpr>(&call->callee->node); cid != nullptr) {
              if (cid->name == "$fatal" || cid->name == "$error") {
                return std::unexpected(
                    Error::Make(ErrorCode::kElaboration,
                                sv::Format("constant function invoked {}", cid->name), stmt.loc));
              }
              if (!cid->name.empty() && cid->name[0] == '$') {
                return OkStatus();
              }
            }
          }
          auto ignored = EvalElabConst(*node.expr, st.env, st.pkg_envs);
          if (!ignored.has_value()) {
            return std::unexpected(std::move(ignored).error());
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          SV_ASSIGN_OR_RETURN(const int64_t c, EvalElabConstI64(*node.cond, st.env, st.pkg_envs));
          if (c != 0) {
            if (node.then_branch != nullptr) {
              SV_RETURN_IF_ERROR(ExecConstStmt(*node.then_branch, st));
            }
          } else if (node.else_branch != nullptr) {
            SV_RETURN_IF_ERROR(ExecConstStmt(*node.else_branch, st));
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          SV_ASSIGN_OR_RETURN(const int64_t sel,
                              EvalElabConstI64(*node.selector, st.env, st.pkg_envs));
          const CaseItem* def_item = nullptr;
          for (const CaseItem& ci : node.items) {
            if (ci.is_default) {
              def_item = &ci;
              continue;
            }
            for (const ExprPtr& pat : ci.patterns) {
              if (pat == nullptr) {
                continue;
              }
              SV_ASSIGN_OR_RETURN(const int64_t pv, EvalElabConstI64(*pat, st.env, st.pkg_envs));
              if (pv == sel) {
                if (ci.body != nullptr) {
                  return ExecConstStmt(*ci.body, st);
                }
                return OkStatus();
              }
            }
          }
          if (def_item != nullptr && def_item->body != nullptr) {
            return ExecConstStmt(*def_item->body, st);
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, WhileStmt>) {
          while (true) {
            if (!node.is_do_while) {
              SV_ASSIGN_OR_RETURN(const int64_t c,
                                  EvalElabConstI64(*node.cond, st.env, st.pkg_envs));
              if (c == 0) {
                break;
              }
            }
            if (node.body != nullptr) {
              SV_RETURN_IF_ERROR(ExecConstStmt(*node.body, st));
            }
            if (st.flow == FlowKind::kReturn) {
              break;
            }
            if (st.flow == FlowKind::kBreak) {
              st.flow = FlowKind::kNormal;
              break;
            }
            if (st.flow == FlowKind::kContinue) {
              st.flow = FlowKind::kNormal;
            }
            if (node.is_do_while) {
              SV_ASSIGN_OR_RETURN(const int64_t c,
                                  EvalElabConstI64(*node.cond, st.env, st.pkg_envs));
              if (c == 0) {
                break;
              }
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ForStmt>) {
          for (const VarDecl& iv : node.init_vars) {
            if (iv.init != nullptr) {
              SV_ASSIGN_OR_RETURN(ConstValue v, EvalElabConst(*iv.init, st.env, st.pkg_envs));
              st.env.params.insert_or_assign(iv.name, std::move(v));
            } else {
              st.env.params.insert_or_assign(iv.name, Logic4::Zero(32, true));
            }
          }
          for (const StmtPtr& is : node.init_stmts) {
            if (is != nullptr) {
              SV_RETURN_IF_ERROR(ExecConstStmt(*is, st));
            }
          }
          while (true) {
            if (node.cond != nullptr) {
              SV_ASSIGN_OR_RETURN(const int64_t c,
                                  EvalElabConstI64(*node.cond, st.env, st.pkg_envs));
              if (c == 0) {
                break;
              }
            }
            if (node.body != nullptr) {
              SV_RETURN_IF_ERROR(ExecConstStmt(*node.body, st));
            }
            if (st.flow == FlowKind::kReturn) {
              break;
            }
            if (st.flow == FlowKind::kBreak) {
              st.flow = FlowKind::kNormal;
              break;
            }
            if (st.flow == FlowKind::kContinue) {
              st.flow = FlowKind::kNormal;
            }
            for (const StmtPtr& ss : node.step_stmts) {
              if (ss != nullptr) {
                SV_RETURN_IF_ERROR(ExecConstStmt(*ss, st));
              }
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ForeachStmt>) {
          std::vector<std::pair<int64_t, int64_t>> dims;
          if (node.array_expr != nullptr) {
            if (const auto* id = std::get_if<IdentExpr>(&node.array_expr->node); id != nullptr) {
              const ElabScopeEnv* lookup = &st.env;
              if (!id->package_scope.empty()) {
                if (const auto pit = st.pkg_envs.find(id->package_scope);
                    pit != st.pkg_envs.end()) {
                  lookup = &pit->second;
                }
              }
              if (const auto ait = lookup->array_params.find(id->name);
                  ait != lookup->array_params.end() && !ait->second.empty()) {
                dims.emplace_back(0, static_cast<int64_t>(ait->second.size()) - 1);
              }
              if (const auto ptit = lookup->param_types.find(id->name);
                  ptit != lookup->param_types.end()) {
                for (const auto& [hi, lo] : ptit->second.packed_dims) {
                  dims.emplace_back(hi, lo);
                }
                if (ptit->second.packed_dims.empty() && dims.empty() && ptit->second.width > 1u) {
                  dims.emplace_back(ptit->second.msb, ptit->second.lsb);
                }
              } else if (dims.empty()) {
                if (const auto pit = lookup->params.find(id->name); pit != lookup->params.end()) {
                  if (const auto* lv = std::get_if<Logic4>(&pit->second);
                      lv != nullptr && lv->Width() > 0u) {
                    dims.emplace_back(static_cast<int64_t>(lv->Width()) - 1, 0);
                  }
                }
              }
            }
          }
          auto run_dim = [&](const auto& self, size_t d) -> Status {
            if (d >= node.loop_vars.size()) {
              if (node.body != nullptr) {
                return ExecConstStmt(*node.body, st);
              }
              return OkStatus();
            }
            const std::string& lvar = node.loop_vars[d];
            if (lvar.empty()) {
              // IEEE §12.7.3: omitted loop variable performs no iteration for this dimension,
              // passing straight through to inner dimensions.
              return self(self, d + 1u);
            }
            if (d >= dims.size()) {
              return OkStatus();
            }
            const int64_t left = dims[d].first;
            const int64_t right = dims[d].second;
            const int64_t step = (left <= right) ? 1 : -1;
            for (int64_t v = left;; v += step) {
              st.env.params.insert_or_assign(lvar, Logic4::FromI64(32, v, true));
              SV_RETURN_IF_ERROR(self(self, d + 1u));
              if (st.flow == FlowKind::kReturn) {
                break;
              }
              if (st.flow == FlowKind::kBreak) {
                st.flow = FlowKind::kNormal;
                break;
              }
              if (st.flow == FlowKind::kContinue) {
                st.flow = FlowKind::kNormal;
              }
              if (v == right) {
                break;
              }
            }
            return OkStatus();
          };
          return run_dim(run_dim, 0u);
        } else if constexpr (std::is_same_v<T, RepeatStmt>) {
          SV_ASSIGN_OR_RETURN(const int64_t cnt,
                              EvalElabConstI64(*node.count, st.env, st.pkg_envs));
          for (int64_t i = 0; i < cnt; ++i) {
            if (node.body != nullptr) {
              SV_RETURN_IF_ERROR(ExecConstStmt(*node.body, st));
            }
            if (st.flow == FlowKind::kReturn) {
              break;
            }
            if (st.flow == FlowKind::kBreak) {
              st.flow = FlowKind::kNormal;
              break;
            }
            if (st.flow == FlowKind::kContinue) {
              st.flow = FlowKind::kNormal;
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
          if (node.value != nullptr) {
            SV_ASSIGN_OR_RETURN(ConstValue rv, EvalElabConst(*node.value, st.env, st.pkg_envs));
            st.ret_val = std::move(rv);
          }
          st.flow = FlowKind::kReturn;
          return OkStatus();
        } else if constexpr (std::is_same_v<T, BreakStmt>) {
          st.flow = FlowKind::kBreak;
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ContinueStmt>) {
          st.flow = FlowKind::kContinue;
          return OkStatus();
        } else {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration, "unsupported statement in constant function", stmt.loc));
        }
      },
      stmt.node);
}

}  // namespace

Result<ConstValue> EvalElabConstFuncCall(
    const CallExpr& call, const IdentExpr& callee_id, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc, uint32_t depth) {
  if (depth >= kMaxConstFuncDepth) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "constant function recursion depth exceeded", loc));
  }
  const ElabScopeEnv* lookup = &env;
  if (!callee_id.package_scope.empty()) {
    const auto pit = pkg_envs.find(callee_id.package_scope);
    if (pit == pkg_envs.end()) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          sv::Format("unknown package '{}' in constant function call", callee_id.package_scope),
          loc));
    }
    lookup = &pit->second;
  }
  const auto fit = lookup->functions.find(callee_id.name);
  if (fit == lookup->functions.end() || fit->second == nullptr || fit->second->is_task) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        sv::Format("unsupported function call '{}' in constant expression", callee_id.name), loc));
  }
  const SubprogramDecl& fn = *fit->second;
  ConstExecState st{.env = *lookup, .pkg_envs = pkg_envs, .depth = depth + 1};

  // Bind formal parameters (positional, named, or default).
  for (size_t i = 0; i < fn.args.size(); ++i) {
    const SubprogramArg& formal = fn.args[i];
    const Expr* arg_expr = nullptr;
    for (size_t j = 0; j < call.args.size(); ++j) {
      if (j < call.arg_names.size() && !call.arg_names[j].empty()) {
        if (call.arg_names[j] == formal.name) {
          arg_expr = call.args[j].get();
          break;
        }
      } else if (j == i) {
        arg_expr = call.args[j].get();
        break;
      }
    }
    if (arg_expr == nullptr) {
      arg_expr = formal.default_value.get();
    }
    if (arg_expr != nullptr) {
      SV_ASSIGN_OR_RETURN(ConstValue av, EvalElabConst(*arg_expr, env, pkg_envs));
      st.env.params.insert_or_assign(formal.name, std::move(av));
    } else {
      st.env.params.insert_or_assign(formal.name, Logic4::Zero(32, true));
    }
  }

  st.env.params.insert_or_assign(fn.name, Logic4::Zero(32, true));
  for (const VarDecl& lv : fn.local_vars) {
    if (lv.init != nullptr) {
      SV_ASSIGN_OR_RETURN(ConstValue iv, EvalElabConst(*lv.init, st.env, pkg_envs));
      st.env.params.insert_or_assign(lv.name, std::move(iv));
    } else {
      st.env.params.insert_or_assign(lv.name, Logic4::Zero(32, true));
    }
  }

  for (const StmtPtr& s : fn.body) {
    if (s != nullptr) {
      SV_RETURN_IF_ERROR(ExecConstStmt(*s, st));
      if (st.flow == FlowKind::kReturn) {
        break;
      }
    }
  }
  if (st.ret_val.has_value()) {
    return std::move(*st.ret_val);
  }
  if (const auto rit = st.env.params.find(fn.name); rit != st.env.params.end()) {
    return rit->second;
  }
  return ConstValue{Logic4::Zero(32, true)};
}

Result<ConstValue> EvalElabAssignPattern(
    const AssignPatternExpr& pat, const ResolvedType* target_type, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc) {
  ResolvedType local_rt;
  if (target_type == nullptr) {
    if (!pat.target_type.empty()) {
      const ElabScopeEnv* lookup = &env;
      if (!pat.package_scope.empty()) {
        if (const auto pit = pkg_envs.find(pat.package_scope); pit != pkg_envs.end()) {
          lookup = &pit->second;
        }
      }
      if (const auto tit = lookup->typedefs.find(pat.target_type); tit != lookup->typedefs.end()) {
        target_type = &tit->second;
      }
    } else if (pat.target_data_type != nullptr) {
      if (auto tw = EvalTypeBitWidthElab(*pat.target_data_type, env, pkg_envs); tw.has_value()) {
        local_rt.kind = pat.target_data_type->kind;
        local_rt.width = std::max<uint32_t>(1u, *tw);
        local_rt.is_signed = pat.target_data_type->is_signed;
        target_type = &local_rt;
      }
    }
  }
  if (target_type != nullptr && target_type->packed_elem_width > 0u) {
    const uint32_t ew = target_type->packed_elem_width;
    const uint32_t count = std::max<uint32_t>(1u, target_type->width / ew);
    Logic4 out = Logic4::Zero(target_type->width, target_type->is_signed);
    ResolvedType elem_rt;
    elem_rt.width = ew;
    elem_rt.is_signed = target_type->is_signed;
    elem_rt.struct_fields = target_type->struct_fields;
    for (const PatternItem& item : pat.items) {
      if (item.key.has_value() && *item.key == "default" && item.value != nullptr) {
        SV_ASSIGN_OR_RETURN(ConstValue dv, EvalElabConst(*item.value, env, pkg_envs, ew));
        if (const auto* lv = std::get_if<Logic4>(&dv); lv != nullptr) {
          for (uint32_t idx = 0; idx < count; ++idx) {
            PackBitsAt(out, *lv, idx * ew, ew);
          }
        }
        break;
      }
    }
    size_t pos_idx = 0;
    for (const PatternItem& item : pat.items) {
      if (item.value == nullptr || (item.key.has_value() && *item.key == "default")) {
        continue;
      }
      if (pos_idx >= count) {
        break;
      }
      ConstValue ev;
      if (const auto* nested = std::get_if<AssignPatternExpr>(&item.value->node);
          nested != nullptr) {
        SV_ASSIGN_OR_RETURN(ev, EvalElabAssignPattern(*nested, &elem_rt, env, pkg_envs, loc));
      } else {
        SV_ASSIGN_OR_RETURN(ev, EvalElabConst(*item.value, env, pkg_envs, ew));
      }
      if (const auto* lv = std::get_if<Logic4>(&ev); lv != nullptr) {
        const uint32_t elem_slot = count - 1u - static_cast<uint32_t>(pos_idx);
        PackBitsAt(out, *lv, elem_slot * ew, ew);
      }
      ++pos_idx;
    }
    return ConstValue{std::move(out)};
  }
  if (target_type != nullptr && !target_type->struct_fields.empty()) {
    return EvalPatternForStruct(pat, *target_type, env, pkg_envs, loc);
  }
  // Vector/scalar typed assignment pattern with `default:` (e.g. `logic [7:0]'{default: 1'b1}`).
  const uint32_t target_w = target_type != nullptr ? target_type->width : 0u;
  if (target_w > 0u) {
    for (const PatternItem& item : pat.items) {
      if (item.key.has_value() && *item.key == "default" && item.value != nullptr) {
        SV_ASSIGN_OR_RETURN(ConstValue dv, EvalElabConst(*item.value, env, pkg_envs, 1u));
        if (const auto* lv = std::get_if<Logic4>(&dv); lv != nullptr) {
          Logic4 out = Logic4::Zero(target_w, target_type->is_signed);
          const Bit4 fill_b = lv->Width() > 0u ? lv->Bit(0) : Bit4::kZero;
          for (uint32_t b = 0; b < target_w; ++b) {
            out.SetBit(b, fill_b);
          }
          return ConstValue{std::move(out)};
        }
      }
    }
  }
  // Positional concatenation fallback when no struct/packed-array type context is given.
  std::vector<Logic4> parts;
  uint32_t total_w = 0;
  for (const PatternItem& item : pat.items) {
    if (item.value == nullptr) {
      continue;
    }
    SV_ASSIGN_OR_RETURN(ConstValue ev, EvalElabConst(*item.value, env, pkg_envs));
    if (const auto* lv = std::get_if<Logic4>(&ev); lv != nullptr) {
      total_w += lv->Width();
      parts.push_back(*lv);
    }
  }
  if (total_w == 0) {
    return ConstValue{Logic4::Zero(target_type != nullptr ? target_type->width : 32u, false)};
  }
  Logic4 out = Logic4::Zero(total_w, false);
  uint32_t cursor = total_w;
  for (const Logic4& p : parts) {
    cursor -= p.Width();
    PackBitsAt(out, p, cursor, p.Width());
  }
  if (target_w > 0u) {
    out = out.Resize(target_w, target_type->is_signed);
  }
  return ConstValue{std::move(out)};
}

Result<std::vector<ConstValue>> EvalElabArrayParam(
    const ParamDecl& p, const ResolvedType& elem_rt, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  std::vector<ConstValue> elems;
  if (p.default_value == nullptr) {
    return elems;
  }
  if (const auto* pat = std::get_if<AssignPatternExpr>(&p.default_value->node); pat != nullptr) {
    // Determine default value if a `default:` entry exists.
    std::optional<ConstValue> def_val;
    for (const PatternItem& item : pat->items) {
      if (item.key.has_value() && *item.key == "default" && item.value != nullptr) {
        if (const auto* nested = std::get_if<AssignPatternExpr>(&item.value->node);
            nested != nullptr) {
          SV_ASSIGN_OR_RETURN(def_val,
                              EvalElabAssignPattern(*nested, &elem_rt, env, pkg_envs, p.loc));
        } else {
          SV_ASSIGN_OR_RETURN(def_val, EvalElabConst(*item.value, env, pkg_envs));
        }
        break;
      }
    }
    for (const PatternItem& item : pat->items) {
      if (item.value == nullptr || (item.key.has_value() && *item.key == "default")) {
        continue;
      }
      ConstValue ev;
      if (const auto* nested = std::get_if<AssignPatternExpr>(&item.value->node);
          nested != nullptr) {
        SV_ASSIGN_OR_RETURN(ev, EvalElabAssignPattern(*nested, &elem_rt, env, pkg_envs, p.loc));
      } else {
        SV_ASSIGN_OR_RETURN(ev, EvalElabConst(*item.value, env, pkg_envs));
      }
      if (auto* lv = std::get_if<Logic4>(&ev); lv != nullptr && elem_rt.width > 0u) {
        *lv = lv->Resize(elem_rt.width, elem_rt.is_signed);
      }
      elems.push_back(std::move(ev));
    }
    if (elems.empty() && def_val.has_value() && !p.unpacked_dims.empty()) {
      int64_t sz = 0;
      const RangeDim& d0 = p.unpacked_dims[0];
      if (d0.kind == RangeDim::Kind::kSize && d0.msb != nullptr) {
        SV_ASSIGN_OR_RETURN(sz, EvalElabConstI64(*d0.msb, env, pkg_envs));
      } else if (d0.kind == RangeDim::Kind::kRange && d0.msb != nullptr && d0.lsb != nullptr) {
        SV_ASSIGN_OR_RETURN(const int64_t hi, EvalElabConstI64(*d0.msb, env, pkg_envs));
        SV_ASSIGN_OR_RETURN(const int64_t lo, EvalElabConstI64(*d0.lsb, env, pkg_envs));
        sz = std::abs(hi - lo) + 1;
      }
      for (int64_t i = 0; i < sz; ++i) {
        elems.push_back(*def_val);
      }
    }
    return elems;
  }
  if (const auto* id = std::get_if<IdentExpr>(&p.default_value->node); id != nullptr) {
    const ElabScopeEnv* lookup = &env;
    if (!id->package_scope.empty()) {
      if (const auto pit = pkg_envs.find(id->package_scope); pit != pkg_envs.end()) {
        lookup = &pit->second;
      }
    }
    if (const auto ait = lookup->array_params.find(id->name); ait != lookup->array_params.end()) {
      return ait->second;
    }
  }
  SV_ASSIGN_OR_RETURN(ConstValue single, EvalElabConst(*p.default_value, env, pkg_envs));
  elems.push_back(std::move(single));
  return elems;
}

Result<ConstValue> EvalElabComplexExpr(
    const Expr& e, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  if (const auto* pat = std::get_if<AssignPatternExpr>(&e.node); pat != nullptr) {
    return EvalElabAssignPattern(*pat, nullptr, env, pkg_envs, e.loc);
  }
  if (const auto* cat = std::get_if<ConcatExpr>(&e.node); cat != nullptr) {
    std::vector<Logic4> parts;
    uint32_t total_w = 0;
    for (const ExprPtr& el : cat->elements) {
      if (el == nullptr) {
        continue;
      }
      SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(*el, env, pkg_envs));
      const auto* lv = std::get_if<Logic4>(&cv);
      if (lv == nullptr) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, "non-integral element in constant concatenation", e.loc));
      }
      total_w += lv->Width();
      parts.push_back(*lv);
    }
    Logic4 out = Logic4::Zero(std::max<uint32_t>(1u, total_w), false);
    uint32_t cursor = total_w;
    for (const Logic4& p : parts) {
      cursor -= p.Width();
      PackBitsAt(out, p, cursor, p.Width());
    }
    return ConstValue{std::move(out)};
  }
  if (const auto* rep = std::get_if<ReplicateExpr>(&e.node); rep != nullptr) {
    SV_ASSIGN_OR_RETURN(const int64_t cnt, EvalElabConstI64(*rep->count, env, pkg_envs));
    std::vector<Logic4> parts;
    uint32_t inner_w = 0;
    for (const ExprPtr& el : rep->elements) {
      if (el == nullptr) {
        continue;
      }
      SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(*el, env, pkg_envs));
      const auto* lv = std::get_if<Logic4>(&cv);
      if (lv == nullptr) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           "non-integral element in constant replication", e.loc));
      }
      inner_w += lv->Width();
      parts.push_back(*lv);
    }
    const uint32_t n = static_cast<uint32_t>(std::max<int64_t>(0, cnt));
    const uint32_t total_w = std::max<uint32_t>(1u, inner_w * n);
    Logic4 out = Logic4::Zero(total_w, false);
    uint32_t cursor = inner_w * n;
    for (uint32_t r = 0; r < n; ++r) {
      for (const Logic4& p : parts) {
        cursor -= p.Width();
        PackBitsAt(out, p, cursor, p.Width());
      }
    }
    return ConstValue{std::move(out)};
  }
  if (const auto* ix = std::get_if<IndexExpr>(&e.node); ix != nullptr) {
    SV_ASSIGN_OR_RETURN(const int64_t idx, EvalElabConstI64(*ix->index, env, pkg_envs));
    if (const auto* bid = std::get_if<IdentExpr>(&ix->base->node); bid != nullptr) {
      const ElabScopeEnv* lookup = &env;
      if (!bid->package_scope.empty()) {
        if (const auto pit = pkg_envs.find(bid->package_scope); pit != pkg_envs.end()) {
          lookup = &pit->second;
        }
      }
      if (const auto ait = lookup->array_params.find(bid->name);
          ait != lookup->array_params.end()) {
        if (idx >= 0 && static_cast<size_t>(idx) < ait->second.size()) {
          return ait->second[static_cast<size_t>(idx)];
        }
        return ConstValue{Logic4::Zero(32, false)};
      }
    }
    SV_ASSIGN_OR_RETURN(ConstValue bv, EvalElabConst(*ix->base, env, pkg_envs));
    if (const auto* lv = std::get_if<Logic4>(&bv); lv != nullptr) {
      const Bit4 bit = (idx >= 0 && static_cast<uint32_t>(idx) < lv->Width())
                           ? lv->Bit(static_cast<uint32_t>(idx))
                           : Bit4::kZero;
      Logic4 res = Logic4::Zero(1, false);
      res.SetBit(0, bit);
      return ConstValue{std::move(res)};
    }
  }
  if (const auto* sl = std::get_if<SliceExpr>(&e.node); sl != nullptr) {
    SV_ASSIGN_OR_RETURN(ConstValue bv, EvalElabConst(*sl->base, env, pkg_envs));
    const auto* lv = std::get_if<Logic4>(&bv);
    if (lv == nullptr) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "non-integral base in constant slice", e.loc));
    }
    SV_ASSIGN_OR_RETURN(const int64_t lhs_v, EvalElabConstI64(*sl->lhs, env, pkg_envs));
    SV_ASSIGN_OR_RETURN(const int64_t rhs_v, EvalElabConstI64(*sl->rhs, env, pkg_envs));
    uint32_t lsb = 0;
    uint32_t width = 1;
    if (sl->kind == SliceKind::kConstRange) {
      lsb = static_cast<uint32_t>(std::max<int64_t>(0, std::min(lhs_v, rhs_v)));
      width = static_cast<uint32_t>(std::abs(lhs_v - rhs_v) + 1);
    } else if (sl->kind == SliceKind::kIndexedPlus) {
      lsb = static_cast<uint32_t>(std::max<int64_t>(0, lhs_v));
      width = static_cast<uint32_t>(std::max<int64_t>(1, rhs_v));
    } else {
      width = static_cast<uint32_t>(std::max<int64_t>(1, rhs_v));
      lsb = static_cast<uint32_t>(std::max<int64_t>(0, lhs_v - static_cast<int64_t>(width) + 1));
    }
    return ConstValue{ExtractBitsAt(*lv, lsb, width)};
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "non-constant expression in elaboration", e.loc));
}

Status BindParamDeclElab(const ParamDecl& p, ElabScopeEnv& env, GenerateContext* gen_ctx,
                         const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                         const std::function<Result<ResolvedType>(const DataType&)>& resolve_type) {
  if (p.is_type_param) {
    SV_ASSIGN_OR_RETURN(ResolvedType rt, resolve_type(p.type));
    env.typedefs.insert_or_assign(p.name, std::move(rt));
    return OkStatus();
  }
  if (p.default_value == nullptr) {
    return OkStatus();
  }
  if (!p.unpacked_dims.empty()) {
    SV_ASSIGN_OR_RETURN(ResolvedType elem_rt, resolve_type(p.type));
    SV_ASSIGN_OR_RETURN(std::vector<ConstValue> elems,
                        EvalElabArrayParam(p, elem_rt, env, pkg_envs));
    if (gen_ctx != nullptr) {
      gen_ctx->array_params.insert_or_assign(p.name, elems);
    }
    env.param_types.insert_or_assign(p.name, std::move(elem_rt));
    env.array_params.insert_or_assign(p.name, std::move(elems));
    return OkStatus();
  }
  if (const auto* pat = std::get_if<AssignPatternExpr>(&p.default_value->node); pat != nullptr) {
    ResolvedType rt;
    const ResolvedType* rt_ptr = nullptr;
    if (auto r = resolve_type(p.type); r.has_value()) {
      rt = std::move(*r);
      rt_ptr = &rt;
      env.param_types.insert_or_assign(p.name, rt);
    }
    SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabAssignPattern(*pat, rt_ptr, env, pkg_envs, p.loc));
    if (gen_ctx != nullptr) {
      gen_ctx->params.insert_or_assign(p.name, cv);
    }
    env.params.insert_or_assign(p.name, std::move(cv));
    return OkStatus();
  }
  if (auto r = resolve_type(p.type);
      r.has_value() && (!r->struct_fields.empty() || r->packed_elem_width > 0u)) {
    env.param_types.insert_or_assign(p.name, std::move(*r));
  }
  SV_ASSIGN_OR_RETURN(ConstValue cv, EvalTypedParamElab(p, env, pkg_envs, resolve_type));
  if (gen_ctx != nullptr) {
    gen_ctx->params.insert_or_assign(p.name, cv);
  }
  env.params.insert_or_assign(p.name, std::move(cv));
  return OkStatus();
}

}  // namespace sv::sema::detail
