/// @file
/// @brief Extended data-type parser (structs, unions, enums, `nettype`, virtual interfaces, type
/// operators).
///
/// Invariant: part of `sv::syntax::detail::Parser`.

// =============================================================================
// libs/svpp_lang/src/parser_types_ext.cpp — IEEE 1800 §7.3/§7.12/§11.4.14/§11.9
//                                           & Upstream UVM 1.2 Parser Extensions
// =============================================================================
// Modular parser helpers kept out of parser_expr.cpp / parser_decl.cpp /
// parser_stmt.cpp to preserve <=1,000 LOC per translation unit:
//   - Packed & tagged unions (`union [tagged] [packed] { ... }`, §7.3)
//   - Tagged union expressions (`tagged Valid 42`, `tagged Invalid`, §11.9)
//   - Pattern matching (`u matches tagged Valid .v`, §12.6)
//   - Streaming operators (`{>>{...}}`, `{<<8{...}}`, `{<<byte{...}}`, §11.4.14)
//   - Array locator/order/reduction `with (expr)` clauses (§7.12)
//   - Named call/constructor args `.arg(val)`, omitted default args, `$bits(type)`
//   - Block-local & subprogram-local `typedef` declarations
// =============================================================================

#include "parser_internal.hpp"
#include "sv/base/format.hpp"

namespace sv::syntax::detail {

Result<std::string> Parser::ExpectMemberName() {
  switch (Peek().kind) {
    case TokenKind::kIdent:
    case TokenKind::kKwNew:
    case TokenKind::kKwUnique:
    case TokenKind::kKwAnd:
    case TokenKind::kKwOr:
    case TokenKind::kKwXor:
      return Advance().text;
    default:
      return std::unexpected(Error::Make(
          ErrorCode::kCompile,
          sv::Format("expected identifier for member name, got '{}'", Peek().text), Peek().loc));
  }
}

Result<DataType> Parser::ParseUnionType() {
  DataType dt;
  dt.loc = tokens_[pos_ - 1].loc;
  bool is_tagged = false;
  bool is_packed = false;
  while (true) {
    if (Match(TokenKind::kKwTagged)) {
      is_tagged = true;
    } else if (Match(TokenKind::kKwPacked)) {
      is_packed = true;
    } else if (Check(TokenKind::kIdent) && Peek().text == "soft") {
      SV_RETURN_IF_ERROR(
          RequireFeature(LrmFeature::kSv2023SoftPackedUnion, "'union soft packed'", Peek().loc));
      Advance();  // IEEE 1800-2023 §7.3.1 `union soft packed`
    } else if (Check(TokenKind::kKwSigned) || Check(TokenKind::kKwUnsigned)) {
      ParseOptionalSigning(dt);
    } else {
      break;
    }
  }
  dt.kind = is_tagged ? BaseTypeKind::kUnionTagged : BaseTypeKind::kUnionPacked;
  dt.is_packed = is_packed;
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{'"));
  while (!AtEof() && !Check(TokenKind::kRBrace)) {
    SV_ASSIGN_OR_RETURN(DataType ftype, ParseDataType());
    do {
      const SourceLoc floc = Peek().loc;
      SV_ASSIGN_OR_RETURN(std::string fname, ExpectIdent("union field name"));
      std::vector<RangeDim> field_unpacked;
      SV_RETURN_IF_ERROR(ParseUnpackedDims(field_unpacked));
      if (Check(TokenKind::kAssign)) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile,
            sv::Format("default member initializer not allowed on union field '{}'", fname),
            Peek().loc));
      }
      dt.struct_fields.push_back(StructFieldDecl{
          .type = std::make_unique<DataType>(CloneDataType(ftype)),
          .name = std::move(fname),
          .unpacked_dims = std::move(field_unpacked),
          .loc = floc,
      });
    } while (Match(TokenKind::kComma));
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
  SV_RETURN_IF_ERROR(ParsePackedDims(dt.packed_dims));
  return dt;
}

