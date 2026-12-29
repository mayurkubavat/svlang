/// @file
/// @brief Canonical human-readable formatting for SystemVerilog data types, resolved types, and
/// call signatures.
///
/// Invariant: produces deterministic type strings for diagnostics and `$typename`.

#include "sv/sema/type_format.hpp"

#include <sstream>
#include <type_traits>
#include <variant>

#include "sv/base/format.hpp"

namespace sv::sema {

namespace {

std::string_view NetKindName(syntax::NetKind nk) noexcept {
  switch (nk) {
    case syntax::NetKind::kNone:
      return "";
    case syntax::NetKind::kWire:
      return "wire";
    case syntax::NetKind::kUwire:
      return "uwire";
    case syntax::NetKind::kTri:
      return "tri";
    case syntax::NetKind::kTri0:
      return "tri0";
    case syntax::NetKind::kTri1:
      return "tri1";
    case syntax::NetKind::kTriand:
      return "triand";
    case syntax::NetKind::kTrior:
      return "trior";
    case syntax::NetKind::kTrireg:
      return "trireg";
    case syntax::NetKind::kWand:
      return "wand";
    case syntax::NetKind::kWor:
      return "wor";
    case syntax::NetKind::kSupply0:
      return "supply0";
    case syntax::NetKind::kSupply1:
      return "supply1";
    case syntax::NetKind::kInterconnect:
      return "interconnect";
    case syntax::NetKind::kUserDefined:
      return "nettype";
  }
  return "";
}

std::string_view UnaryOpStr(syntax::UnaryOp op) noexcept {
  switch (op) {
    case syntax::UnaryOp::kPlus:
      return "+";
    case syntax::UnaryOp::kMinus:
      return "-";
    case syntax::UnaryOp::kBitNot:
      return "~";
    case syntax::UnaryOp::kLogNot:
      return "!";
    case syntax::UnaryOp::kRedAnd:
      return "&";
    case syntax::UnaryOp::kRedNand:
      return "~&";
    case syntax::UnaryOp::kRedOr:
      return "|";
    case syntax::UnaryOp::kRedNor:
      return "~|";
    case syntax::UnaryOp::kRedXor:
      return "^";
    case syntax::UnaryOp::kRedXnor:
      return "~^";
    case syntax::UnaryOp::kPreInc:
    case syntax::UnaryOp::kPostInc:
      return "++";
    case syntax::UnaryOp::kPreDec:
    case syntax::UnaryOp::kPostDec:
      return "--";
  }
  return "";
}

std::string_view BinaryOpStr(syntax::BinaryOp op) noexcept {
  switch (op) {
    case syntax::BinaryOp::kAdd:
      return "+";
    case syntax::BinaryOp::kSub:
      return "-";
    case syntax::BinaryOp::kMul:
      return "*";
    case syntax::BinaryOp::kDiv:
      return "/";
    case syntax::BinaryOp::kMod:
      return "%";
    case syntax::BinaryOp::kPow:
      return "**";
    case syntax::BinaryOp::kBitAnd:
      return "&";
    case syntax::BinaryOp::kBitOr:
      return "|";
    case syntax::BinaryOp::kBitXor:
      return "^";
    case syntax::BinaryOp::kBitXnor:
      return "~^";
    case syntax::BinaryOp::kLogAnd:
      return "&&";
    case syntax::BinaryOp::kLogOr:
      return "||";
    case syntax::BinaryOp::kEq:
      return "==";
    case syntax::BinaryOp::kNeq:
      return "!=";
    case syntax::BinaryOp::kCaseEq:
      return "===";
    case syntax::BinaryOp::kCaseNeq:
      return "!==";
    case syntax::BinaryOp::kWildEq:
      return "==?";
    case syntax::BinaryOp::kWildNeq:
      return "!=?";
    case syntax::BinaryOp::kLt:
      return "<";
    case syntax::BinaryOp::kLe:
      return "<=";
    case syntax::BinaryOp::kGt:
      return ">";
    case syntax::BinaryOp::kGe:
      return ">=";
    case syntax::BinaryOp::kShl:
      return "<<";
    case syntax::BinaryOp::kShr:
      return ">>";
    case syntax::BinaryOp::kAShl:
      return "<<<";
    case syntax::BinaryOp::kAShr:
      return ">>>";
    case syntax::BinaryOp::kImplies:
      return "->";
    case syntax::BinaryOp::kIff:
      return "<->";
  }
  return "";
}

std::string FormatDoubleCompact(double val) {
  std::ostringstream oss;
  oss << val;
  return oss.str();
}

void AppendPackedDims(std::string& out, std::span<const syntax::RangeDim> dims) {
  if (dims.empty()) {
    return;
  }
  out.push_back(' ');
  for (const syntax::RangeDim& d : dims) {
    out.append(FormatRangeDim(d));
  }
}

void AppendSigning(std::string& out, bool default_signed, bool is_signed, bool explicit_unsigned) {
  if (default_signed) {
    if (explicit_unsigned || !is_signed) {
      out.append(" unsigned");
    }
  } else {
    if (is_signed) {
      out.append(" signed");
    } else if (explicit_unsigned) {
      out.append(" unsigned");
    }
  }
}

}  // namespace

std::string FormatRangeDim(const syntax::RangeDim& dim) {
  switch (dim.kind) {
    case syntax::RangeDim::Kind::kRange: {
      const std::string msb = dim.msb != nullptr ? FormatExpr(*dim.msb) : "?";
      const std::string lsb = dim.lsb != nullptr ? FormatExpr(*dim.lsb) : "?";
      return "[" + msb + ":" + lsb + "]";
    }
    case syntax::RangeDim::Kind::kSize: {
      const std::string sz = dim.msb != nullptr ? FormatExpr(*dim.msb) : "";
      return "[" + sz + "]";
    }
    case syntax::RangeDim::Kind::kDynamic:
      return "[]";
    case syntax::RangeDim::Kind::kQueue: {
      if (dim.msb != nullptr) {
        return "[$:" + FormatExpr(*dim.msb) + "]";
      }
      return "[$]";
    }
    case syntax::RangeDim::Kind::kAssociative:
      return "[" + (dim.assoc_key_type.empty() ? "*" : dim.assoc_key_type) + "]";
  }
  return "[]";
}

std::string FormatExpr(const syntax::Expr& expr) {
  return std::visit(
      [](const auto& node) -> std::string {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, syntax::IntLiteralExpr>) {
          return node.raw;
        } else if constexpr (std::is_same_v<T, syntax::RealLiteralExpr>) {
          return FormatDoubleCompact(node.value);
        } else if constexpr (std::is_same_v<T, syntax::TimeLiteralExpr>) {
          return node.raw;
        } else if constexpr (std::is_same_v<T, syntax::StringLiteralExpr>) {
          return "\"" + node.value + "\"";
        } else if constexpr (std::is_same_v<T, syntax::DollarExpr>) {
          return "$";
        } else if constexpr (std::is_same_v<T, syntax::NullExpr>) {
          return "null";
        } else if constexpr (std::is_same_v<T, syntax::ThisExpr>) {
          return "this";
        } else if constexpr (std::is_same_v<T, syntax::SuperExpr>) {
          return "super";
        } else if constexpr (std::is_same_v<T, syntax::IdentExpr>) {
          if (!node.scope_chain.empty()) {
            return FormatScopeChain(node.scope_chain, node.name);
          }
          if (!node.package_scope.empty()) {
            return node.package_scope + "::" + node.name;
          }
          return node.name;
        } else if constexpr (std::is_same_v<T, syntax::MemberExpr>) {
          const std::string base = node.base != nullptr ? FormatExpr(*node.base) : "";
          return base + "." + node.member;
        } else if constexpr (std::is_same_v<T, syntax::IndexExpr>) {
          const std::string base = node.base != nullptr ? FormatExpr(*node.base) : "";
          const std::string idx = node.index != nullptr ? FormatExpr(*node.index) : "";
          return base + "[" + idx + "]";
        } else if constexpr (std::is_same_v<T, syntax::SliceExpr>) {
          const std::string base = node.base != nullptr ? FormatExpr(*node.base) : "";
          const std::string lhs = node.lhs != nullptr ? FormatExpr(*node.lhs) : "";
          const std::string rhs = node.rhs != nullptr ? FormatExpr(*node.rhs) : "";
          std::string_view sep = ":";
          if (node.kind == syntax::SliceKind::kIndexedPlus) {
            sep = "+:";
          } else if (node.kind == syntax::SliceKind::kIndexedMinus) {
            sep = "-:";
          }
          return base + "[" + lhs + std::string(sep) + rhs + "]";
        } else if constexpr (std::is_same_v<T, syntax::ConcatExpr>) {
          std::string out = "{";
          for (size_t i = 0; i < node.elements.size(); ++i) {
            if (i > 0) {
              out.append(", ");
            }
            if (node.elements[i] != nullptr) {
              out.append(FormatExpr(*node.elements[i]));
            }
          }
          out.push_back('}');
          return out;
        } else if constexpr (std::is_same_v<T, syntax::ReplicateExpr>) {
          std::string out = "{";
          if (node.count != nullptr) {
            out.append(FormatExpr(*node.count));
          }
          out.push_back('{');
          for (size_t i = 0; i < node.elements.size(); ++i) {
            if (i > 0) {
              out.append(", ");
            }
            if (node.elements[i] != nullptr) {
              out.append(FormatExpr(*node.elements[i]));
            }
          }
          out.append("}}");
          return out;
        } else if constexpr (std::is_same_v<T, syntax::UnaryExpr>) {
          const std::string op(UnaryOpStr(node.op));
          const std::string operand = node.operand != nullptr ? FormatExpr(*node.operand) : "";
          if (node.op == syntax::UnaryOp::kPostInc || node.op == syntax::UnaryOp::kPostDec) {
            return operand + op;
          }
          return op + operand;
        } else if constexpr (std::is_same_v<T, syntax::BinaryExpr>) {
          const std::string lhs = node.lhs != nullptr ? FormatExpr(*node.lhs) : "";
          const std::string rhs = node.rhs != nullptr ? FormatExpr(*node.rhs) : "";
          return lhs + " " + std::string(BinaryOpStr(node.op)) + " " + rhs;
        } else if constexpr (std::is_same_v<T, syntax::TernaryExpr>) {
          const std::string c = node.cond != nullptr ? FormatExpr(*node.cond) : "";
          const std::string t = node.then_expr != nullptr ? FormatExpr(*node.then_expr) : "";
          const std::string e = node.else_expr != nullptr ? FormatExpr(*node.else_expr) : "";
          return c + " ? " + t + " : " + e;
        } else if constexpr (std::is_same_v<T, syntax::CallExpr>) {
          std::string out = node.callee != nullptr ? FormatExpr(*node.callee) : "";
          out.push_back('(');
          for (size_t i = 0; i < node.args.size(); ++i) {
            if (i > 0) {
              out.append(", ");
            }
            if (i < node.arg_names.size() && !node.arg_names[i].empty()) {
              out.push_back('.');
              out.append(node.arg_names[i]);
              out.push_back('(');
              if (node.args[i] != nullptr) {
                out.append(FormatExpr(*node.args[i]));
              }
              out.push_back(')');
            } else if (node.args[i] != nullptr) {
              out.append(FormatExpr(*node.args[i]));
            }
          }
          out.push_back(')');
          return out;
        } else if constexpr (std::is_same_v<T, syntax::CastExpr>) {
          std::string target;
          if (node.target_data_type != nullptr) {
            target = FormatDataType(*node.target_data_type);
          } else if (!node.target_type.empty()) {
            if (!node.scope_chain.empty()) {
              target = FormatScopeChain(node.scope_chain, node.target_type);
            } else if (!node.package_scope.empty()) {
              target = node.package_scope + "::" + node.target_type;
            } else {
              target = node.target_type;
            }
          } else if (node.width_expr != nullptr) {
            target = FormatExpr(*node.width_expr);
          }
          const std::string op = node.operand != nullptr ? FormatExpr(*node.operand) : "";
          return target + "'(" + op + ")";
        } else if constexpr (std::is_same_v<T, syntax::TypeArgExpr>) {
          return node.type != nullptr ? FormatDataType(*node.type) : "";
        } else if constexpr (std::is_same_v<T, syntax::TypeOpExpr>) {
          if (node.data_type != nullptr) {
            return "type(" + FormatDataType(*node.data_type) + ")";
          }
          if (node.expr != nullptr) {
            return "type(" + FormatExpr(*node.expr) + ")";
          }
          return "type()";
        } else if constexpr (std::is_same_v<T, syntax::NewExpr>) {
          std::string out;
          if (!node.scope_chain.empty()) {
            out = FormatScopeChain(node.scope_chain, "new");
          } else if (!node.class_scope.empty()) {
            out = node.class_scope + "::new";
          } else {
            out = "new";
          }
          if (node.array_size != nullptr) {
            out.push_back('[');
            out.append(FormatExpr(*node.array_size));
            out.push_back(']');
          }
          if (!node.args.empty()) {
            out.push_back('(');
            for (size_t i = 0; i < node.args.size(); ++i) {
              if (i > 0) {
                out.append(", ");
              }
              if (node.args[i] != nullptr) {
                out.append(FormatExpr(*node.args[i]));
              }
            }
            out.push_back(')');
          }
          return out;
        } else {
          return "<expr>";
        }
      },
      expr.node);
}

