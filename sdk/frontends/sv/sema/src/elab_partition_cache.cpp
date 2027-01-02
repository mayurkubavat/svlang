/// @file
/// @brief Incremental elaboration partition fingerprinting and cache reuse helpers.
///
/// Invariant: hashes module AST + parameter overrides + package dependencies for sound
/// invalidation.

// =============================================================================
// elab_partition_cache.cpp — Partitioned Incremental Elaboration Cache
// =============================================================================

#include "elab_partition_cache.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "sv/base/hash.hpp"
#include "sv/sema/sema_partition.hpp"
#include "sv/sema/type_guid.hpp"
#include "sv/syntax/interface_summary.hpp"

namespace sv::sema {

namespace {

constexpr uint64_t kHashBasis = 0xcbf29ce484222325ULL;
constexpr uint64_t kFnvPrime = 0x100000001b3ULL;

constexpr void MixU64(uint64_t& seed, uint64_t value) noexcept {
  value ^= value >> 30u;
  value *= 0xbf58476d1ce4e5b9ULL;
  value ^= value >> 27u;
  value *= 0x94d049bb133111ebULL;
  value ^= value >> 31u;
  seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6u) + (seed >> 2u);
}

void MixStr(uint64_t& seed, std::string_view s) noexcept {
  MixU64(seed, static_cast<uint64_t>(s.size()));
  uint64_t h = kHashBasis;
  for (const char ch : s) {
    h ^= static_cast<uint64_t>(static_cast<unsigned char>(ch));
    h *= kFnvPrime;
  }
  MixU64(seed, h);
}

void MixBool(uint64_t& seed, bool b) noexcept {
  MixU64(seed, b ? 1ULL : 0ULL);
}

void MixLogic4(uint64_t& seed, const Logic4& val) noexcept {
  MixU64(seed, static_cast<uint64_t>(val.Width()));
  MixBool(seed, val.IsSigned());
  for (const uint32_t w : val.ValWords()) {
    MixU64(seed, static_cast<uint64_t>(w));
  }
  for (const uint32_t w : val.XzWords()) {
    MixU64(seed, static_cast<uint64_t>(w));
  }
}

void MixConstValue(uint64_t& seed, const ConstValue& cv) noexcept {
  MixU64(seed, static_cast<uint64_t>(cv.index()));
  std::visit(
      [&]<typename T>(const T& val) {
        if constexpr (std::is_same_v<T, Logic4>) {
          MixLogic4(seed, val);
        } else if constexpr (std::is_same_v<T, std::string>) {
          MixStr(seed, val);
        } else if constexpr (std::is_same_v<T, double>) {
          MixU64(seed, std::bit_cast<uint64_t>(val));
        } else {
          MixU64(seed, 0x554e4244ULL);
        }
      },
      cv);
}

void MixStructField(uint64_t& seed, const ResolvedStructField& sf) noexcept {
  MixStr(seed, sf.name);
  MixU64(seed, sf.lsb_offset);
  MixU64(seed, sf.width);
  MixBool(seed, sf.is_signed);
  MixBool(seed, sf.is_packed);
  MixBool(seed, sf.four_state);
  MixBool(seed, sf.is_real);
  MixBool(seed, sf.is_shortreal);
  MixBool(seed, sf.is_string);
  MixBool(seed, sf.is_void);
  MixBool(seed, sf.is_union);
  MixU64(seed, sf.tag_index);
  MixU64(seed, sf.packed_elem_width);
  MixU64(seed, sf.packed_elem_signed_mask);
  MixU64(seed, sf.packed_dims.size());
  for (const auto& [hi, lo] : sf.packed_dims) {
    MixU64(seed, (static_cast<uint64_t>(static_cast<uint32_t>(hi)) << 32u) |
                     static_cast<uint64_t>(static_cast<uint32_t>(lo)));
  }
  MixU64(seed, sf.sub_fields.size());
  for (const ResolvedStructField& sub : sf.sub_fields) {
    MixStructField(seed, sub);
  }
  MixU64(seed, sf.unpacked_dims.size());
  for (const ResolvedUnpackedDim& d : sf.unpacked_dims) {
    MixU64(seed, static_cast<uint64_t>(d.kind));
    MixU64(seed, static_cast<uint64_t>(static_cast<uint32_t>(d.left)));
    MixU64(seed, static_cast<uint64_t>(static_cast<uint32_t>(d.right)));
    MixU64(seed, d.count);
    MixStr(seed, d.assoc_key_type);
  }
}

void MixResolvedType(uint64_t& seed, const ResolvedType& rt) noexcept {
  MixU64(seed, static_cast<uint64_t>(rt.kind));
  MixU64(seed, static_cast<uint64_t>(rt.net_kind));
  MixU64(seed, static_cast<uint64_t>(rt.drive_strength.strength0));
  MixU64(seed, static_cast<uint64_t>(rt.drive_strength.strength1));
  MixU64(seed, static_cast<uint64_t>(rt.charge_strength));
  MixU64(seed, rt.width);
  MixU64(seed, static_cast<uint64_t>(static_cast<uint32_t>(rt.msb)));
  MixU64(seed, static_cast<uint64_t>(static_cast<uint32_t>(rt.lsb)));
  MixBool(seed, rt.is_signed);
  MixBool(seed, rt.is_packed);
  MixBool(seed, rt.four_state);
  MixBool(seed, rt.is_shortreal);
  MixBool(seed, rt.is_user_nettype);
  MixStr(seed, rt.user_nettype_name);
  MixStr(seed, rt.nettype_resolve_fn);
  MixStr(seed, rt.nettype_resolve_pkg);
  MixBool(seed, rt.is_union);
  MixBool(seed, rt.is_tagged_union);
  MixU64(seed, rt.tag_width);
  MixU64(seed, rt.tag_lsb);
  MixU64(seed, rt.packed_elem_width);
  MixU64(seed, rt.packed_elem_signed_mask);
  MixU64(seed, rt.packed_dims.size());
  for (const auto& [hi, lo] : rt.packed_dims) {
    MixU64(seed, (static_cast<uint64_t>(static_cast<uint32_t>(hi)) << 32u) |
                     static_cast<uint64_t>(static_cast<uint32_t>(lo)));
  }
  MixStr(seed, rt.type_name);
  MixStr(seed, rt.modport_name);
  MixU64(seed, rt.struct_fields.size());
  for (const ResolvedStructField& sf : rt.struct_fields) {
    MixStructField(seed, sf);
  }
  MixU64(seed, rt.enum_members.size());
  for (const auto& [en, ev] : rt.enum_members) {
    MixStr(seed, en);
    MixLogic4(seed, ev);
  }
  MixU64(seed, rt.unpacked_dims.size());
  for (const ResolvedUnpackedDim& d : rt.unpacked_dims) {
    MixU64(seed, static_cast<uint64_t>(d.kind));
    MixU64(seed, static_cast<uint64_t>(static_cast<uint32_t>(d.left)));
    MixU64(seed, static_cast<uint64_t>(static_cast<uint32_t>(d.right)));
    MixU64(seed, d.count);
    MixStr(seed, d.assoc_key_type);
  }
}

void MixResolvedSignal(uint64_t& seed, const ElaboratedSignal& sig) noexcept {
  MixStr(seed, sig.name);
  MixU64(seed, static_cast<uint64_t>(sig.port_dir));
  MixResolvedType(seed, sig.type);
  MixU64(seed, sig.unpacked_dims.size());
  for (const ResolvedUnpackedDim& d : sig.unpacked_dims) {
    MixU64(seed, static_cast<uint64_t>(d.kind));
    MixU64(seed, static_cast<uint64_t>(static_cast<uint32_t>(d.left)));
    MixU64(seed, static_cast<uint64_t>(static_cast<uint32_t>(d.right)));
    MixU64(seed, d.count);
    MixStr(seed, d.assoc_key_type);
  }
  MixBool(seed, sig.is_static);
  MixBool(seed, sig.is_untyped);
}

// =============================================================================
// Deep Structural AST Hasher + Dependency Collector
// =============================================================================

using namespace sv::syntax;

struct AstHasher {
  uint64_t seed = kHashBasis;
  std::unordered_set<std::string>* referenced_modules = nullptr;
  std::unordered_set<std::string>* referenced_packages = nullptr;

  void NotePackage(std::string_view pkg) {
    if (referenced_packages != nullptr && !pkg.empty() && pkg != "std" && pkg != "$unit") {
      referenced_packages->insert(std::string(pkg));
    }
  }