bool Parser::CanStartTaggedOperand() const noexcept {
  const TokenKind k = Peek().kind;
  switch (k) {
    case TokenKind::kIntLiteral:
    case TokenKind::kRealLiteral:
    case TokenKind::kTimeLiteral:
    case TokenKind::kStringLiteral:
    case TokenKind::kIdent:
    case TokenKind::kSystemIdent:
    case TokenKind::kLParen:
    case TokenKind::kLBrace:
    case TokenKind::kTickLBrace:
    case TokenKind::kDollar:
    case TokenKind::kKwNull:
    case TokenKind::kKwThis:
    case TokenKind::kKwSuper:
    case TokenKind::kKwTagged:
    case TokenKind::kPlus:
    case TokenKind::kMinus:
    case TokenKind::kTilde:
    case TokenKind::kBang:
    case TokenKind::kAmp:
    case TokenKind::kPipe:
    case TokenKind::kCaret:
    case TokenKind::kTildeAmp:
    case TokenKind::kTildePipe:
    case TokenKind::kTildeCaret:
      return true;
    default:
      return (IsBuiltinTypeStart(k) || k == TokenKind::kKwSigned || k == TokenKind::kKwUnsigned) &&
             Peek(1).Is(TokenKind::kTick);
  }
}

Result<ExprPtr> Parser::ParseTaggedExpr(SpanAnchor start) {
  SV_ASSIGN_OR_RETURN(std::string member, ExpectIdent("tagged union member"));
  ExprPtr val;
  if (CanStartTaggedOperand()) {
    SV_ASSIGN_OR_RETURN(val, ParseExprPrec(9));
  }
  return MakeExpr(TaggedExpr{.member = std::move(member), .value = std::move(val)}, start);
}

Result<ExprPtr> Parser::ParseMatchesExpr(ExprPtr lhs, SpanAnchor start) {
  SV_RETURN_IF_ERROR(Expect(TokenKind::kKwTagged, "'tagged' in matches pattern"));
  SV_ASSIGN_OR_RETURN(std::string member, ExpectIdent("tagged union member"));
  MatchesExpr me;
  me.expr = std::move(lhs);
  me.member = std::move(member);
  if (Match(TokenKind::kDotStar)) {
    me.is_wildcard = true;
  } else if (Match(TokenKind::kDot)) {
    if (Match(TokenKind::kStar)) {
      me.is_wildcard = true;
    } else {
      SV_ASSIGN_OR_RETURN(me.bind_var, ExpectIdent("pattern variable name"));
    }
  } else if (Match(TokenKind::kTickLBrace)) {
    // IEEE 1800-2023 §12.6 structure/array pattern inside `tagged m '{.v1, 0}`:
    me.is_wildcard = true;
    if (!Check(TokenKind::kRBrace)) {
      do {
        if (Match(TokenKind::kDotStar)) {
          // wildcard element
        } else if (Match(TokenKind::kDot)) {
          if (!Match(TokenKind::kStar)) {
            SV_ASSIGN_OR_RETURN(std::string bname, ExpectIdent("pattern bind variable"));
            if (me.bind_var.empty()) {
              me.bind_var = std::move(bname);
            } else {
              me.extra_bind_vars.push_back(std::move(bname));
            }
          }
        } else if (Check(TokenKind::kIdent) && Peek(1).Is(TokenKind::kColon)) {
          Advance();
          Advance();
          if (Match(TokenKind::kDot)) {
            if (!Match(TokenKind::kStar)) {
              SV_ASSIGN_OR_RETURN(std::string bname, ExpectIdent("pattern bind variable"));
              if (me.bind_var.empty()) {
                me.bind_var = std::move(bname);
              } else {
                me.extra_bind_vars.push_back(std::move(bname));
              }
            }
          } else {
            SV_ASSIGN_OR_RETURN(ExprPtr ignored_p, ParseExpr());
            (void)ignored_p;
          }
        } else {
          SV_ASSIGN_OR_RETURN(ExprPtr ignored_p, ParseExpr());
          (void)ignored_p;
        }
      } while (Match(TokenKind::kComma));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}' in pattern"));
  } else if (CanStartTaggedOperand()) {
    SV_ASSIGN_OR_RETURN(me.literal_pat, ParseExprPrec(9));
  } else {
    me.is_wildcard = true;
  }
  return MakeExpr(std::move(me), start);
}