std::string FormatClassParamArgs(std::span<const syntax::ClassParamArg> args) {
  if (args.empty()) {
    return {};
  }
  std::string out = "#(";
  for (size_t i = 0; i < args.size(); ++i) {
    if (i > 0) {
      out.append(", ");
    }
    const syntax::ClassParamArg& arg = args[i];
    std::string val;
    if (arg.is_type && arg.type_val != nullptr) {
      val = FormatDataType(*arg.type_val);
    } else if (arg.expr_val != nullptr) {
      val = FormatExpr(*arg.expr_val);
    } else if (arg.type_val != nullptr) {
      val = FormatDataType(*arg.type_val);
    }
    if (!arg.param_name.empty()) {
      out.push_back('.');
      out.append(arg.param_name);
      out.push_back('(');
      out.append(val);
      out.push_back(')');
    } else {
      out.append(val);
    }
  }
  out.push_back(')');
  return out;
}

std::string FormatDataType(const syntax::DataType& dt) {
  if (dt.is_type_op) {
    if (dt.type_op_expr != nullptr) {
      return "type(" + FormatExpr(*dt.type_op_expr) + ")";
    }
    return "type(" + dt.type_name + ")";
  }

  std::string out;
  if (dt.net_kind != syntax::NetKind::kNone) {
    const std::string_view nk = NetKindName(dt.net_kind);
    if (!nk.empty()) {
      out.append(nk);
    }
  }

  auto append_prefix_space = [&out]() {
    if (!out.empty() && out.back() != ' ') {
      out.push_back(' ');
    }
  };

  switch (dt.kind) {
    case syntax::BaseTypeKind::kLogic:
      if (dt.net_kind == syntax::NetKind::kNone) {
        out.append("logic");
      }
      AppendSigning(out, /*default_signed=*/false, dt.is_signed, dt.explicit_unsigned);
      break;
    case syntax::BaseTypeKind::kBit:
      append_prefix_space();
      out.append("bit");
      AppendSigning(out, /*default_signed=*/false, dt.is_signed, dt.explicit_unsigned);
      break;
    case syntax::BaseTypeKind::kInt:
      append_prefix_space();
      out.append("int");
      AppendSigning(out, /*default_signed=*/true, dt.is_signed, dt.explicit_unsigned);
      break;
    case syntax::BaseTypeKind::kInteger:
      append_prefix_space();
      out.append("integer");
      AppendSigning(out, /*default_signed=*/true, dt.is_signed, dt.explicit_unsigned);
      break;
    case syntax::BaseTypeKind::kShortint:
      append_prefix_space();
      out.append("shortint");
      AppendSigning(out, /*default_signed=*/true, dt.is_signed, dt.explicit_unsigned);
      break;
    case syntax::BaseTypeKind::kLongint:
      append_prefix_space();
      out.append("longint");
      AppendSigning(out, /*default_signed=*/true, dt.is_signed, dt.explicit_unsigned);
      break;
    case syntax::BaseTypeKind::kByte:
      append_prefix_space();
      out.append("byte");
      AppendSigning(out, /*default_signed=*/true, dt.is_signed, dt.explicit_unsigned);
      break;
    case syntax::BaseTypeKind::kTime:
      append_prefix_space();
      out.append("time");
      AppendSigning(out, /*default_signed=*/false, dt.is_signed, dt.explicit_unsigned);
      break;
    case syntax::BaseTypeKind::kReal:
      append_prefix_space();
      out.append(dt.is_shortreal ? "shortreal" : "real");
      break;
    case syntax::BaseTypeKind::kString:
      append_prefix_space();
      out.append("string");
      break;
    case syntax::BaseTypeKind::kEvent:
      append_prefix_space();
      out.append("event");
      break;
    case syntax::BaseTypeKind::kChandle:
      append_prefix_space();
      out.append("chandle");
      break;
    case syntax::BaseTypeKind::kVoid:
      append_prefix_space();
      out.append("void");
      break;
    case syntax::BaseTypeKind::kVirtualInterface:
      append_prefix_space();
      out.append("virtual ");
      if (!dt.package_name.empty()) {
        out.append(dt.package_name);
        out.append("::");
      }
      out.append(dt.type_name);
      out.append(FormatClassParamArgs(dt.class_param_args));
      if (!dt.modport_name.empty()) {
        out.push_back('.');
        out.append(dt.modport_name);
      }
      break;
    case syntax::BaseTypeKind::kNamed:
      append_prefix_space();
      if (!dt.package_name.empty()) {
        out.append(dt.package_name);
        out.append("::");
      }
      if (!dt.scope_segments.empty()) {
        out.append(FormatScopeChain(dt.scope_segments));
        out.append("::");
      }
      out.append(dt.type_name);
      out.append(FormatClassParamArgs(dt.class_param_args));
      if (!dt.modport_name.empty()) {
        out.push_back('.');
        out.append(dt.modport_name);
      }
      AppendSigning(out, /*default_signed=*/false, dt.is_signed, dt.explicit_unsigned);
      break;
    case syntax::BaseTypeKind::kEnum:
      append_prefix_space();
      out.append("enum");
      if (dt.enum_base != nullptr) {
        out.push_back(' ');
        out.append(FormatDataType(*dt.enum_base));
      }
      if (!dt.enum_members.empty()) {
        out.append(" { ");
        for (size_t i = 0; i < dt.enum_members.size(); ++i) {
          if (i > 0) {
            out.append(", ");
          }
          out.append(dt.enum_members[i].name);
          if (dt.enum_members[i].value != nullptr) {
            out.append(" = ");
            out.append(FormatExpr(*dt.enum_members[i].value));
          }
        }
        out.append(" }");
      }
      break;
    case syntax::BaseTypeKind::kStructPacked:
    case syntax::BaseTypeKind::kUnionPacked:
    case syntax::BaseTypeKind::kUnionTagged:
      append_prefix_space();
      out.append(dt.kind == syntax::BaseTypeKind::kStructPacked ? "struct" : "union");
      if (dt.kind == syntax::BaseTypeKind::kUnionTagged) {
        out.append(" tagged");
      }
      if (dt.is_packed) {
        out.append(" packed");
      }
      AppendSigning(out, /*default_signed=*/false, dt.is_signed, dt.explicit_unsigned);
      if (!dt.struct_fields.empty()) {
        out.append(" { ");
        for (const syntax::StructFieldDecl& f : dt.struct_fields) {
          if (f.type != nullptr) {
            out.append(FormatDataType(*f.type));
            out.push_back(' ');
          }
          out.append(f.name);
          for (const syntax::RangeDim& ud : f.unpacked_dims) {
            out.append(FormatRangeDim(ud));
          }
          out.append("; ");
        }
        out.push_back('}');
      }
      break;
  }

  AppendPackedDims(out, dt.packed_dims);
  return out;
}

