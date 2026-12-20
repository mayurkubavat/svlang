/// @file
/// @brief SystemC-to-UVM TLM/wrapper skeleton code emitter.
///
/// Invariant: generates self-contained SystemVerilog/UVM interface glue without
/// `clocking`/`modport`.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

#include "sv/base/format.hpp"
#include "sv/base/logic4.hpp"
#include "sv/ir_sc/systemc.hpp"
#include "sv/syntax/ast.hpp"

namespace sv::ir_sc {

namespace {

using syntax::AstBinDecl;
using syntax::AstBinRange;
using syntax::AstConstraintExpr;
using syntax::AstConstraintItem;
using syntax::AstCoverpointDecl;
using syntax::AstCrossDecl;
using syntax::AstDistConstraint;
using syntax::AstForeachConstraint;
using syntax::AstIfElseConstraint;
using syntax::AstImplicationConstraint;
using syntax::AstRandQual;
using syntax::AstSolveOrder;
using syntax::AstUniqueConstraint;
using syntax::BaseTypeKind;
using syntax::BinaryExpr;
using syntax::BinaryOp;
using syntax::ClassDecl;
using syntax::CompilationUnit;
using syntax::ConstraintDecl;
using syntax::CovergroupDecl;
using syntax::DataType;
using syntax::Expr;
using syntax::IdentExpr;
using syntax::InsideExpr;
using syntax::IntLiteralExpr;
using syntax::ModuleItem;
using syntax::PackageDecl;
using syntax::SubprogramDecl;
using syntax::TypedefDecl;
using syntax::UnaryExpr;
using syntax::UnaryOp;
using syntax::VarDecl;

std::string MapSvTypeToCpp(const DataType& dt) {
  if (dt.kind == BaseTypeKind::kNamed && !dt.type_name.empty()) {
    if (dt.type_name == "uvm_reg_field") {
      return "uvm::uvm_reg_field*";
    }
    if (dt.type_name == "uvm_analysis_port") {
      return "uvm::uvm_analysis_port<uvm::uvm_sequence_item>";
    }
    return {dt.type_name.data(), dt.type_name.size()};
  }
  switch (dt.kind) {
    case BaseTypeKind::kString:
      return "std::string";
    case BaseTypeKind::kByte:
      return dt.is_signed ? "int8_t" : "uint8_t";
    case BaseTypeKind::kShortint:
      return dt.is_signed ? "int16_t" : "uint16_t";
    case BaseTypeKind::kInt:
    case BaseTypeKind::kInteger:
      return dt.is_signed ? "int32_t" : "uint32_t";
    case BaseTypeKind::kLongint:
      return dt.is_signed ? "int64_t" : "uint64_t";
    case BaseTypeKind::kReal:
      return "double";
    case BaseTypeKind::kBit:
    case BaseTypeKind::kLogic: {
      if (dt.packed_dims.empty()) {
        return "bool";
      }
      uint64_t width = 32u;
      const auto& d = dt.packed_dims[0];
      if (d.msb != nullptr && d.lsb != nullptr) {
        if (const auto* m = std::get_if<IntLiteralExpr>(&d.msb->node);
            m != nullptr && std::holds_alternative<IntLiteralExpr>(d.lsb->node)) {
          const auto& l = std::get<IntLiteralExpr>(d.lsb->node);
          const auto mv = Logic4::ParseSvLiteral(m->raw);
          const auto lv = Logic4::ParseSvLiteral(l.raw);
          if (mv.has_value() && lv.has_value()) {
            const uint64_t hi = mv->ToU64().value_or(0u);
            const uint64_t lo = lv->ToU64().value_or(0u);
            width = (hi >= lo ? hi - lo : lo - hi) + 1u;
          }
        }
      }
      if (width <= 1u) {
        return "bool";
      }
      if (width <= 8u) {
        return dt.is_signed ? "int8_t" : "uint8_t";
      }
      if (width <= 16u) {
        return dt.is_signed ? "int16_t" : "uint16_t";
      }
      if (width <= 32u) {
        return dt.is_signed ? "int32_t" : "uint32_t";
      }
      if (width <= 64u) {
        return dt.is_signed ? "int64_t" : "uint64_t";
      }
      return sv::Format("sc_dt::sc_bv<{}>", width);
    }
    default:
      return "uint32_t";
  }
}

std::string MapUvmBaseClass(const ClassDecl& cls) {
  if (cls.base_name.empty()) {
    return "";
  }
  const std::string& b = cls.base_name;
  std::string mapped = b;
  if (b == "uvm_sequence_item" || b == "uvm_object" || b == "uvm_component" || b == "uvm_driver" ||
      b == "uvm_monitor" || b == "uvm_agent" || b == "uvm_env" || b == "uvm_scoreboard" ||
      b == "uvm_subscriber" || b == "uvm_test" || b == "uvm_reg" || b == "uvm_reg_block") {
    mapped = "uvm::" + b;
  }
  if (!cls.base_param_args.empty()) {
    mapped.push_back('<');
    for (size_t i = 0; i < cls.base_param_args.size(); ++i) {
      if (i > 0u) {
        mapped += ", ";
      }
      if (cls.base_param_args[i].type_val != nullptr) {
        mapped += MapSvTypeToCpp(*cls.base_param_args[i].type_val);
      } else {
        mapped += "uvm::uvm_sequence_item";
      }
    }
    mapped.push_back('>');
  }
  return mapped;
}

std::string FormatSvLiteralForCpp(std::string_view raw) {
  if (const auto parsed = Logic4::ParseSvLiteral(raw); parsed.has_value()) {
    return sv::Format("{}ULL", parsed->ToU64().value_or(0u));
  }
  return std::string(raw);
}

std::string FormatCraveExpr(const Expr* e) {
  if (e == nullptr) {
    return "true";
  }
  return std::visit(
      [&](const auto& node) -> std::string {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IntLiteralExpr>) {
          return FormatSvLiteralForCpp(node.raw);
        } else if constexpr (std::is_same_v<T, IdentExpr>) {
          return node.name;
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          const std::string_view op = (node.op == UnaryOp::kLogNot)   ? "!"
                                      : (node.op == UnaryOp::kBitNot) ? "~"
                                      : (node.op == UnaryOp::kMinus)  ? "-"
                                                                      : "+";
          return sv::Format("({}{})", op, FormatCraveExpr(node.operand.get()));
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          const char* op = "==";
          switch (node.op) {
            case BinaryOp::kAdd:
              op = "+";
              break;
            case BinaryOp::kSub:
              op = "-";
              break;
            case BinaryOp::kMul:
              op = "*";
              break;
            case BinaryOp::kDiv:
              op = "/";
              break;
            case BinaryOp::kMod:
              op = "%";
              break;
            case BinaryOp::kBitAnd:
              op = "&";
              break;
            case BinaryOp::kBitOr:
              op = "|";
              break;
            case BinaryOp::kBitXor:
              op = "^";
              break;
            case BinaryOp::kLogAnd:
              op = "&&";
              break;
            case BinaryOp::kLogOr:
              op = "||";
              break;
            case BinaryOp::kEq:
              op = "==";
              break;
            case BinaryOp::kNeq:
              op = "!=";
              break;
            case BinaryOp::kLt:
              op = "<";
              break;
            case BinaryOp::kLe:
              op = "<=";
              break;
            case BinaryOp::kGt:
              op = ">";
              break;
            case BinaryOp::kGe:
              op = ">=";
              break;
            case BinaryOp::kShl:
              op = "<<";
              break;
            case BinaryOp::kShr:
              op = ">>";
              break;
            default:
              op = "==";
              break;
          }
          return sv::Format("({} {} {})", FormatCraveExpr(node.lhs.get()), op,
                            FormatCraveExpr(node.rhs.get()));
        } else if constexpr (std::is_same_v<T, InsideExpr>) {
          if (node.ranges.empty()) {
            return "true";
          }
          const std::string lhs = FormatCraveExpr(node.value.get());
          std::string out = "(";
          for (size_t i = 0; i < node.ranges.size(); ++i) {
            if (i > 0u) {
              out += " || ";
            }
            const auto& r = node.ranges[i];
            if (r.high != nullptr) {
              out += sv::Format("(({} >= {}) && ({} <= {}))", lhs, FormatCraveExpr(r.low.get()),
                                lhs, FormatCraveExpr(r.high.get()));
            } else {
              out += sv::Format("({} == {})", lhs, FormatCraveExpr(r.low.get()));
            }
          }
          out.push_back(')');
          return out;
        } else {
          return "true";
        }
      },
      e->node);
}

void EmitConstraintItems(const std::vector<AstConstraintItem>& items, std::string& out,
                         std::string_view indent) {
  for (const AstConstraintItem& item : items) {
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, AstConstraintExpr>) {
            const std::string expr = FormatCraveExpr(node.expr.get());
            if (node.is_soft) {
              out += sv::Format("{}crave::soft_constraint({});\n", indent, expr);
            } else {
              out += sv::Format("{}crave::constraint({});\n", indent, expr);
            }
          } else if constexpr (std::is_same_v<T, AstImplicationConstraint>) {
            const std::string cond = FormatCraveExpr(node.cond.get());
            out += sv::Format("{}crave::if_then({}, [&]() {\n", indent, cond);
            const std::string nested = sv::Format("{}  ", indent);
            EmitConstraintItems(node.body, out, nested);
            out += sv::Format("{}});\n", indent);
          } else if constexpr (std::is_same_v<T, AstIfElseConstraint>) {
            const std::string cond = FormatCraveExpr(node.cond.get());
            out += sv::Format("{}crave::if_then_else({}, [&]() {\n", indent, cond);
            const std::string nested = sv::Format("{}  ", indent);
            EmitConstraintItems(node.then_body, out, nested);
            out += sv::Format("{}}, [&]() {\n", indent);
            EmitConstraintItems(node.else_body, out, nested);
            out += sv::Format("{}});\n", indent);
          } else if constexpr (std::is_same_v<T, AstDistConstraint>) {
            const std::string tgt = FormatCraveExpr(node.target.get());
            out += sv::Format("{}// CRAVE weighted distribution on {}\n", indent, tgt);
            out += sv::Format("{}crave::dist({}, {", indent, tgt);
            for (size_t i = 0; i < node.items.size(); ++i) {
              if (i > 0u) {
                out += ", ";
              }
              const auto& di = node.items[i];
              const std::string lo = FormatCraveExpr(di.low.get());
              const std::string hi = di.high != nullptr ? FormatCraveExpr(di.high.get()) : lo;
              const std::string w = di.weight != nullptr ? FormatCraveExpr(di.weight.get()) : "1";
              out += sv::Format("crave::weighted_range({}, {}, {})", lo, hi, w);
            }
            out += "});\n";
          } else if constexpr (std::is_same_v<T, AstUniqueConstraint>) {
            out += sv::Format("{}crave::unique({", indent);
            for (size_t i = 0; i < node.targets.size(); ++i) {
              if (i > 0u) {
                out += ", ";
              }
              out += FormatCraveExpr(node.targets[i].get());
            }
            out += "});\n";
          } else if constexpr (std::is_same_v<T, AstSolveOrder>) {
            out += sv::Format("{}// solve-before ordering preserved as metadata\n", indent);
          } else if constexpr (std::is_same_v<T, AstForeachConstraint>) {
            std::string vars;
            if (!node.iter_vars.empty()) {
              for (size_t i = 0; i < node.iter_vars.size(); ++i) {
                if (i > 0u) {
                  vars += ", ";
                }
                vars += node.iter_vars[i];
              }
            } else {
              vars = node.iter_var;
            }
            out += sv::Format("{}// foreach ({}[{}])\n", indent, node.array_name, vars);
          }
        },
        item.node);
  }
}