  void NoteModule(std::string_view mod) {
    if (referenced_modules != nullptr && !mod.empty()) {
      referenced_modules->insert(std::string(mod));
    }
  }

  void HashRangeDim(const RangeDim& d) {
    MixU64(seed, static_cast<uint64_t>(d.kind));
    HashExpr(d.msb.get());
    HashExpr(d.lsb.get());
    MixStr(seed, d.assoc_key_type);
  }

  void HashClassParamArg(const ClassParamArg& arg) {
    MixStr(seed, arg.param_name);
    MixBool(seed, arg.is_type);
    if (arg.type_val != nullptr) {
      HashDataType(*arg.type_val);
    }
    HashExpr(arg.expr_val.get());
  }

  void HashDataType(const DataType& dt) {
    MixU64(seed, 0xD701ULL);
    MixU64(seed, static_cast<uint64_t>(dt.kind));
    MixU64(seed, static_cast<uint64_t>(dt.net_kind));
    MixU64(seed, static_cast<uint64_t>(dt.drive_strength.strength0));
    MixU64(seed, static_cast<uint64_t>(dt.drive_strength.strength1));
    MixU64(seed, static_cast<uint64_t>(dt.charge_strength));
    MixBool(seed, dt.is_packed);
    MixBool(seed, dt.is_signed);
    MixBool(seed, dt.explicit_unsigned);
    MixBool(seed, dt.is_shortreal);
    MixBool(seed, dt.is_realtime);
    MixBool(seed, dt.is_type_op);
    MixStr(seed, dt.type_name);
    MixStr(seed, dt.modport_name);
    MixStr(seed, dt.package_name);
    NotePackage(dt.package_name);
    MixU64(seed, dt.scope_segments.size());
    for (const ScopeSegment& seg : dt.scope_segments) {
      MixStr(seed, seg.name);
      NotePackage(seg.name);
      MixU64(seed, seg.param_args.size());
      for (const ClassParamArg& a : seg.param_args) {
        HashClassParamArg(a);
      }
    }
    if (dt.kind == BaseTypeKind::kVirtualInterface || dt.kind == BaseTypeKind::kNamed) {
      NoteModule(dt.type_name);
    }
    MixU64(seed, dt.class_param_args.size());
    for (const ClassParamArg& a : dt.class_param_args) {
      HashClassParamArg(a);
    }
    MixU64(seed, dt.packed_dims.size());
    for (const RangeDim& d : dt.packed_dims) {
      HashRangeDim(d);
    }
    MixU64(seed, dt.struct_fields.size());
    for (const StructFieldDecl& f : dt.struct_fields) {
      MixStr(seed, f.name);
      if (f.type != nullptr) {
        HashDataType(*f.type);
      }
      MixU64(seed, f.unpacked_dims.size());
      for (const RangeDim& ud : f.unpacked_dims) {
        HashRangeDim(ud);
      }
      HashExpr(f.default_init.get());
      MixU64(seed, static_cast<uint64_t>(f.rand_qual));
    }
    MixU64(seed, dt.enum_members.size());
    for (const EnumMemberDecl& em : dt.enum_members) {
      MixStr(seed, em.name);
      HashExpr(em.value.get());
      HashExpr(em.range_start.get());
      HashExpr(em.range_end.get());
    }
    if (dt.enum_base != nullptr) {
      HashDataType(*dt.enum_base);
    }
    HashExpr(dt.type_op_expr.get());
  }