std::string FormatDataTypeWithDims(const syntax::DataType& dt,
                                   std::span<const syntax::RangeDim> unpacked_dims) {
  std::string out = FormatDataType(dt);
  if (!unpacked_dims.empty()) {
    out.push_back(' ');
    for (const syntax::RangeDim& d : unpacked_dims) {
      out.append(FormatRangeDim(d));
    }
  }
  return out;
}

std::string FormatResolvedType(const ResolvedType& rt) {
  std::string out;
  switch (rt.kind) {
    case syntax::BaseTypeKind::kLogic:
      out = "logic";
      if (rt.is_signed) {
        out.append(" signed");
      }
      break;
    case syntax::BaseTypeKind::kBit:
      out = "bit";
      if (rt.is_signed) {
        out.append(" signed");
      }
      break;
    case syntax::BaseTypeKind::kInt:
      out = rt.is_signed ? "int" : "int unsigned";
      break;
    case syntax::BaseTypeKind::kInteger:
      out = rt.is_signed ? "integer" : "integer unsigned";
      break;
    case syntax::BaseTypeKind::kShortint:
      out = rt.is_signed ? "shortint" : "shortint unsigned";
      break;
    case syntax::BaseTypeKind::kLongint:
      out = rt.is_signed ? "longint" : "longint unsigned";
      break;
    case syntax::BaseTypeKind::kByte:
      out = rt.is_signed ? "byte" : "byte unsigned";
      break;
    case syntax::BaseTypeKind::kTime:
      out = rt.is_signed ? "time signed" : "time";
      break;
    case syntax::BaseTypeKind::kReal:
      out = rt.is_shortreal ? "shortreal" : "real";
      break;
    case syntax::BaseTypeKind::kString:
      out = "string";
      break;
    case syntax::BaseTypeKind::kEvent:
      out = "event";
      break;
    case syntax::BaseTypeKind::kChandle:
      out = "chandle";
      break;
    case syntax::BaseTypeKind::kVoid:
      out = "void";
      break;
    case syntax::BaseTypeKind::kVirtualInterface:
      out = "virtual " + rt.type_name;
      if (!rt.modport_name.empty()) {
        out.push_back('.');
        out.append(rt.modport_name);
      }
      break;
    case syntax::BaseTypeKind::kNamed:
      out = rt.type_name.empty() ? "unknown" : rt.type_name;
      if (!rt.modport_name.empty()) {
        out.push_back('.');
        out.append(rt.modport_name);
      }
      break;
    case syntax::BaseTypeKind::kEnum:
      if (!rt.type_name.empty()) {
        out = rt.type_name;
      } else {
        out = "enum";
        if (rt.width > 1 || !rt.packed_dims.empty()) {
          out.append(sv::Format(" [{}:{}]", rt.msb, rt.lsb));
        }
      }
      return out;
    case syntax::BaseTypeKind::kStructPacked:
      if (!rt.type_name.empty()) {
        return rt.type_name;
      }
      out = rt.is_packed ? "struct packed" : "struct";
      if (rt.is_signed) {
        out.append(" signed");
      }
      break;
    case syntax::BaseTypeKind::kUnionPacked:
      if (!rt.type_name.empty()) {
        return rt.type_name;
      }
      out = rt.is_packed ? "union packed" : "union";
      if (rt.is_signed) {
        out.append(" signed");
      }
      break;
    case syntax::BaseTypeKind::kUnionTagged:
      if (!rt.type_name.empty()) {
        return rt.type_name;
      }
      out = rt.is_packed ? "union tagged packed" : "union tagged";
      if (rt.is_signed) {
        out.append(" signed");
      }
      break;
  }

  if (!rt.packed_dims.empty()) {
    out.push_back(' ');
    for (const auto& [msb, lsb] : rt.packed_dims) {
      out.append(sv::Format("[{}:{}]", msb, lsb));
    }
  } else if ((rt.kind == syntax::BaseTypeKind::kLogic || rt.kind == syntax::BaseTypeKind::kBit) &&
             (rt.width > 1u || rt.msb != 0 || rt.lsb != 0)) {
    out.append(sv::Format(" [{}:{}]", rt.msb, rt.lsb));
  }
  return out;
}

std::string FormatScopedCall(std::span<const std::string> scope_chain,
                             std::string_view callee_or_member) {
  std::string out;
  for (const std::string& seg : scope_chain) {
    if (seg.empty()) {
      continue;
    }
    if (!out.empty()) {
      out.append("::");
    }
    out.append(seg);
  }
  if (!callee_or_member.empty()) {
    if (!out.empty()) {
      out.append("::");
    }
    out.append(callee_or_member);
  }
  return out;
}

std::string FormatScopeChain(std::span<const syntax::ScopeSegment> scope_chain,
                             std::string_view leaf) {
  std::string out;
  for (const syntax::ScopeSegment& seg : scope_chain) {
    if (seg.name.empty()) {
      continue;
    }
    if (!out.empty()) {
      out.append("::");
    }
    out.append(seg.name);
    out.append(FormatClassParamArgs(seg.param_args));
  }
  if (!leaf.empty()) {
    if (!out.empty()) {
      out.append("::");
    }
    out.append(leaf);
  }
  return out;
}

}  // namespace sv::sema