void EmitCovergroup(const CovergroupDecl& cg, std::string& out, std::string_view indent) {
  out += sv::Format("{}class {} : public fc4sc::covergroup {\n", indent, cg.name);
  out += sv::Format("{} public:\n", indent);
  out += sv::Format("{}  CG_CONS({}) ", indent, cg.name);
  out += "{}\n";
  for (const AstCoverpointDecl& cp : cg.coverpoints) {
    const std::string cp_name = cp.name.empty() ? "cp_anon" : cp.name;
    const std::string expr_s = FormatCraveExpr(cp.expr.get());
    out += sv::Format("{}  fc4sc::coverpoint<uint64_t> {}{\n", indent, cp_name);
    out += sv::Format("{}      this, \"{}\", {}", indent, cp_name, expr_s);
    for (const AstBinDecl& bin : cp.bins) {
      out += sv::Format(",\n{}      fc4sc::bin<uint64_t>(\"{}\"", indent, bin.name);
      for (const AstBinRange& r : bin.ranges) {
        const std::string lo = FormatCraveExpr(r.low.get());
        if (r.is_range && r.high != nullptr) {
          out += sv::Format(", fc4sc::interval({}, {})", lo, FormatCraveExpr(r.high.get()));
        } else {
          out += sv::Format(", {}", lo);
        }
      }
      out.push_back(')');
    }
    out += sv::Format("\n{}  };\n", indent);
  }
  for (const AstCrossDecl& cx : cg.crosses) {
    out += sv::Format("{}  fc4sc::cross<uint64_t> {}{this, \"{}\"", indent, cx.name, cx.name);
    for (const std::string& ref : cx.coverpoints) {
      out += sv::Format(", &{}", ref);
    }
    out += "};\n";
  }
  out += sv::Format("{}};\n", indent);
}