  void HashExpr(const Expr* expr) {
    if (expr == nullptr) {
      MixU64(seed, 0xE000ULL);
      return;
    }
    MixU64(seed, 0xE100ULL + static_cast<uint64_t>(expr->node.index()));
    std::visit(
        [&](const auto& n) {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, IntLiteralExpr>) {
            MixStr(seed, n.raw);
          } else if constexpr (std::is_same_v<T, RealLiteralExpr>) {
            MixU64(seed, std::bit_cast<uint64_t>(n.value));
          } else if constexpr (std::is_same_v<T, TimeLiteralExpr>) {
            MixStr(seed, n.raw);
          } else if constexpr (std::is_same_v<T, StringLiteralExpr>) {
            MixStr(seed, n.value);
          } else if constexpr (std::is_same_v<T, IdentExpr>) {
            MixStr(seed, n.package_scope);
            NotePackage(n.package_scope);
            MixU64(seed, n.scope_chain.size());
            for (const ScopeSegment& seg : n.scope_chain) {
              MixStr(seed, seg.name);
              NotePackage(seg.name);
              for (const ClassParamArg& a : seg.param_args) {
                HashClassParamArg(a);
              }
            }
            MixStr(seed, n.name);
          } else if constexpr (std::is_same_v<T, MemberExpr>) {
            HashExpr(n.base.get());
            MixStr(seed, n.member);
          } else if constexpr (std::is_same_v<T, IndexExpr>) {
            HashExpr(n.base.get());
            HashExpr(n.index.get());
          } else if constexpr (std::is_same_v<T, SliceExpr>) {
            HashExpr(n.base.get());
            MixU64(seed, static_cast<uint64_t>(n.kind));
            HashExpr(n.lhs.get());
            HashExpr(n.rhs.get());
          } else if constexpr (std::is_same_v<T, ConcatExpr>) {
            MixU64(seed, n.elements.size());
            for (const ExprPtr& el : n.elements) {
              HashExpr(el.get());
            }
          } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
            HashExpr(n.count.get());
            MixU64(seed, n.elements.size());
            for (const ExprPtr& el : n.elements) {
              HashExpr(el.get());
            }
          } else if constexpr (std::is_same_v<T, AssignPatternExpr>) {
            MixStr(seed, n.target_type);
            MixStr(seed, n.package_scope);
            NotePackage(n.package_scope);
            if (n.target_data_type != nullptr) {
              HashDataType(*n.target_data_type);
            }
            HashExpr(n.size_expr.get());
            MixU64(seed, n.items.size());
            for (const PatternItem& pi : n.items) {
              MixBool(seed, pi.key.has_value());
              if (pi.key.has_value()) {
                MixStr(seed, *pi.key);
              }
              HashExpr(pi.value.get());
            }
          } else if constexpr (std::is_same_v<T, UnaryExpr>) {
            MixU64(seed, static_cast<uint64_t>(n.op));
            HashExpr(n.operand.get());
          } else if constexpr (std::is_same_v<T, BinaryExpr>) {
            MixU64(seed, static_cast<uint64_t>(n.op));
            HashExpr(n.lhs.get());
            HashExpr(n.rhs.get());
          } else if constexpr (std::is_same_v<T, TernaryExpr>) {
            HashExpr(n.cond.get());
            HashExpr(n.then_expr.get());
            HashExpr(n.else_expr.get());
          } else if constexpr (std::is_same_v<T, InsideExpr>) {
            HashExpr(n.value.get());
            MixU64(seed, n.ranges.size());
            for (const InsideRange& r : n.ranges) {
              HashExpr(r.low.get());
              HashExpr(r.high.get());
              MixBool(seed, r.is_tol_plus_minus);
              MixBool(seed, r.is_tol_plus_pct);
            }
          } else if constexpr (std::is_same_v<T, CallExpr>) {
            HashExpr(n.callee.get());
            MixU64(seed, n.args.size());
            for (const ExprPtr& a : n.args) {
              HashExpr(a.get());
            }
            MixU64(seed, n.arg_names.size());
            for (const std::string& an : n.arg_names) {
              MixStr(seed, an);
            }
            MixBool(seed, n.has_array_with);
            HashExpr(n.array_with_expr.get());
          } else if constexpr (std::is_same_v<T, CastExpr>) {
            MixStr(seed, n.target_type);
            MixStr(seed, n.package_scope);
            NotePackage(n.package_scope);
            if (n.target_data_type != nullptr) {
              HashDataType(*n.target_data_type);
            }
            HashExpr(n.width_expr.get());
            HashExpr(n.operand.get());
          } else if constexpr (std::is_same_v<T, NewExpr>) {
            HashExpr(n.array_size.get());
            MixStr(seed, n.class_scope);
            for (const ExprPtr& a : n.args) {
              HashExpr(a.get());
            }
          } else if constexpr (std::is_same_v<T, StreamExpr>) {
            MixBool(seed, n.is_left);
            HashExpr(n.slice_expr.get());
            if (n.slice_type != nullptr) {
              HashDataType(*n.slice_type);
            }
            for (const ExprPtr& e : n.elements) {
              HashExpr(e.get());
            }
          } else if constexpr (std::is_same_v<T, TypeArgExpr>) {
            if (n.type != nullptr) {
              HashDataType(*n.type);
            }
          } else if constexpr (std::is_same_v<T, TypeOpExpr>) {
            if (n.data_type != nullptr) {
              HashDataType(*n.data_type);
            }
            HashExpr(n.expr.get());
          } else if constexpr (std::is_same_v<T, TaggedExpr>) {
            MixStr(seed, n.member);
            HashExpr(n.value.get());
          } else if constexpr (std::is_same_v<T, MatchesExpr>) {
            HashExpr(n.expr.get());
            MixStr(seed, n.member);
            MixStr(seed, n.bind_var);
            HashExpr(n.literal_pat.get());
            MixBool(seed, n.is_wildcard);
          } else if constexpr (std::is_same_v<T, AssignExpr>) {
            MixBool(seed, n.compound_op.has_value());
            if (n.compound_op.has_value()) {
              MixU64(seed, static_cast<uint64_t>(*n.compound_op));
            }
            HashExpr(n.lhs.get());
            HashExpr(n.rhs.get());
          }
        },
        expr->node);
  }

  void HashEventControl(const EventControl& ev) {
    MixBool(seed, ev.is_star);
    MixU64(seed, ev.terms.size());
    for (const EventTerm& it : ev.terms) {
      MixU64(seed, static_cast<uint64_t>(it.edge));
      HashExpr(it.expr.get());
      HashExpr(it.iff_expr.get());
    }
  }

  void HashStmt(const Stmt* stmt) {
    if (stmt == nullptr) {
      MixU64(seed, 0x5000ULL);
      return;
    }
    MixU64(seed, 0x5100ULL + static_cast<uint64_t>(stmt->node.index()));
    std::visit(
        [&](const auto& n) {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, BlockStmt>) {
            MixStr(seed, n.label);
            MixU64(seed, n.local_imports.size());
            for (const ImportDecl& imp : n.local_imports) {
              MixStr(seed, imp.package_name);
              MixStr(seed, imp.symbol_name);
              NotePackage(imp.package_name);
            }
            MixU64(seed, n.local_vars.size());
            for (const VarDecl& v : n.local_vars) {
              HashVarDecl(v);
            }
            MixU64(seed, n.stmts.size());
            for (const StmtPtr& s : n.stmts) {
              HashStmt(s.get());
            }
          } else if constexpr (std::is_same_v<T, AssignStmt>) {
            MixU64(seed, static_cast<uint64_t>(n.kind));
            HashExpr(n.lhs.get());
            HashExpr(n.rhs.get());
            HashExpr(n.intra_delay.get());
          } else if constexpr (std::is_same_v<T, IfStmt>) {
            MixU64(seed, static_cast<uint64_t>(n.qualifier));
            HashExpr(n.cond.get());
            HashStmt(n.then_branch.get());
            HashStmt(n.else_branch.get());
          } else if constexpr (std::is_same_v<T, CaseStmt>) {
            MixU64(seed, static_cast<uint64_t>(n.kind));
            MixU64(seed, static_cast<uint64_t>(n.qualifier));
            HashExpr(n.selector.get());
            MixU64(seed, n.items.size());
            for (const CaseItem& ci : n.items) {
              MixBool(seed, ci.is_default);
              for (const ExprPtr& e : ci.patterns) {
                HashExpr(e.get());
              }
              HashStmt(ci.body.get());
            }
          } else if constexpr (std::is_same_v<T, ForStmt>) {
            MixU64(seed, n.init_vars.size());
            for (const VarDecl& v : n.init_vars) {
              HashVarDecl(v);
            }
            for (const StmtPtr& is : n.init_stmts) {
              HashStmt(is.get());
            }
            HashExpr(n.cond.get());
            for (const StmtPtr& ss : n.step_stmts) {
              HashStmt(ss.get());
            }
            HashStmt(n.body.get());
          } else if constexpr (std::is_same_v<T, ForeachStmt>) {
            HashExpr(n.array_expr.get());
            for (const std::string& iv : n.loop_vars) {
              MixStr(seed, iv);
            }
            HashStmt(n.body.get());
          } else if constexpr (std::is_same_v<T, WhileStmt>) {
            MixBool(seed, n.is_do_while);
            HashExpr(n.cond.get());
            HashStmt(n.body.get());
          } else if constexpr (std::is_same_v<T, RepeatStmt>) {
            HashExpr(n.count.get());
            HashStmt(n.body.get());
          } else if constexpr (std::is_same_v<T, ForeverStmt>) {
            HashStmt(n.body.get());
          } else if constexpr (std::is_same_v<T, ForkStmt>) {
            MixU64(seed, static_cast<uint64_t>(n.join_kind));
            MixU64(seed, n.local_imports.size());
            for (const ImportDecl& imp : n.local_imports) {
              MixStr(seed, imp.package_name);
              MixStr(seed, imp.symbol_name);
              NotePackage(imp.package_name);
            }
            for (const VarDecl& v : n.locals) {
              HashVarDecl(v);
            }
            for (const StmtPtr& b : n.branches) {
              HashStmt(b.get());
            }
          } else if constexpr (std::is_same_v<T, EventCtrlStmt>) {
            HashEventControl(n.control);
            HashStmt(n.body.get());
          } else if constexpr (std::is_same_v<T, DelayStmt>) {
            HashExpr(n.delay.get());
            HashStmt(n.body.get());
          } else if constexpr (std::is_same_v<T, WaitStmt>) {
            HashExpr(n.cond.get());
            HashStmt(n.body.get());
          } else if constexpr (std::is_same_v<T, ExprStmt>) {
            HashExpr(n.expr.get());
          } else if constexpr (std::is_same_v<T, ReturnStmt>) {
            HashExpr(n.value.get());
          } else if constexpr (std::is_same_v<T, ImmediateAssertStmt>) {
            MixU64(seed, static_cast<uint64_t>(n.kind));
            MixStr(seed, n.label);
            HashExpr(n.cond.get());
            HashStmt(n.pass_stmt.get());
            HashStmt(n.fail_stmt.get());
          } else if constexpr (std::is_same_v<T, DisableStmt>) {
            MixStr(seed, n.target_block);
          } else if constexpr (std::is_same_v<T, TriggerStmt>) {
            MixBool(seed, n.non_blocking);
            HashExpr(n.event_expr.get());
            HashExpr(n.delay.get());
          }
        },
        stmt->node);
  }

  void HashParamDecl(const ParamDecl& p) {
    MixU64(seed, 0xA001ULL);
    MixBool(seed, p.is_localparam);
    MixBool(seed, p.is_type_param);
    MixBool(seed, p.has_default_type);
    MixStr(seed, p.name);
    HashDataType(p.type);
    MixU64(seed, p.unpacked_dims.size());
    for (const RangeDim& d : p.unpacked_dims) {
      HashRangeDim(d);
    }
    HashExpr(p.default_value.get());
  }

  void HashPortDecl(const PortDecl& p) {
    MixU64(seed, 0xA002ULL);
    MixU64(seed, static_cast<uint64_t>(p.dir));
    MixBool(seed, p.has_explicit_dir);
    MixBool(seed, p.is_untyped);
    MixStr(seed, p.name);
    HashDataType(p.type);
    MixU64(seed, p.unpacked_dims.size());
    for (const RangeDim& d : p.unpacked_dims) {
      HashRangeDim(d);
    }
    HashExpr(p.default_value.get());
  }

  void HashVarDecl(const VarDecl& v) {
    MixU64(seed, 0xA003ULL);
    MixStr(seed, v.name);
    MixBool(seed, v.is_const);
    MixBool(seed, v.is_static);
    MixBool(seed, v.is_automatic);
    MixBool(seed, v.is_local);
    MixBool(seed, v.is_protected);
    MixBool(seed, v.is_localparam);
    MixU64(seed, static_cast<uint64_t>(v.rand_qual));
    HashDataType(v.type);
    MixU64(seed, v.unpacked_dims.size());
    for (const RangeDim& d : v.unpacked_dims) {
      HashRangeDim(d);
    }
    HashExpr(v.init.get());
  }

  void HashSubprogramDecl(const SubprogramDecl& sub) {
    MixU64(seed, 0xA004ULL);
    MixBool(seed, sub.is_task);
    MixBool(seed, sub.is_automatic);
    MixBool(seed, sub.is_virtual);
    MixBool(seed, sub.is_static);
    MixBool(seed, sub.is_extern);
    MixBool(seed, sub.is_pure);
    MixStr(seed, sub.name);
    HashDataType(sub.return_type);
    MixU64(seed, sub.args.size());
    for (const SubprogramArg& a : sub.args) {
      MixU64(seed, static_cast<uint64_t>(a.dir));
      MixStr(seed, a.name);
      HashDataType(a.type);
      HashExpr(a.default_value.get());
    }
    MixU64(seed, sub.local_imports.size());
    for (const ImportDecl& imp : sub.local_imports) {
      MixStr(seed, imp.package_name);
      MixStr(seed, imp.symbol_name);
      NotePackage(imp.package_name);
    }
    for (const VarDecl& lv : sub.local_vars) {
      HashVarDecl(lv);
    }
    for (const StmtPtr& s : sub.body) {
      HashStmt(s.get());
    }
  }

  void HashCovergroupDecl(const CovergroupDecl& cg) {
    MixU64(seed, 0xA005ULL);
    MixStr(seed, cg.name);
    MixBool(seed, cg.is_extends);
    MixU64(seed, cg.coverpoints.size());
    for (const AstCoverpointDecl& cp : cg.coverpoints) {
      MixStr(seed, cp.name);
      HashExpr(cp.expr.get());
      HashExpr(cp.iff_expr.get());
      MixU64(seed, cp.bins.size());
      for (const AstBinDecl& b : cp.bins) {
        MixStr(seed, b.name);
        MixU64(seed, b.kind);
        MixBool(seed, b.is_wildcard);
        HashExpr(b.fixed_count.get());
        for (const AstBinRange& r : b.ranges) {
          MixBool(seed, r.is_range);
          MixBool(seed, r.is_open_low);
          MixBool(seed, r.is_open_high);
          HashExpr(r.low.get());
          HashExpr(r.high.get());
        }
        MixU64(seed, b.transitions.size());
        for (const auto& seq : b.transitions) {
          MixU64(seed, seq.size());
          for (const AstTransStep& ts : seq) {
            MixU64(seed, ts.repeat_kind);
            HashExpr(ts.min_rep.get());
            HashExpr(ts.max_rep.get());
            for (const AstBinRange& r : ts.values) {
              MixBool(seed, r.is_range);
              MixBool(seed, r.is_open_low);
              MixBool(seed, r.is_open_high);
              HashExpr(r.low.get());
              HashExpr(r.high.get());
            }
          }
        }
        HashExpr(b.iff_expr.get());
      }
    }
  }

  void HashClassDecl(const ClassDecl& n) {
    MixU64(seed, 0xA006ULL);
    MixStr(seed, n.name);
    MixStr(seed, n.base_name);
    MixU64(seed, n.base_param_args.size());
    for (const ClassParamArg& a : n.base_param_args) {
      HashClassParamArg(a);
    }
    MixBool(seed, n.is_virtual);
    MixBool(seed, n.is_interface_class);
    MixU64(seed, n.params.size());
    for (const ParamDecl& p : n.params) {
      HashParamDecl(p);
    }
    MixU64(seed, n.local_params.size());
    for (const ParamDecl& lp : n.local_params) {
      HashParamDecl(lp);
    }
    MixU64(seed, n.imports.size());
    for (const ImportDecl& imp : n.imports) {
      MixStr(seed, imp.package_name);
      MixStr(seed, imp.symbol_name);
      NotePackage(imp.package_name);
    }
    MixU64(seed, n.typedefs.size());
    for (const TypedefDecl& td : n.typedefs) {
      MixStr(seed, td.name);
      HashDataType(td.type);
      MixU64(seed, td.unpacked_dims.size());
      for (const RangeDim& ud : td.unpacked_dims) {
        HashRangeDim(ud);
      }
    }
    MixU64(seed, n.fields.size());
    for (const VarDecl& f : n.fields) {
      HashVarDecl(f);
    }
    MixU64(seed, n.methods.size());
    for (const SubprogramDecl& m : n.methods) {
      HashSubprogramDecl(m);
    }
    MixU64(seed, n.covergroups.size());
    for (const CovergroupDecl& cg : n.covergroups) {
      HashCovergroupDecl(cg);
    }
    MixU64(seed, n.nested_classes.size());
    for (const ClassDecl& nested : n.nested_classes) {
      HashClassDecl(nested);
    }
  }

  void HashModuleItem(const ModuleItem& item) {
    MixU64(seed, 0xB000ULL + static_cast<uint64_t>(item.node.index()));
    std::visit(
        [&](const auto& n) {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, ParamDecl>) {
            HashParamDecl(n);
          } else if constexpr (std::is_same_v<T, PortDecl>) {
            HashPortDecl(n);
          } else if constexpr (std::is_same_v<T, VarDecl>) {
            HashVarDecl(n);
          } else if constexpr (std::is_same_v<T, TypedefDecl>) {
            MixStr(seed, n.name);
            MixBool(seed, n.is_nettype);
            MixStr(seed, n.nettype_resolve_fn);
            MixStr(seed, n.nettype_resolve_pkg);
            NotePackage(n.nettype_resolve_pkg);
            HashDataType(n.type);
            MixU64(seed, n.unpacked_dims.size());
            for (const RangeDim& d : n.unpacked_dims) {
              HashRangeDim(d);
            }
          } else if constexpr (std::is_same_v<T, ImportDecl>) {
            MixStr(seed, n.package_name);
            MixStr(seed, n.symbol_name);
            NotePackage(n.package_name);
          } else if constexpr (std::is_same_v<T, PackageExportDecl>) {
            MixStr(seed, n.package_name);
            MixStr(seed, n.symbol_name);
            NotePackage(n.package_name);
          } else if constexpr (std::is_same_v<T, ContinuousAssignDecl>) {
            HashExpr(n.lhs.get());
            HashExpr(n.rhs.get());
            HashExpr(n.delay.get());
          } else if constexpr (std::is_same_v<T, AliasDecl>) {
            MixU64(seed, n.nets.size());
            for (const ExprPtr& net : n.nets) {
              HashExpr(net.get());
            }
          } else if constexpr (std::is_same_v<T, ProcessDecl>) {
            MixU64(seed, static_cast<uint64_t>(n.kind));
            HashStmt(n.body.get());
          } else if constexpr (std::is_same_v<T, GateInstDecl>) {
            MixU64(seed, static_cast<uint64_t>(n.kind));
            MixStr(seed, n.inst_name);
            for (const ExprPtr& t : n.terminals) {
              HashExpr(t.get());
            }
          } else if constexpr (std::is_same_v<T, ModuleInstDecl>) {
            MixStr(seed, n.module_type);
            MixStr(seed, n.inst_name);
            NoteModule(n.module_type);
            MixU64(seed, n.param_overrides.size());
            for (const NamedConn& po : n.param_overrides) {
              MixStr(seed, po.port_name);
              MixBool(seed, po.is_wildcard);
              MixBool(seed, po.is_unconnected);
              HashExpr(po.expr.get());
            }
            MixU64(seed, n.port_conns.size());
            for (const NamedConn& pc : n.port_conns) {
              MixStr(seed, pc.port_name);
              MixBool(seed, pc.is_wildcard);
              MixBool(seed, pc.is_unconnected);
              HashExpr(pc.expr.get());
            }
            if (n.array_range.has_value()) {
              HashRangeDim(*n.array_range);
            }
          } else if constexpr (std::is_same_v<T, GenerateIfDecl>) {
            HashExpr(n.cond.get());
            MixStr(seed, n.then_label);
            MixStr(seed, n.else_label);
            for (const ModuleItem& sub : n.then_items) {
              HashModuleItem(sub);
            }
            for (const ModuleItem& sub : n.else_items) {
              HashModuleItem(sub);
            }
          } else if constexpr (std::is_same_v<T, GenerateForDecl>) {
            MixStr(seed, n.var_name);
            MixStr(seed, n.block_label);
            HashExpr(n.init_expr.get());
            HashExpr(n.cond_expr.get());
            HashExpr(n.step_expr.get());
            for (const ModuleItem& sub : n.body_items) {
              HashModuleItem(sub);
            }
          } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
            HashSubprogramDecl(n);
          } else if constexpr (std::is_same_v<T, DpiImportDecl>) {
            MixBool(seed, n.is_export);
            MixBool(seed, n.is_task);
            MixStr(seed, n.sv_name);
            MixStr(seed, n.c_name);
            HashDataType(n.return_type);
          } else if constexpr (std::is_same_v<T, ModportDecl>) {
            MixStr(seed, n.name);
            for (const ModportPort& mp : n.ports) {
              MixU64(seed, static_cast<uint64_t>(mp.dir));
              MixStr(seed, mp.name);
            }
          } else if constexpr (std::is_same_v<T, ClockingDecl>) {
            MixStr(seed, n.name);
            HashEventControl(n.event);
          } else if constexpr (std::is_same_v<T, BindDecl>) {
            MixStr(seed, n.target_scope);
            for (const std::string& ti : n.target_instances) {
              MixStr(seed, ti);
            }
            MixStr(seed, n.inst.module_type);
            MixStr(seed, n.inst.inst_name);
            NoteModule(n.inst.module_type);
          } else if constexpr (std::is_same_v<T, DefparamDecl>) {
            for (const DefparamOverride& ov : n.overrides) {
              MixStr(seed, ov.target_path);
              HashExpr(ov.value.get());
            }
          } else if constexpr (std::is_same_v<T, ClassDecl>) {
            HashClassDecl(n);
          } else if constexpr (std::is_same_v<T, CovergroupDecl>) {
            HashCovergroupDecl(n);
          } else if constexpr (std::is_same_v<T, ConcurrentAssertDecl>) {
            MixU64(seed, static_cast<uint64_t>(n.kind));
            MixStr(seed, n.label);
            MixStr(seed, n.prop.ref_name);
            HashExpr(n.prop.disable_iff.get());
            HashStmt(n.pass_stmt.get());
            HashStmt(n.fail_stmt.get());
          } else if constexpr (std::is_same_v<T, DefaultDisableIffDecl>) {
            HashExpr(n.cond.get());
          } else if constexpr (std::is_same_v<T, SpecifyBlockDecl>) {
            MixU64(seed, n.specparams.size());
            for (const SpecparamDecl& sp : n.specparams) {
              MixStr(seed, sp.name);
              MixStr(seed, sp.value_text);
            }
            MixU64(seed, n.paths.size());
            for (const SpecifyPathDecl& p : n.paths) {
              MixU64(seed, p.is_full ? 1u : 0u);
              MixU64(seed, static_cast<uint64_t>(p.edge));
              MixStr(seed, p.condition);
              MixStr(seed, p.delays_text);
            }
            MixU64(seed, n.pulse_styles.size());
            for (const PulseStyleDecl& ps : n.pulse_styles) {
              MixU64(seed, static_cast<uint64_t>(ps.kind));
              for (const std::string& o : ps.outputs) {
                MixStr(seed, o);
              }
            }
            MixU64(seed, n.timing_checks.size());
            for (const TimingCheckDecl& tc : n.timing_checks) {
              MixU64(seed, static_cast<uint64_t>(tc.kind));
              MixStr(seed, tc.reference_event.signal);
              if (tc.data_event.has_value()) {
                MixStr(seed, tc.data_event->signal);
              }
              MixStr(seed, tc.notifier);
              MixStr(seed, tc.delayed_reference);
              MixStr(seed, tc.delayed_data);
              HashExpr(tc.limit1.get());
              HashExpr(tc.limit2.get());
            }
          } else if constexpr (std::is_same_v<T, NonAnsiPortRef>) {
            MixU64(seed, static_cast<uint64_t>(n.port_index));
          }
        },
        item.node);
  }

  void HashModuleDecl(const ModuleDecl& m) {
    MixU64(seed, 0xC001ULL);
    MixStr(seed, m.name);
    MixStr(seed, m.library_name);
    MixBool(seed, m.is_cell);
    MixBool(seed, m.is_interface);
    MixBool(seed, m.is_program);
    MixBool(seed, m.is_checker);
    MixBool(seed, m.is_nested);
    MixBool(seed, m.has_non_ansi_ports);
    MixBool(seed, m.has_param_port_list);
    MixU64(seed, m.params.size());
    for (const ParamDecl& p : m.params) {
      HashParamDecl(p);
    }
    MixU64(seed, m.ports.size());
    for (const PortDecl& p : m.ports) {
      HashPortDecl(p);
    }
    MixU64(seed, m.items.size());
    for (const ModuleItem& it : m.items) {
      HashModuleItem(it);
    }
  }

  void HashPackageDecl(const PackageDecl& pkg) {
    MixU64(seed, 0xC002ULL);
    MixStr(seed, pkg.name);
    MixU64(seed, pkg.items.size());
    for (const ModuleItem& it : pkg.items) {
      HashModuleItem(it);
    }
  }
};

}  // namespace