Result<ExprPtr> Parser::ParseStreamExpr(SpanAnchor start) {
  StreamExpr se;
  se.is_left = Advance().Is(TokenKind::kShl);  // '<<' or '>>'
  if (!Check(TokenKind::kLBrace)) {
    if (IsBuiltinTypeStart(Peek().kind)) {
      SV_ASSIGN_OR_RETURN(DataType st, ParseDataType());
      se.slice_type = std::make_unique<DataType>(std::move(st));
    } else {
      SV_ASSIGN_OR_RETURN(se.slice_expr, ParseExpr());
    }
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' in streaming concatenation"));
  if (!Check(TokenKind::kRBrace)) {
    do {
      SV_ASSIGN_OR_RETURN(ExprPtr elem, ParseExpr());
      // Optional `with [range]` slice suffix on streaming array items (§11.4.14.4).
      if (Match(TokenKind::kKwWith) && Check(TokenKind::kLBracket)) {
        Advance();  // '['
        int depth = 1;
        while (!AtEof() && depth > 0) {
          if (Check(TokenKind::kLBracket)) {
            ++depth;
          } else if (Check(TokenKind::kRBracket)) {
            --depth;
          }
          Advance();
        }
      }
      se.elements.push_back(std::move(elem));
    } while (Match(TokenKind::kComma));
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
  return MakeExpr(std::move(se), start);
}

Status Parser::ParseCallArgList(CompactVector<ExprPtr>& args, CompactVector<std::string>& arg_names,
                                bool allow_type_arg) {
  if (Check(TokenKind::kRParen)) {
    return OkStatus();
  }
  auto push_unnamed_slot = [&]() {
    if (!arg_names.empty()) {
      arg_names.emplace_back();
    }
  };
  auto push_named_slot = [&](std::string aname) {
    if (arg_names.empty() && args.size() > 1u) {
      arg_names.resize(args.size() - 1u);
    }
    arg_names.push_back(std::move(aname));
  };
  while (!AtEof() && !Check(TokenKind::kRParen)) {
    if (Check(TokenKind::kComma)) {
      // Omitted positional default argument: `foo(a, , c)` (IEEE 1800 §13.5.3).
      args.push_back(nullptr);
      push_unnamed_slot();
    } else if (Match(TokenKind::kKwDefault)) {
      // IEEE 1800-2023 §8.17 `super.new(default)` constructor argument forwarding.
      args.push_back(nullptr);
      push_unnamed_slot();
    } else if (Match(TokenKind::kDot)) {
      // Named argument: `.formal_name(expr)` or `.formal_name()` (IEEE 1800 §13.5.4).
      SV_ASSIGN_OR_RETURN(std::string aname, ExpectIdent("named argument"));
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      ExprPtr aval;
      if (!Check(TokenKind::kRParen)) {
        SV_ASSIGN_OR_RETURN(aval, ParseExpr());
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      args.push_back(std::move(aval));
      push_named_slot(std::move(aname));
    } else if (allow_type_arg && IsBuiltinTypeStart(Peek().kind)) {
      // Speculatively parse a type argument (`$bits(byte)`, `$bits(logic [15:0])`, etc.),
      // falling back to `ParseExpr()` for casts or assignment patterns like
      // `$size(logic [7:0]'(4'h5))` or `$size(int'{1})`.
      SpeculativeCheckpoint cp(*this);
      const SpanAnchor tstart = MarkSpan();
      if (auto dt = ParseDataType();
          dt.has_value() && (Check(TokenKind::kComma) || Check(TokenKind::kRParen))) {
        cp.Commit();
        args.push_back(
            MakeExpr(TypeArgExpr{.type = std::make_unique<DataType>(std::move(*dt))}, tstart));
        push_unnamed_slot();
      } else {
        cp.Rollback();
        SV_ASSIGN_OR_RETURN(ExprPtr arg, ParseExpr());
        args.push_back(std::move(arg));
        push_unnamed_slot();
      }
    } else {
      SV_ASSIGN_OR_RETURN(ExprPtr arg, ParseExpr());
      args.push_back(std::move(arg));
      push_unnamed_slot();
    }
    if (!Match(TokenKind::kComma)) {
      break;
    }
    if (Check(TokenKind::kRParen)) {
      // Trailing omitted default arg `foo(a,)`.
      args.push_back(nullptr);
      push_unnamed_slot();
      break;
    }
  }
  return OkStatus();
}

Status Parser::ParseArrayWithClause(CallExpr& call) {
  if (call.callee != nullptr) {
    if (const auto* mem = std::get_if<MemberExpr>(&call.callee->node);
        mem != nullptr && mem->member == "map") {
      SV_RETURN_IF_ERROR(
          RequireFeature(LrmFeature::kSv2023ArrayMap, "'array::map' method", call.callee->loc));
    }
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'with'"));
  SV_ASSIGN_OR_RETURN(call.array_with_expr, ParseExpr());
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  call.has_array_with = true;
  if (call.args.size() == 1u && call.args[0] != nullptr &&
      (call.arg_names.empty() || call.arg_names[0].empty())) {
    if (const auto* id = std::get_if<IdentExpr>(&call.args[0]->node);
        id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      call.array_with_iter = id->name;
      call.args.clear();
      call.arg_names.clear();
      return OkStatus();
    }
  }
  call.array_with_iter = "item";
  return OkStatus();
}

Result<TypedefDecl> Parser::ParseSingleTypedef() {
  const Token kw = Advance();  // 'typedef'
  // Forward typedef: `typedef [interface] class|struct|union|enum Foo;`
  if (Check(TokenKind::kKwInterface) && Peek(1).Is(TokenKind::kKwClass) &&
      Peek(2).Is(TokenKind::kIdent) && Peek(3).Is(TokenKind::kSemicolon)) {
    Advance();
    Advance();
    std::string fname = Advance().text;
    Advance();
    return TypedefDecl{.type = DataType{}, .name = std::move(fname), .loc = kw.loc};
  }
  if ((Check(TokenKind::kKwClass) || Check(TokenKind::kKwStruct) || Check(TokenKind::kKwUnion) ||
       Check(TokenKind::kKwEnum) || Check(TokenKind::kKwInterface)) &&
      Peek(1).Is(TokenKind::kIdent) && Peek(2).Is(TokenKind::kSemicolon)) {
    Advance();
    std::string fname = Advance().text;
    Advance();
    return TypedefDecl{.type = DataType{}, .name = std::move(fname), .loc = kw.loc};
  }
  // IEEE 1800 §6.18 unqualified forward typedef (`typedef type_identifier;`).
  if (Check(TokenKind::kIdent) && Peek(1).Is(TokenKind::kSemicolon)) {
    std::string fname = Advance().text;
    Advance();
    return TypedefDecl{.type = DataType{}, .name = std::move(fname), .loc = kw.loc};
  }
  SV_ASSIGN_OR_RETURN(DataType dt, ParseDataType());
  SV_ASSIGN_OR_RETURN(std::string name, ExpectIdent("typedef name"));
  TypedefDecl td;
  td.type = std::move(dt);
  td.name = std::move(name);
  td.loc = kw.loc;
  SV_RETURN_IF_ERROR(ParseUnpackedDims(td.unpacked_dims));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return td;
}

}  // namespace sv::syntax::detail