void EmitTypedef(const TypedefDecl& td, std::string& out) {
  if (td.type.kind == BaseTypeKind::kEnum && !td.type.enum_members.empty()) {
    out += sv::Format("enum class {} : uint32_t {\n", td.name);
    for (size_t i = 0; i < td.type.enum_members.size(); ++i) {
      const auto& m = td.type.enum_members[i];
      out += sv::Format("  {}", m.name);
      if (m.value != nullptr) {
        out += sv::Format(" = {}", FormatCraveExpr(m.value.get()));
      }
      out += (i + 1u < td.type.enum_members.size()) ? ",\n" : "\n";
    }
    out += "};\n\n";
  }
}

void EmitClass(const ClassDecl& cls, std::string& out, const EmitUvmOptions& opts) {
  const std::string base = MapUvmBaseClass(cls);
  const bool has_rand = [&]() {
    for (const VarDecl& f : cls.fields) {
      if (f.rand_qual != AstRandQual::kNone) {
        return true;
      }
    }
    return false;
  }();

  out += sv::Format("class {}", cls.name);
  if (!base.empty()) {
    out += sv::Format(" : public {}", base);
    if (opts.emit_crave && has_rand) {
      out += ", public crave::rand_obj";
    }
  } else if (opts.emit_crave && has_rand) {
    out += " : public crave::rand_obj";
  }
  out += " {\n public:\n";

  // UVM factory registration macro.
  if (cls.base_name == "uvm_sequence_item" || cls.base_name == "uvm_object" ||
      cls.base_name == "uvm_reg" || cls.base_name == "uvm_reg_block") {
    out += sv::Format("  UVM_OBJECT_UTILS({});\n", cls.name);
  } else if (!cls.base_name.empty()) {
    out += sv::Format("  UVM_COMPONENT_UTILS({});\n", cls.name);
  }

  // Fields (with CRAVE `randv<T>` wrapping for `rand` / `randc`).
  for (const VarDecl& f : cls.fields) {
    const std::string cpp_ty = MapSvTypeToCpp(f.type);
    if (opts.emit_crave && f.rand_qual != AstRandQual::kNone) {
      const std::string_view q = (f.rand_qual == AstRandQual::kRandc) ? "/*randc*/ " : "";
      out += sv::Format("  {}crave::randv<{}> {}{this};\n", q, cpp_ty, f.name);
    } else {
      out += sv::Format("  {} {}", cpp_ty, f.name);
      out += "{};\n";
    }
  }

  // Embedded FC4SC covergroups.
  if (opts.emit_fc4sc) {
    for (const CovergroupDecl& cg : cls.covergroups) {
      out.push_back('\n');
      EmitCovergroup(cg, out, "  ");
    }
  }

  // Constructor.
  out += sv::Format("\n  explicit {}(const std::string& name = \"{}\")", cls.name, cls.name);
  if (!base.empty()) {
    out += sv::Format(" : {}(name)", base);
    if (opts.emit_crave && has_rand) {
      out += ", crave::rand_obj()";
    }
  } else if (opts.emit_crave && has_rand) {
    out += " : crave::rand_obj()";
  }
  out += " {\n";
  if (opts.emit_crave) {
    for (const ConstraintDecl& c : cls.constraints) {
      out += sv::Format("    // constraint {}\n", c.name);
      EmitConstraintItems(c.items, out, "    ");
    }
  }
  out += "  }\n";

  // Method declarations.
  for (const SubprogramDecl& m : cls.methods) {
    if (m.name == "new") {
      continue;
    }
    out += sv::Format("  virtual void {}() ", m.name);
    out += "{}\n";
  }

  out += "};\n\n";
}