// =============================================================================
// PartitionedElabCache Methods
// =============================================================================

const CachedPartitionEntry* PartitionedElabCache::Find(std::string_view full_path) const noexcept {
  const auto it = entries_.find(std::string(full_path));
  if (it == entries_.end()) {
    return nullptr;
  }
  return &it->second;
}

const CachedPartitionEntry* PartitionedElabCache::FindByKey(
    const Digest256& partition_key) const noexcept {
  if (partition_key.IsZero()) {
    return nullptr;
  }
  const auto kit = key_to_path_.find(partition_key);
  if (kit == key_to_path_.end()) {
    return nullptr;
  }
  return Find(kit->second);
}

const CachedPartitionEntry* PartitionedElabCache::Lookup(
    std::string_view full_path, std::string_view module_name, std::string_view library_name,
    uint64_t fingerprint, const ModuleDecl* current_decl, bool& out_was_invalidation) noexcept {
  out_was_invalidation = false;
  const auto it = entries_.find(std::string(full_path));
  if (it == entries_.end()) {
    ++misses_;
    return nullptr;
  }
  const CachedPartitionEntry& entry = it->second;
  const bool meta_match = (entry.module_name == module_name && entry.library_name == library_name &&
                           entry.partition_fingerprint == fingerprint);
  const bool ptr_safe = (entry.subtree != nullptr) &&
                        ((entry.subtree->decl != nullptr && entry.ast_owner != nullptr) ||
                         (current_decl != nullptr && entry.subtree->decl == current_decl));
  if (meta_match && ptr_safe) {
    ++hits_;
    return &entry;
  }
  out_was_invalidation = true;
  ++invalidations_;
  ++misses_;
  return nullptr;
}

void PartitionedElabCache::Store(CachedPartitionEntry entry) {
  entry.generation = next_generation_++;
  std::string path_key = entry.full_path;
  if (const auto existing = entries_.find(path_key);
      existing != entries_.end() && !existing->second.partition_key.IsZero()) {
    key_to_path_.erase(existing->second.partition_key);
  }
  const Digest256 pkey = entry.partition_key;
  entries_.insert_or_assign(path_key, std::move(entry));
  if (!pkey.IsZero()) {
    key_to_path_.insert_or_assign(pkey, std::move(path_key));
  }
}

size_t PartitionedElabCache::InvalidateSubtree(std::string_view full_path) {
  const std::string prefix = std::string(full_path) + ".";
  size_t removed = 0u;
  for (auto it = entries_.begin(); it != entries_.end();) {
    if (it->first == full_path || it->first.starts_with(prefix)) {
      if (!it->second.partition_key.IsZero()) {
        key_to_path_.erase(it->second.partition_key);
      }
      it = entries_.erase(it);
      ++removed;
    } else {
      ++it;
    }
  }
  invalidations_ += removed;
  return removed;
}

void PartitionedElabCache::Clear() noexcept {
  entries_.clear();
  key_to_path_.clear();
  hits_ = 0;
  body_hits_ = 0;
  disk_hits_ = 0;
  misses_ = 0;
  invalidations_ = 0;
}

// =============================================================================
// Partition Fingerprinting Helpers
// =============================================================================