void CollectModuleItems(const std::vector<ModuleItem>& items, std::vector<const TypedefDecl*>& tds,
                        std::vector<const ClassDecl*>& classes,
                        std::vector<const CovergroupDecl*>& cgs) {
  for (const ModuleItem& it : items) {
    if (const auto* td = std::get_if<TypedefDecl>(&it.node); td != nullptr) {
      tds.push_back(td);
    } else if (const auto* cl = std::get_if<ClassDecl>(&it.node); cl != nullptr) {
      classes.push_back(cl);
    } else if (const auto* cg = std::get_if<CovergroupDecl>(&it.node); cg != nullptr) {
      cgs.push_back(cg);
    }
  }
}

}  // namespace

Result<std::string> EmitUvmTestbench(const CompilationUnit& unit, const EmitUvmOptions& options) {
  std::vector<const TypedefDecl*> tds;
  std::vector<const ClassDecl*> classes;
  std::vector<const CovergroupDecl*> top_cgs;

  CollectModuleItems(unit.unit_items, tds, classes, top_cgs);
  for (const PackageDecl& pkg : unit.packages) {
    CollectModuleItems(pkg.items, tds, classes, top_cgs);
  }
  for (const auto& mod : unit.modules) {
    CollectModuleItems(mod.items, tds, classes, top_cgs);
  }

  std::string out;
  out += "// Generated by svlang::ir_sc (pure-C++23 SV -> UVM-SystemC / CRAVE / FC4SC bridge)\n";
  out += "#pragma once\n\n";
  out += "#include <cstdint>\n#include <string>\n";
  if (options.include_uvm_headers) {
    out += "#include <uvm>\n";
  }
  if (options.emit_crave) {
    out += "#include <crave/ConstrainedRandom.hpp>\n";
  }
  if (options.emit_fc4sc) {
    out += "#include <fc4sc.hpp>\n";
  }
  out.push_back('\n');

  for (const TypedefDecl* td : tds) {
    EmitTypedef(*td, out);
  }
  for (const CovergroupDecl* cg : top_cgs) {
    if (options.emit_fc4sc) {
      EmitCovergroup(*cg, out, "");
      out.push_back('\n');
    }
  }
  for (const ClassDecl* cls : classes) {
    EmitClass(*cls, out, options);
  }

  return out;
}

}  // namespace sv::ir_sc