namespace detail {

uint64_t ComputeInterfaceBoundaryHash(
    const syntax::ModuleInstDecl* inst_ast,
    const std::vector<CanonicalChildSpec>& parent_child_specs,
    const std::unordered_map<std::string, const syntax::ModuleDecl*>& modules,
    const std::vector<ElaboratedSignal>& parent_ports,
    const std::vector<ElaboratedSignal>& parent_signals) {
  if (inst_ast == nullptr) {
    return 0ULL;
  }

  // Index parent child specs by instance name (for connected interface instances) and
  // parent signals/ports by name (for interface-typed parent ports or signals).
  std::unordered_map<std::string_view, const CanonicalChildSpec*> spec_by_inst;
  spec_by_inst.reserve(parent_child_specs.size());
  for (const CanonicalChildSpec& spec : parent_child_specs) {
    spec_by_inst.emplace(spec.inst_name, &spec);
  }
  std::unordered_map<std::string_view, const ElaboratedSignal*> sig_by_name;
  for (const ElaboratedSignal& p : parent_ports) {
    sig_by_name.emplace(p.name, &p);
  }
  for (const ElaboratedSignal& s : parent_signals) {
    sig_by_name.emplace(s.name, &s);
  }

  uint64_t seed = kHashBasis;
  for (const NamedConn& conn : inst_ast->port_conns) {
    if (conn.expr == nullptr) {
      continue;
    }
    std::string_view root_ident;
    if (const auto* id = std::get_if<IdentExpr>(&conn.expr->node); id != nullptr) {
      root_ident = id->name;
    } else if (const auto* mem = std::get_if<MemberExpr>(&conn.expr->node);
               mem != nullptr && mem->base != nullptr) {
      if (const auto* bid = std::get_if<IdentExpr>(&mem->base->node); bid != nullptr) {
        root_ident = bid->name;
      }
    }
    if (root_ident.empty()) {
      continue;
    }

    // 1. Connected interface instance in parent (`bus_if #(.W(16)) u_bus; dut u_dut(.bus(u_bus));`)
    if (const auto it = spec_by_inst.find(root_ident); it != spec_by_inst.end() &&
                                                       it->second->child_mod != nullptr &&
                                                       it->second->child_mod->is_interface) {
      MixU64(seed, 0x1F01ULL);
      MixStr(seed, conn.port_name);
      AstHasher ih;
      ih.HashModuleDecl(*it->second->child_mod);
      MixU64(seed, ih.seed);

      std::vector<std::pair<std::string, ConstValue>> sorted_ov(it->second->overrides.begin(),
                                                                it->second->overrides.end());
      std::ranges::sort(sorted_ov, [](const auto& a, const auto& b) { return a.first < b.first; });
      for (const auto& [k, v] : sorted_ov) {
        MixStr(seed, k);
        MixConstValue(seed, v);
      }
      continue;
    }

    // 2. Parent interface-typed port or signal (`bus_if bus_in`, etc.)
    if (const auto sit = sig_by_name.find(root_ident); sit != sig_by_name.end()) {
      const ElaboratedSignal* ps = sit->second;
      if (ps->type.kind == BaseTypeKind::kNamed ||
          ps->type.kind == BaseTypeKind::kVirtualInterface) {
        if (const auto mit = modules.find(ps->type.type_name);
            mit != modules.end() && mit->second != nullptr && mit->second->is_interface) {
          MixU64(seed, 0x1F02ULL);
          MixStr(seed, conn.port_name);
          MixResolvedSignal(seed, *ps);
          AstHasher ih;
          ih.HashModuleDecl(*mit->second);
          MixU64(seed, ih.seed);
        }
      }
    }
  }
  return seed;
}

PartitionDigests ComputePartitionDigests(const PartitionFingerprintContext& ctx) {
  constexpr std::string_view kOwnBodyDomain = "sv.sema.own_body.v1";
  constexpr std::string_view kParamEnvDomain = "sv.sema.param_env.v1";
  constexpr std::string_view kDepIfaceDomain = "sv.sema.dep_interface.v1";
  constexpr std::string_view kPartitionKeyDomain = "sv.sema.partition_key.v1";
  constexpr std::string_view kSubtreeDomain = "sv.sema.subtree.v1";

  auto hash_logic4_b3 = [](Blake3Hasher& h, const Logic4& lv) noexcept {
    h.UpdateU32(lv.Width());
    h.UpdateU8(lv.IsSigned() ? 1u : 0u);
    const auto vw = lv.ValWords();
    const auto xw = lv.XzWords();
    h.UpdateU64(static_cast<uint64_t>(vw.size()));
    for (const uint32_t w : vw) {
      h.UpdateU32(w);
    }
    h.UpdateU64(static_cast<uint64_t>(xw.size()));
    for (const uint32_t w : xw) {
      h.UpdateU32(w);
    }
  };

  auto hash_const_b3 = [&](Blake3Hasher& h, const ConstValue& cv) noexcept {
    h.UpdateU8(static_cast<uint8_t>(cv.index()));
    std::visit(
        [&]<typename T>(const T& val) {
          if constexpr (std::is_same_v<T, Logic4>) {
            hash_logic4_b3(h, val);
          } else if constexpr (std::is_same_v<T, std::string>) {
            h.UpdateLengthPrefixed(val);
          } else if constexpr (std::is_same_v<T, double>) {
            h.UpdateU64(std::bit_cast<uint64_t>(val));
          } else {
            h.UpdateU32(0x554e4244u);
          }
        },
        cv);
  };

  PartitionDigests out;

  // 1. Hash the root module's OWN AST (`own_body_hash`) and discover directly referenced
  //    child modules and packages without hashing child bodies into `own_body_hash`.
  std::unordered_set<std::string> referenced_modules;
  std::unordered_set<std::string> referenced_packages;
  std::unordered_set<const ModuleDecl*> visited_mods;

  AstHasher root_hasher;
  root_hasher.referenced_modules = &referenced_modules;
  root_hasher.referenced_packages = &referenced_packages;
  root_hasher.HashModuleDecl(ctx.mod);
  visited_mods.insert(&ctx.mod);

  // Also hash `$unit` declarations and this module's `-sfcu` isolated `$unit` into
  // `own_body_hash` (excluding unrelated bind directives).
  AstHasher unit_hasher;
  unit_hasher.referenced_packages = &referenced_packages;
  for (const ModuleItem& item : ctx.unit.unit_items) {
    if (const auto* bd = std::get_if<BindDecl>(&item.node); bd != nullptr) {
      const bool targets_root =
          (bd->target_scope == ctx.mod.name || bd->target_scope == ctx.full_path ||
           bd->target_scope.starts_with(std::string(ctx.full_path) + ".") ||
           referenced_modules.contains(bd->target_scope));
      if (!targets_root) {
        continue;
      }
    }
    unit_hasher.HashModuleItem(item);
  }
  if (ctx.mod.compilation_unit_id != 0u &&
      ctx.mod.compilation_unit_id <= ctx.unit.isolated_unit_items.size()) {
    MixU64(unit_hasher.seed, ctx.mod.compilation_unit_id);
    for (const ModuleItem& item : ctx.unit.isolated_unit_items[ctx.mod.compilation_unit_id - 1u]) {
      unit_hasher.HashModuleItem(item);
    }
  }

  {
    Blake3Hasher h_own = Blake3Hasher::WithDomain(kOwnBodyDomain);
    h_own.UpdateU64(root_hasher.seed);
    h_own.UpdateU64(unit_hasher.seed);
    if (ctx.active_config != nullptr) {
      h_own.UpdateU8(1u);
      h_own.UpdateLengthPrefixed(ctx.active_config->name);
      h_own.UpdateU64(static_cast<uint64_t>(ctx.active_config->design_cells.size()));
      for (const auto& [dlib, dcell] : ctx.active_config->design_cells) {
        h_own.UpdateLengthPrefixed(dlib);
        h_own.UpdateLengthPrefixed(dcell);
      }
      h_own.UpdateU64(static_cast<uint64_t>(ctx.active_config->rules.size()));
      for (const ConfigRuleDecl& r : ctx.active_config->rules) {
        h_own.UpdateU8(static_cast<uint8_t>(r.kind));
        h_own.UpdateLengthPrefixed(r.target);
        h_own.UpdateLengthPrefixed(r.use_lib);
        h_own.UpdateLengthPrefixed(r.use_cell);
        h_own.UpdateU64(static_cast<uint64_t>(r.liblist.size()));
        for (const std::string& l : r.liblist) {
          h_own.UpdateLengthPrefixed(l);
        }
      }
    } else {
      h_own.UpdateU8(0u);
    }
    out.own_body_hash = h_own.Finalize128();
  }

  // 2. Hash `param_env_hash`: timescale, interface boundary, resolved parameter/type/array/
  //    aggregate overrides, exact-target `defparam`s for `full_path`, and `liblist_stack`.
  {
    Blake3Hasher h_env = Blake3Hasher::WithDomain(kParamEnvDomain);
    h_env.UpdateU32(static_cast<uint32_t>(ctx.unit.timescale.unit_exp));
    h_env.UpdateU32(static_cast<uint32_t>(ctx.unit.timescale.precision_exp));
    h_env.UpdateU64(ctx.boundary_interface_hash);

    std::vector<std::pair<std::string, ConstValue>> sorted_ov(ctx.overrides.begin(),
                                                              ctx.overrides.end());
    std::ranges::sort(sorted_ov, [](const auto& a, const auto& b) { return a.first < b.first; });
    h_env.UpdateU64(static_cast<uint64_t>(sorted_ov.size()));
    for (const auto& [k, v] : sorted_ov) {
      h_env.UpdateLengthPrefixed(k);
      hash_const_b3(h_env, v);
    }

    if (ctx.type_overrides != nullptr && !ctx.type_overrides->empty()) {
      std::vector<std::pair<std::string, const ResolvedType*>> sorted_tv;
      sorted_tv.reserve(ctx.type_overrides->size());
      for (const auto& [k, rt] : *ctx.type_overrides) {
        sorted_tv.emplace_back(k, &rt);
      }
      std::ranges::sort(sorted_tv, [](const auto& a, const auto& b) { return a.first < b.first; });
      h_env.UpdateU64(static_cast<uint64_t>(sorted_tv.size()));
      for (const auto& [k, rt] : sorted_tv) {
        h_env.UpdateLengthPrefixed(k);
        const TypeGUID tg = !rt->type_guid.IsZero() ? rt->type_guid : ComputeTypeGUID(*rt);
        h_env.UpdateU64(tg.lo);
        h_env.UpdateU64(tg.hi);
        h_env.UpdateU8(static_cast<uint8_t>(rt->net_kind));
        h_env.UpdateU8(static_cast<uint8_t>(rt->drive_strength.strength0));
        h_env.UpdateU8(static_cast<uint8_t>(rt->drive_strength.strength1));
        h_env.UpdateU8(static_cast<uint8_t>(rt->charge_strength));
      }
    } else {
      h_env.UpdateU64(0u);
    }

    if (ctx.array_overrides != nullptr && !ctx.array_overrides->empty()) {
      std::vector<std::pair<std::string, const std::vector<ConstValue>*>> sorted_av;
      sorted_av.reserve(ctx.array_overrides->size());
      for (const auto& [k, elems] : *ctx.array_overrides) {
        sorted_av.emplace_back(k, &elems);
      }
      std::ranges::sort(sorted_av, [](const auto& a, const auto& b) { return a.first < b.first; });
      h_env.UpdateU64(static_cast<uint64_t>(sorted_av.size()));
      for (const auto& [k, elems] : sorted_av) {
        h_env.UpdateLengthPrefixed(k);
        h_env.UpdateU64(static_cast<uint64_t>(elems->size()));
        for (const ConstValue& e : *elems) {
          hash_const_b3(h_env, e);
        }
      }
    } else {
      h_env.UpdateU64(0u);
    }

    if (ctx.aggregate_overrides != nullptr && !ctx.aggregate_overrides->empty()) {
      std::vector<std::pair<std::string, StableHash128>> sorted_agg;
      sorted_agg.reserve(ctx.aggregate_overrides->size());
      for (const auto& [k, agg] : *ctx.aggregate_overrides) {
        sorted_agg.emplace_back(
            k, agg != nullptr ? ComputeAggregateConstHash128(*agg) : StableHash128{});
      }
      std::ranges::sort(sorted_agg, [](const auto& a, const auto& b) { return a.first < b.first; });
      h_env.UpdateU64(static_cast<uint64_t>(sorted_agg.size()));
      for (const auto& [k, h128] : sorted_agg) {
        h_env.UpdateLengthPrefixed(k);
        h_env.UpdateU64(h128.lo);
        h_env.UpdateU64(h128.hi);
      }
    } else {
      h_env.UpdateU64(0u);
    }

    if (const auto dpit = ctx.defparams_by_inst.find(std::string(ctx.full_path));
        dpit != ctx.defparams_by_inst.end() && !dpit->second.empty()) {
      std::vector<std::pair<std::string, ConstValue>> sorted_kv(dpit->second.begin(),
                                                                dpit->second.end());
      std::ranges::sort(sorted_kv, [](const auto& a, const auto& b) { return a.first < b.first; });
      h_env.UpdateU64(static_cast<uint64_t>(sorted_kv.size()));
      for (const auto& [k, v] : sorted_kv) {
        h_env.UpdateLengthPrefixed(k);
        hash_const_b3(h_env, v);
      }
    } else {
      h_env.UpdateU64(0u);
    }

    h_env.UpdateU64(static_cast<uint64_t>(ctx.liblist_stack.size()));
    for (const std::vector<std::string>& ll : ctx.liblist_stack) {
      h_env.UpdateU64(static_cast<uint64_t>(ll.size()));
      for (const std::string& lib : ll) {
        h_env.UpdateLengthPrefixed(lib);
      }
    }
    out.param_env_hash = h_env.Finalize128();
  }

  // 3. Walk reachable descendant modules/interfaces to collect:
  //    - Per-module `.svbmi` interface hashes (for `dep_interface_hash` — NEVER bodies!)
  //    - Full descendant body hashes (for `subtree_hash` ONLY!)
  //    - Transitively referenced packages (for `dep_interface_hash` via `.svbmi`!)
  std::vector<std::pair<std::string, StableHash128>> mod_bmi_entries;
  std::vector<std::pair<std::string, uint64_t>> descendant_body_hashes;
  std::vector<uint32_t> visited_iso_cu_ids;
  if (ctx.mod.compilation_unit_id != 0u &&
      ctx.mod.compilation_unit_id <= ctx.unit.isolated_unit_items.size()) {
    visited_iso_cu_ids.push_back(ctx.mod.compilation_unit_id);
  }

  std::vector<std::string> mod_queue(referenced_modules.begin(), referenced_modules.end());
  std::ranges::sort(mod_queue);
  std::unordered_set<std::string> processed_mod_names;
  processed_mod_names.insert(ctx.mod.name);

  for (size_t qi = 0; qi < mod_queue.size(); ++qi) {
    const std::string mname = mod_queue[qi];
    if (!processed_mod_names.insert(mname).second) {
      continue;
    }

    std::vector<const ModuleDecl*> cands;
    if (const auto it = ctx.modules.find(mname); it != ctx.modules.end() && it->second != nullptr) {
      cands.push_back(it->second);
    }
    const std::string suffix = std::string(1u, '\0') + mname;
    for (const auto& [lkey, mptr] : ctx.modules_by_lib) {
      if (mptr != nullptr && lkey.ends_with(suffix)) {
        if (std::ranges::find(cands, mptr) == cands.end()) {
          cands.push_back(mptr);
        }
      }
    }
    std::ranges::sort(cands, [](const ModuleDecl* a, const ModuleDecl* b) {
      if (a->library_name != b->library_name) {
        return a->library_name < b->library_name;
      }
      return a->name < b->name;
    });

    if (cands.empty()) {
      // Module AST is absent from the current CompilationUnit (e.g. Thin-Elab mode).
      // Look up its `.svbmi` interface hash in `external_module_bmi_hashes` if supplied.
      if (ctx.external_module_bmi_hashes != nullptr) {
        if (const auto eit = ctx.external_module_bmi_hashes->find(mname);
            eit != ctx.external_module_bmi_hashes->end()) {
          out.has_external_children = true;
          mod_bmi_entries.emplace_back(mname, eit->second);
          continue;
        }
      }
      mod_bmi_entries.emplace_back(mname, StableHash128{});
      continue;
    }

    out.has_local_children = true;

    // Record the `.svbmi` interface hash (preferring external override if present so Thin-Elab
    // and full elaboration agree bit-for-bit on single-library units).
    if (cands.size() == 1u) {
      StableHash128 mhash{};
      if (ctx.external_module_bmi_hashes != nullptr) {
        if (const auto eit = ctx.external_module_bmi_hashes->find(mname);
            eit != ctx.external_module_bmi_hashes->end()) {
          mhash = eit->second;
        } else {
          mhash = syntax::ComputeModuleInterfaceHash(*cands[0]);
        }
      } else {
        mhash = syntax::ComputeModuleInterfaceHash(*cands[0]);
      }
      mod_bmi_entries.emplace_back(mname, mhash);
    } else {
      Blake3Hasher mh_multi = Blake3Hasher::WithDomain("sv.sema.multi_lib_bmi.v1");
      for (const ModuleDecl* mptr : cands) {
        const StableHash128 single = syntax::ComputeModuleInterfaceHash(*mptr);
        mh_multi.UpdateLengthPrefixed(mptr->library_name);
        mh_multi.UpdateU64(single.lo);
        mh_multi.UpdateU64(single.hi);
      }
      mod_bmi_entries.emplace_back(mname, mh_multi.Finalize128());
    }

    for (const ModuleDecl* mptr : cands) {
      if (!visited_mods.insert(mptr).second) {
        continue;
      }
      if (mptr->compilation_unit_id != 0u &&
          mptr->compilation_unit_id <= ctx.unit.isolated_unit_items.size()) {
        visited_iso_cu_ids.push_back(mptr->compilation_unit_id);
      }
      std::unordered_set<std::string> new_mods;
      AstHasher mh;
      mh.referenced_modules = &new_mods;
      mh.referenced_packages = &referenced_packages;
      mh.HashModuleDecl(*mptr);
      descendant_body_hashes.emplace_back(
          mptr->library_name.empty() ? mptr->name : (mptr->library_name + "." + mptr->name),
          mh.seed);
      std::vector<std::string> sorted_new(new_mods.begin(), new_mods.end());
      std::ranges::sort(sorted_new);
      for (const std::string& nm : sorted_new) {
        if (referenced_modules.insert(nm).second) {
          mod_queue.push_back(nm);
        }
      }
    }
  }

  // 4. Transitively collect `.svbmi` package interface hashes for all referenced packages.
  std::vector<std::pair<std::string, StableHash128>> pkg_bmi_entries;
  std::vector<std::pair<std::string, uint64_t>> pkg_full_hashes;
  {
    std::unordered_set<std::string> visited_pkgs;
    std::vector<std::string> pkg_queue(referenced_packages.begin(), referenced_packages.end());
    std::ranges::sort(pkg_queue);
    for (size_t pi = 0; pi < pkg_queue.size(); ++pi) {
      const std::string pname = pkg_queue[pi];
      if (!visited_pkgs.insert(pname).second) {
        continue;
      }
      const auto pit = ctx.packages.find(pname);
      if (pit == ctx.packages.end() || pit->second == nullptr) {
        if (ctx.external_package_bmi_hashes != nullptr) {
          if (const auto eit = ctx.external_package_bmi_hashes->find(pname);
              eit != ctx.external_package_bmi_hashes->end()) {
            pkg_bmi_entries.emplace_back(pname, eit->second);
            continue;
          }
        }
        continue;
      }

      StableHash128 phash{};
      if (ctx.external_package_bmi_hashes != nullptr) {
        if (const auto eit = ctx.external_package_bmi_hashes->find(pname);
            eit != ctx.external_package_bmi_hashes->end()) {
          phash = eit->second;
        } else {
          phash = syntax::ComputePackageInterfaceHash(*pit->second);
        }
      } else {
        phash = syntax::ComputePackageInterfaceHash(*pit->second);
      }
      pkg_bmi_entries.emplace_back(pname, phash);

      std::unordered_set<std::string> more_pkgs;
      AstHasher ph;
      ph.referenced_packages = &more_pkgs;
      ph.HashPackageDecl(*pit->second);
      pkg_full_hashes.emplace_back(pname, ph.seed);
      std::vector<std::string> sorted_more(more_pkgs.begin(), more_pkgs.end());
      std::ranges::sort(sorted_more);
      for (const std::string& mp : sorted_more) {
        if (!visited_pkgs.contains(mp)) {
          pkg_queue.push_back(mp);
        }
      }
    }
  }

  std::ranges::sort(mod_bmi_entries,
                    [](const auto& a, const auto& b) { return a.first < b.first; });
  std::ranges::sort(pkg_bmi_entries,
                    [](const auto& a, const auto& b) { return a.first < b.first; });

  {
    Blake3Hasher h_dep = Blake3Hasher::WithDomain(kDepIfaceDomain);
    h_dep.UpdateU64(static_cast<uint64_t>(mod_bmi_entries.size()));
    for (const auto& [mname, mhash] : mod_bmi_entries) {
      h_dep.UpdateU8(1u);
      h_dep.UpdateLengthPrefixed(mname);
      h_dep.UpdateU64(mhash.lo);
      h_dep.UpdateU64(mhash.hi);
    }
    h_dep.UpdateU64(static_cast<uint64_t>(pkg_bmi_entries.size()));
    for (const auto& [pname, phash] : pkg_bmi_entries) {
      h_dep.UpdateU8(2u);
      h_dep.UpdateLengthPrefixed(pname);
      h_dep.UpdateU64(phash.lo);
      h_dep.UpdateU64(phash.hi);
    }
    out.dep_interface_hash = h_dep.Finalize128();
  }

  // 5. Compute 256-bit body-level `partition_key` (independent of descendant RTL bodies!).
  {
    const std::string_view mod_lib = ctx.mod.library_name.empty()
                                         ? std::string_view("work")
                                         : std::string_view(ctx.mod.library_name);
    Blake3Hasher h_key = Blake3Hasher::WithDomain(kPartitionKeyDomain);
    h_key.UpdateLengthPrefixed(ctx.mod.name);
    h_key.UpdateLengthPrefixed(mod_lib);
    h_key.UpdateLengthPrefixed(ctx.full_path);
    h_key.UpdateU64(out.own_body_hash.lo);
    h_key.UpdateU64(out.own_body_hash.hi);
    h_key.UpdateU64(out.param_env_hash.lo);
    h_key.UpdateU64(out.param_env_hash.hi);
    h_key.UpdateU64(out.dep_interface_hash.lo);
    h_key.UpdateU64(out.dep_interface_hash.hi);
    h_key.UpdateLengthPrefixed(kDefaultSemaPartitionAbiTag);
    out.partition_key = h_key.Finalize256();
  }

  // 6. Compute 128-bit `subtree_hash` combining `partition_key` with full descendant module bodies,
  //    descendant `-sfcu` isolated `$unit` scopes, full package hashes, and descendant `defparam`s.
  {
    Blake3Hasher h_sub = Blake3Hasher::WithDomain(kSubtreeDomain);
    h_sub.Update(out.partition_key.bytes);

    std::ranges::sort(descendant_body_hashes,
                      [](const auto& a, const auto& b) { return a.first < b.first; });
    h_sub.UpdateU64(static_cast<uint64_t>(descendant_body_hashes.size()));
    for (const auto& [mkey, mseed] : descendant_body_hashes) {
      h_sub.UpdateLengthPrefixed(mkey);
      h_sub.UpdateU64(mseed);
    }

    if (!visited_iso_cu_ids.empty()) {
      std::ranges::sort(visited_iso_cu_ids);
      const auto uniq = std::ranges::unique(visited_iso_cu_ids);
      visited_iso_cu_ids.erase(uniq.begin(), uniq.end());
      AstHasher ih;
      for (const uint32_t cid : visited_iso_cu_ids) {
        MixU64(ih.seed, cid);
        for (const ModuleItem& item : ctx.unit.isolated_unit_items[cid - 1u]) {
          ih.HashModuleItem(item);
        }
      }
      h_sub.UpdateU64(ih.seed);
    }

    // Include any `$unit` bind directives targeting descendant modules.
    {
      AstHasher bh;
      for (const ModuleItem& item : ctx.unit.unit_items) {
        if (const auto* bd = std::get_if<BindDecl>(&item.node); bd != nullptr) {
          const bool targets_desc =
              (bd->target_scope.starts_with(std::string(ctx.full_path) + ".") ||
               referenced_modules.contains(bd->target_scope));
          if (targets_desc) {
            bh.HashModuleItem(item);
          }
        }
      }
      h_sub.UpdateU64(bh.seed);
    }

    std::ranges::sort(pkg_full_hashes,
                      [](const auto& a, const auto& b) { return a.first < b.first; });
    h_sub.UpdateU64(static_cast<uint64_t>(pkg_full_hashes.size()));
    for (const auto& [pname, pseed] : pkg_full_hashes) {
      h_sub.UpdateLengthPrefixed(pname);
      h_sub.UpdateU64(pseed);
    }

    const std::string prefix = std::string(ctx.full_path) + ".";
    std::vector<std::string> matching_dp_paths;
    for (const auto& [target_inst, _] : ctx.defparams_by_inst) {
      if (target_inst.starts_with(prefix)) {
        matching_dp_paths.push_back(target_inst);
      }
    }
    std::ranges::sort(matching_dp_paths);
    h_sub.UpdateU64(static_cast<uint64_t>(matching_dp_paths.size()));
    for (const std::string& dp_path : matching_dp_paths) {
      h_sub.UpdateLengthPrefixed(dp_path);
      const auto& kv_map = ctx.defparams_by_inst.at(dp_path);
      std::vector<std::pair<std::string, ConstValue>> sorted_kv(kv_map.begin(), kv_map.end());
      std::ranges::sort(sorted_kv, [](const auto& a, const auto& b) { return a.first < b.first; });
      for (const auto& [k, v] : sorted_kv) {
        h_sub.UpdateLengthPrefixed(k);
        hash_const_b3(h_sub, v);
      }
    }

    out.subtree_hash = h_sub.Finalize128();
  }

  return out;
}

uint64_t ComputePartitionFingerprint(const PartitionFingerprintContext& ctx) {
  return ComputePartitionDigests(ctx).subtree_hash.lo;
}

}  // namespace detail

}  // namespace sv::sema
