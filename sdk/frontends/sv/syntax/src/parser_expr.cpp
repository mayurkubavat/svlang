/// @file
/// @brief Pratt precedence-climbing expression parser implementing IEEE 1800-2023 Table 11-2.
///
/// Invariant: part of `sv::syntax::detail::Parser`; guards expression nesting depth.

#include <algorithm>
#include <cstdlib>

#include "parser_internal.hpp"
#include "sv/base/format.hpp"

namespace sv::syntax::detail {

Result<ExprPtr> Parser::ParseExprPrec(int min_prec) {
  const SpanAnchor start = MarkSpan();
  SV_ASSIGN_OR_RETURN(ExprPtr lhs, ParseUnary());

  while (!AtEof()) {
    // Logical implication `a -> b` and equivalence `a <-> b` (precedence 0, right-associative).
    if (min_prec <= 0 && ((Check(TokenKind::kArrow) && !Peek(1).Is(TokenKind::kLBrace)) ||
                          Check(TokenKind::kEquiv))) {
      const Token op_tok = Advance();
      const BinaryOp bop = op_tok.Is(TokenKind::kArrow) ? BinaryOp::kImplies : BinaryOp::kIff;
      SV_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExprPrec(0));
      lhs = MakeExpr(BinaryExpr{.op = bop, .lhs = std::move(lhs), .rhs = std::move(rhs)}, start);
      continue;
    }

    // Ternary `cond ? then : else` (precedence 1, right-associative).
    if (min_prec <= 1 && Match(TokenKind::kQuestion)) {
      SV_ASSIGN_OR_RETURN(ExprPtr then_e, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' in ternary expression"));
      SV_ASSIGN_OR_RETURN(ExprPtr else_e, ParseExprPrec(1));
      lhs = MakeExpr(TernaryExpr{.cond = std::move(lhs),
                                 .then_expr = std::move(then_e),
                                 .else_expr = std::move(else_e)},
                     start);
      continue;
    }

    // `expr matches tagged Member [.var | .* | pat]` (IEEE 1800-2023 §12.6, precedence 6).
    if (min_prec <= 6 && Check(TokenKind::kKwMatches) && Peek(1).Is(TokenKind::kKwTagged)) {
      Advance();
      SV_ASSIGN_OR_RETURN(lhs, ParseMatchesExpr(std::move(lhs), start));
      continue;
    }

    // `expr inside { a, [lo:hi], [v +:- tol], [v +:% pct], b }` (precedence 8).
    if (min_prec <= 8 && Match(TokenKind::kKwInside)) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' after 'inside'"));
      InsideExpr ie;
      ie.value = std::move(lhs);
      while (!AtEof() && !Check(TokenKind::kRBrace)) {
        if (Match(TokenKind::kLBracket)) {
          SV_ASSIGN_OR_RETURN(ExprPtr lo, ParseExpr());
          bool tol_pm = false;
          bool tol_pct = false;
          if (Match(TokenKind::kPlusColonMinus)) {
            tol_pm = true;
          } else if (Match(TokenKind::kPlusColonPct)) {
            tol_pct = true;
          } else {
            SV_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':'"));
          }
          SV_ASSIGN_OR_RETURN(ExprPtr hi, ParseExpr());
          SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
          ie.ranges.push_back(InsideRange{.low = std::move(lo),
                                          .high = std::move(hi),
                                          .is_tol_plus_minus = tol_pm,
                                          .is_tol_plus_pct = tol_pct});
        } else {
          SV_ASSIGN_OR_RETURN(ExprPtr v, ParseExpr());
          ie.ranges.push_back(InsideRange{.low = std::move(v), .high = nullptr});
        }
        if (!Match(TokenKind::kComma)) {
          break;
        }
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
      lhs = MakeExpr(std::move(ie), start);
      continue;
    }

    const auto info = LookupInfix(Peek().kind);
    if (!info.has_value() || info->prec < min_prec) {
      break;
    }
    Advance();
    SV_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExprPrec(info->prec + 1));
    lhs = MakeExpr(BinaryExpr{.op = info->op, .lhs = std::move(lhs), .rhs = std::move(rhs)}, start);
  }
  return lhs;
}

Result<ExprPtr> Parser::ParseUnary() {
  const SpanAnchor start = MarkSpan();
  std::optional<UnaryOp> uop;
  switch (Peek().kind) {
    case TokenKind::kPlus:
      uop = UnaryOp::kPlus;
      break;
    case TokenKind::kMinus:
      uop = UnaryOp::kMinus;
      break;
    case TokenKind::kTilde:
      uop = UnaryOp::kBitNot;
      break;
    case TokenKind::kBang:
      uop = UnaryOp::kLogNot;
      break;
    case TokenKind::kAmp:
      uop = UnaryOp::kRedAnd;
      break;
    case TokenKind::kTildeAmp:
      uop = UnaryOp::kRedNand;
      break;
    case TokenKind::kPipe:
      uop = UnaryOp::kRedOr;
      break;
    case TokenKind::kTildePipe:
      uop = UnaryOp::kRedNor;
      break;
    case TokenKind::kCaret:
      uop = UnaryOp::kRedXor;
      break;
    case TokenKind::kTildeCaret:
      uop = UnaryOp::kRedXnor;
      break;
    case TokenKind::kPlusPlus:
      uop = UnaryOp::kPreInc;
      break;
    case TokenKind::kMinusMinus:
      uop = UnaryOp::kPreDec;
      break;
    default:
      break;
  }
  if (uop.has_value()) {
    Advance();
    SV_ASSIGN_OR_RETURN(ExprPtr operand, ParseUnary());
    return MakeExpr(UnaryExpr{.op = *uop, .operand = std::move(operand)}, start);
  }
  return ParsePrimaryAndPostfix();
}

Result<ExprPtr> Parser::ParsePrimaryAndPostfix() {
  const SpanAnchor start = MarkSpan();
  SV_ASSIGN_OR_RETURN(ExprPtr expr, ParsePrimary());

  while (!AtEof()) {
    const SourceLoc err_loc = Peek().loc;
    // Member access `.field` (including `super.new(...)`, `.unique`, `.and`/`.or`/`.xor`,
    // `obj.randomize with { ... }`, and `arr.find with (expr)`).
    if (Match(TokenKind::kDot)) {
      SV_ASSIGN_OR_RETURN(std::string mem, ExpectMemberName());
      expr = MakeExpr(MemberExpr{.base = std::move(expr), .member = std::move(mem)}, start);
      if (const auto* m = std::get_if<MemberExpr>(&expr->node);
          m != nullptr && m->member == "randomize" && Check(TokenKind::kKwWith)) {
        if (!features_.enable_crv) {
          return std::unexpected(Error::Make(
              ErrorCode::kUnsupportedConstruct,
              "'randomize with' requires CRV support (disabled in --sim-only mode or built with "
              "SVPP_ENABLE_CRAVE=OFF)",
              err_loc));
        }
        Advance();  // 'with'
        if (Check(TokenKind::kLParen)) {
          SV_RETURN_IF_ERROR(SkipBalancedParens());
        }
        CallExpr call;
        call.callee = std::move(expr);
        call.has_with_clause = true;
        SV_RETURN_IF_ERROR(ParseConstraintBlockItems(call.with_constraints.MutableVec()));
        expr = MakeExpr(std::move(call), start);
      } else if (Check(TokenKind::kKwWith) && Peek(1).Is(TokenKind::kLParen)) {
        Advance();  // 'with'
        CallExpr call;
        call.callee = std::move(expr);
        SV_RETURN_IF_ERROR(ParseArrayWithClause(call));
        expr = MakeExpr(std::move(call), start);
      }
      continue;
    }
    // Index / slice `[i]`, `[hi:lo]`, `[base+:w]`, `[base-:w]`
    // (leave `[*`, `[->`, `[=` for transition-bin repetition operators).
    if (Check(TokenKind::kLBracket) && !Peek(1).Is(TokenKind::kStar) &&
        !Peek(1).Is(TokenKind::kArrow) && !Peek(1).Is(TokenKind::kAssign)) {
      Advance();
      SV_ASSIGN_OR_RETURN(ExprPtr first, ParseExpr());
      if (Match(TokenKind::kColon)) {
        SV_ASSIGN_OR_RETURN(ExprPtr second, ParseExpr());
        SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
        expr = MakeExpr(SliceExpr{.base = std::move(expr),
                                  .kind = SliceKind::kConstRange,
                                  .lhs = std::move(first),
                                  .rhs = std::move(second)},
                        start);
      } else if (Match(TokenKind::kPlusColon) || Match(TokenKind::kMinusColon)) {
        const SliceKind sk = (tokens_[pos_ - 1].Is(TokenKind::kPlusColon))
                                 ? SliceKind::kIndexedPlus
                                 : SliceKind::kIndexedMinus;
        SV_ASSIGN_OR_RETURN(ExprPtr width, ParseExpr());
        SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
        expr = MakeExpr(SliceExpr{.base = std::move(expr),
                                  .kind = sk,
                                  .lhs = std::move(first),
                                  .rhs = std::move(width)},
                        start);
      } else {
        SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
        expr = MakeExpr(IndexExpr{.base = std::move(expr), .index = std::move(first)}, start);
      }
      continue;
    }
    // Function / method / system call `(args...)` (+ optional `with { ... }` or `with (expr)`)
    if (Match(TokenKind::kLParen)) {
      CallExpr call;
      call.callee = std::move(expr);
      const bool is_sampled_sys = [&]() {
        if (const auto* id = std::get_if<IdentExpr>(&call.callee->node); id != nullptr) {
          return id->name == "$past" || id->name == "$rose" || id->name == "$fell" ||
                 id->name == "$stable" || id->name == "$changed";
        }
        return false;
      }();
      if (is_sampled_sys) {
        if (!Check(TokenKind::kRParen)) {
          do {
            if (Match(TokenKind::kAt)) {
              SV_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
              call.clocking_arg = std::make_unique<EventControl>(std::move(ev));
            } else if (Check(TokenKind::kComma) || Check(TokenKind::kRParen)) {
              call.args.push_back(nullptr);
            } else {
              SV_ASSIGN_OR_RETURN(ExprPtr arg, ParseExpr());
              call.args.push_back(std::move(arg));
            }
          } while (Match(TokenKind::kComma));
        }
      } else {
        const bool allow_type_arg = [&]() {
          if (const auto* id = std::get_if<IdentExpr>(&call.callee->node); id != nullptr) {
            return id->name == "$bits" || id->name == "$typename" || id->name == "$dimensions" ||
                   id->name == "$unpacked_dimensions" || id->name == "$left" ||
                   id->name == "$right" || id->name == "$low" || id->name == "$high" ||
                   id->name == "$increment" || id->name == "$size";
          }
          return false;
        }();
        SV_RETURN_IF_ERROR(ParseCallArgList(call.args, call.arg_names, allow_type_arg));
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      const bool is_randomize_call = [&]() {
        if (const auto* mem = std::get_if<MemberExpr>(&call.callee->node); mem != nullptr) {
          return mem->member == "randomize";
        }
        if (const auto* id = std::get_if<IdentExpr>(&call.callee->node); id != nullptr) {
          return id->name == "randomize";
        }
        return false;
      }();
      if (is_randomize_call && !features_.enable_crv) {
        return std::unexpected(Error::Make(
            ErrorCode::kUnsupportedConstruct,
            "'randomize()' requires CRV support (disabled in --sim-only mode or built with "
            "SVPP_ENABLE_CRAVE=OFF)",
            err_loc));
      }
      if (is_randomize_call && Match(TokenKind::kKwWith)) {
        if (Check(TokenKind::kLParen)) {
          SV_RETURN_IF_ERROR(SkipBalancedParens());
        }
        call.has_with_clause = true;
        SV_RETURN_IF_ERROR(ParseConstraintBlockItems(call.with_constraints.MutableVec()));
      } else if (!is_randomize_call && Check(TokenKind::kKwWith) &&
                 Peek(1).Is(TokenKind::kLParen)) {
        Advance();  // 'with'
        SV_RETURN_IF_ERROR(ParseArrayWithClause(call));
      }
      expr = MakeExpr(std::move(call), start);
      continue;
    }
    // Width/type cast `expr'(operand)` (e.g. `8'(x)`, `pkt_t'(raw)`, `pkg::t'(raw)`).
    if (Match(TokenKind::kTick)) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' in cast"));
      SV_ASSIGN_OR_RETURN(ExprPtr operand, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      if (auto* id = std::get_if<IdentExpr>(&expr->node); id != nullptr) {
        CastExpr ce;
        ce.target_type = std::move(id->name);
        ce.package_scope = std::move(id->package_scope);
        ce.scope_chain = std::move(id->scope_chain);
        ce.operand = std::move(operand);
        expr = MakeExpr(std::move(ce), start);
      } else {
        expr = MakeExpr(
            CastExpr{
                .target_type = {}, .width_expr = std::move(expr), .operand = std::move(operand)},
            start);
      }
      continue;
    }
    // Typed or sized assignment pattern: `type_t'{...}`, `pkg::type_t'{...}`, `4'{...}` (§10.9).
    if (Match(TokenKind::kTickLBrace)) {
      SV_ASSIGN_OR_RETURN(AssignPatternExpr pat, ParseAssignPatternBody());
      if (auto* id = std::get_if<IdentExpr>(&expr->node); id != nullptr) {
        pat.target_type = std::move(id->name);
        pat.package_scope = std::move(id->package_scope);
        pat.scope_chain = std::move(id->scope_chain);
      } else {
        pat.size_expr = std::move(expr);
      }
      expr = MakeExpr(std::move(pat), start);
      continue;
    }
    // Postfix `++` / `--`
    if (Match(TokenKind::kPlusPlus)) {
      expr = MakeExpr(UnaryExpr{.op = UnaryOp::kPostInc, .operand = std::move(expr)}, start);
      continue;
    }
    if (Match(TokenKind::kMinusMinus)) {
      expr = MakeExpr(UnaryExpr{.op = UnaryOp::kPostDec, .operand = std::move(expr)}, start);
      continue;
    }
    break;
  }
  return expr;
}

Result<ExprPtr> Parser::ParsePrimary() {
  const SpanAnchor start = MarkSpan();
  const Token& t = Peek();

  if (t.Is(TokenKind::kIntLiteral)) {
    std::string raw = Advance().text;
    // Macro-expanded sized literal: `` `WIDTH'h1 `` produces `64` followed by `'h1`.
    if (Check(TokenKind::kIntLiteral) && !Peek().text.empty() && Peek().text[0] == '\'') {
      raw += Advance().text;
    }
    return MakeExpr(IntLiteralExpr{.raw = std::move(raw)}, start);
  }
  if (t.Is(TokenKind::kRealLiteral)) {
    Advance();
    const double v = std::strtod(t.text.c_str(), nullptr);
    return MakeExpr(RealLiteralExpr{.value = v}, start);
  }
  if (t.Is(TokenKind::kTimeLiteral)) {
    Advance();
    return MakeExpr(TimeLiteralExpr{.raw = t.text}, start);
  }
  if (t.Is(TokenKind::kStringLiteral)) {
    if (t.is_triple_quoted) {
      SV_RETURN_IF_ERROR(RequireFeature(LrmFeature::kSv2023TripleQuoteStrings,
                                        "triple-quoted string literal", t.loc));
    }
    Advance();
    return MakeExpr(StringLiteralExpr{.value = t.text}, start);
  }
  if (Match(TokenKind::kDollar)) {
    return MakeExpr(DollarExpr{}, start);
  }
  if (Match(TokenKind::kKwNull)) {
    return MakeExpr(NullExpr{}, start);
  }
  if (Match(TokenKind::kKwThis)) {
    return MakeExpr(ThisExpr{}, start);
  }
  if (Match(TokenKind::kKwSuper)) {
    return MakeExpr(SuperExpr{}, start);
  }
  if (Match(TokenKind::kKwTagged)) {
    return ParseTaggedExpr(start);
  }

  // `new(...)` (including named `new(.field(val))`), `new[size]`, or shallow copy `new orig`
  // (§8.12)
  if (Match(TokenKind::kKwNew)) {
    NewExpr ne;
    if (Match(TokenKind::kLBracket)) {
      SV_ASSIGN_OR_RETURN(ne.array_size, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    }
    if (Match(TokenKind::kLParen)) {
      SV_RETURN_IF_ERROR(ParseCallArgList(ne.args, ne.arg_names, /*allow_type_arg=*/false));
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    } else if (Check(TokenKind::kIdent)) {
      SV_ASSIGN_OR_RETURN(ExprPtr copy_src, ParsePrimaryAndPostfix());
      ne.is_shallow_copy = true;
      ne.args.push_back(std::move(copy_src));
      ne.arg_names.emplace_back();
    }
    return MakeExpr(std::move(ne), start);
  }

  // IEEE 1800-2023 §6.23 `type(expr_or_type)` operator in expressions.
  if (t.Is(TokenKind::kKwType) && Peek(1).Is(TokenKind::kLParen)) {
    return ParseTypeOpExpr(start);
  }

  // Signing / const cast: `signed'(x)`, `unsigned'(x)`, `const'(x)` (IEEE 1800-2023 §6.24.1).
  if ((t.Is(TokenKind::kKwSigned) || t.Is(TokenKind::kKwUnsigned) || t.Is(TokenKind::kKwConst)) &&
      Peek(1).Is(TokenKind::kTick)) {
    std::string tname = Advance().text;
    Advance();  // '\''
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' in type cast"));
    SV_ASSIGN_OR_RETURN(ExprPtr op, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    return MakeExpr(CastExpr{.target_type = CompactString(std::move(tname)),
                             .width_expr = nullptr,
                             .operand = std::move(op)},
                    start);
  }

  // Builtin/multi-token type cast (`int'(x)`, `int unsigned'(x)`, `logic [7:0]'(x)`, `void'(x)`)
  // or typed assignment pattern (`int'{...}`, `logic [7:0]'{...}`, `struct packed {...}'{...}`).
  if (IsBuiltinTypeStart(t.kind) && !IsNetKindToken(t.kind)) {
    SpeculativeCheckpoint cp(*this);
    const std::string first_text = t.text;
    if (auto dt_res = ParseDataType(); dt_res.has_value()) {
      if (Check(TokenKind::kTick) && Peek(1).Is(TokenKind::kLParen)) {
        cp.Commit();
        Advance();  // '\''
        Advance();  // '('
        SV_ASSIGN_OR_RETURN(ExprPtr op, ParseExpr());
        SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
        CastExpr ce;
        if (dt_res->packed_dims.empty() && !dt_res->explicit_unsigned &&
            dt_res->kind != BaseTypeKind::kStructPacked &&
            dt_res->kind != BaseTypeKind::kUnionPacked &&
            dt_res->kind != BaseTypeKind::kUnionTagged && dt_res->kind != BaseTypeKind::kEnum) {
          ce.target_type = first_text;
        }
        ce.target_data_type = std::make_unique<DataType>(std::move(*dt_res));
        ce.operand = std::move(op);
        return MakeExpr(std::move(ce), start);
      }
      if (Match(TokenKind::kTickLBrace)) {
        cp.Commit();
        SV_ASSIGN_OR_RETURN(AssignPatternExpr pat, ParseAssignPatternBody());
        pat.target_data_type = std::make_unique<DataType>(std::move(*dt_res));
        return MakeExpr(std::move(pat), start);
      }
    }
  }

  // System identifier (`$display`, `$clog2`, `$time`, ...)
  if (t.Is(TokenKind::kSystemIdent)) {
    if (t.text == "$inferred_clock" || t.text == "$inferred_disable") {
      SV_RETURN_IF_ERROR(RequireFeature(LrmFeature::kSv2009InferredClockDisable,
                                        "'$inferred_clock'/'$inferred_disable'", t.loc));
    }
    Advance();
    return MakeExpr(IdentExpr{.package_scope = {}, .name = t.text}, start);
  }

  // `local::ident` or `local::this` caller-scope escape inside `randomize() with { ... }`
  // (IEEE 1800-2023 §18.7.1).
  if (t.Is(TokenKind::kKwLocal) && Peek(1).Is(TokenKind::kDoubleColon)) {
    Advance();  // 'local'
    Advance();  // '::'
    std::string target;
    if (Match(TokenKind::kKwThis)) {
      target = "this";
    } else {
      SV_ASSIGN_OR_RETURN(target, ExpectIdent("identifier after 'local::'"));
    }
    IdentExpr id;
    id.package_scope = "local";
    id.name = std::move(target);
    return MakeExpr(std::move(id), start);
  }

  // Simple, package-scoped, or parameterized class-scoped identifier:
  // `foo`, `math_pkg::pkg_parity`, `uvm_config_db#(virtual bus_if)::set`, `my_tx::type_id::create`
  if (t.Is(TokenKind::kIdent)) {
    std::string cur_name = Advance().text;
    auto param_args_followed_by_scope = [&]() -> bool {
      if (!Check(TokenKind::kHash) || !Peek(1).Is(TokenKind::kLParen)) {
        return false;
      }
      size_t look = 2;
      int depth = 1;
      while (pos_ + look < tokens_.size() && depth > 0) {
        if (Peek(look).Is(TokenKind::kLParen)) {
          ++depth;
        } else if (Peek(look).Is(TokenKind::kRParen)) {
          --depth;
        }
        ++look;
      }
      return depth == 0 && Peek(look).Is(TokenKind::kDoubleColon);
    };

    std::vector<ScopeSegment> chain;
    while (true) {
      std::vector<ClassParamArg> seg_args;
      if (param_args_followed_by_scope()) {
        Advance();  // '#'
        SV_RETURN_IF_ERROR(ParseClassParamArgs(seg_args));
      }
      if (!Match(TokenKind::kDoubleColon)) {
        break;
      }
      chain.push_back(ScopeSegment{.name = std::move(cur_name), .param_args = std::move(seg_args)});
      if (Match(TokenKind::kKwNew)) {
        // IEEE 1800-2023 §8.8 typed constructor call: `D::new(args)`, `pkg::D::new(args)`,
        // `D#(8)::new(args)`, or `D::new`.
        NewExpr ne;
        ne.class_scope = chain.back().name;
        ne.scope_chain = std::move(chain);
        if (Match(TokenKind::kLParen)) {
          SV_RETURN_IF_ERROR(ParseCallArgList(ne.args, ne.arg_names, /*allow_type_arg=*/false));
          SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
        }
        return MakeExpr(std::move(ne), start);
      }
      SV_ASSIGN_OR_RETURN(cur_name, ExpectIdent("scoped identifier"));
    }

    IdentExpr id;
    id.name = std::move(cur_name);
    if (chain.size() == 1u && chain[0].param_args.empty()) {
      id.package_scope = chain[0].name;
    }
    id.scope_chain = std::move(chain);
    return MakeExpr(std::move(id), start);
  }

  // Parenthesized expression `(expr)`, assignment-in-expression `(a = b)` / `(a += 1)` (§11.3.6),
  // or min:typ:max `(min : typ : max)` (§11.11).
  if (Match(TokenKind::kLParen)) {
    SV_ASSIGN_OR_RETURN(ExprPtr inner, ParseExpr());
    if (Match(TokenKind::kAssign)) {
      SV_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      return MakeExpr(
          AssignExpr{.compound_op = std::nullopt, .lhs = std::move(inner), .rhs = std::move(rhs)},
          start);
    }
    if (const auto cop = TokenToCompoundOp(Peek().kind); cop.has_value()) {
      Advance();
      SV_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      return MakeExpr(
          AssignExpr{.compound_op = cop, .lhs = std::move(inner), .rhs = std::move(rhs)}, start);
    }
    if (Match(TokenKind::kColon)) {
      SV_ASSIGN_OR_RETURN(ExprPtr typ, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' in min:typ:max expression"));
      SV_ASSIGN_OR_RETURN(ExprPtr max_e, ParseExpr());
      (void)max_e;
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      return typ;
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    return inner;
  }

  // Assignment pattern `'{a, b}`, `'{tag: 4'h5, default: '0}`, `'{int: 0}`, `'{1: 1}`, `'{N{a, b}}`
  if (Match(TokenKind::kTickLBrace)) {
    SV_ASSIGN_OR_RETURN(AssignPatternExpr pat, ParseAssignPatternBody());
    return MakeExpr(std::move(pat), start);
  }

  // Streaming concatenation `{>>[slice]{...}}` / `{<<[slice]{...}}`,
  // normal concatenation `{a, b}`, or replication `{N{a, b}}`
  if (Match(TokenKind::kLBrace)) {
    if (Check(TokenKind::kShr) || Check(TokenKind::kShl)) {
      return ParseStreamExpr(start);
    }
    if (Match(TokenKind::kRBrace)) {
      return MakeExpr(ConcatExpr{}, start);
    }
    SV_ASSIGN_OR_RETURN(ExprPtr first, ParseExpr());
    if (Match(TokenKind::kLBrace)) {
      ReplicateExpr rep;
      rep.count = std::move(first);
      if (!Check(TokenKind::kRBrace)) {
        do {
          SV_ASSIGN_OR_RETURN(ExprPtr elem, ParseExpr());
          rep.elements.push_back(std::move(elem));
        } while (Match(TokenKind::kComma));
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
      return MakeExpr(std::move(rep), start);
    }
    ConcatExpr cat;
    cat.elements.push_back(std::move(first));
    while (Match(TokenKind::kComma)) {
      SV_ASSIGN_OR_RETURN(ExprPtr elem, ParseExpr());
      cat.elements.push_back(std::move(elem));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
    return MakeExpr(std::move(cat), start);
  }

  return std::unexpected(
      Error::Make(ErrorCode::kCompile, sv::Format("expected expression, got '{}'", t.text), t.loc));
}

Result<AssignPatternExpr> Parser::ParseAssignPatternBody() {
  AssignPatternExpr pat;
  if (!Check(TokenKind::kRBrace)) {
    do {
      if (Match(TokenKind::kKwDefault)) {
        SV_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' after 'default'"));
        SV_ASSIGN_OR_RETURN(ExprPtr val, ParseExpr());
        pat.items.push_back(PatternItem{.key = "default", .value = std::move(val)});
      } else if (IsBuiltinTypeStart(Peek().kind) && !IsNetKindToken(Peek().kind) &&
                 !Peek(1).Is(TokenKind::kTick) && !Peek(1).Is(TokenKind::kTickLBrace)) {
        // Type-keyed assignment pattern item (`int: 0`, `logic [3:0]: '1`, §5.10).
        // Speculatively check if `:` follows the data type so `int'(x)` or `logic [7:0]'(x)`
        // falls through to expression parsing.
        SpeculativeCheckpoint cp(*this);
        const std::string tkey = Peek().text;
        if (auto dt_res = ParseDataType(); dt_res.has_value() && Match(TokenKind::kColon)) {
          cp.Commit();
          SV_ASSIGN_OR_RETURN(ExprPtr val, ParseExpr());
          pat.items.push_back(PatternItem{.key = tkey, .value = std::move(val)});
          continue;
        }
        cp.Rollback();
        SV_ASSIGN_OR_RETURN(ExprPtr expr_item, ParseExpr());
        pat.items.push_back(PatternItem{.key = std::nullopt, .value = std::move(expr_item)});
      } else if (Check(TokenKind::kIdent) && Peek(1).Is(TokenKind::kColon)) {
        const SpanAnchor key_start = MarkSpan();
        std::string key = Advance().text;
        Advance();  // ':'
        SV_ASSIGN_OR_RETURN(ExprPtr val, ParseExpr());
        pat.items.push_back(PatternItem{
            .key = key,
            .key_expr = MakeExpr(IdentExpr{.name = key}, key_start),
            .value = std::move(val),
        });
      } else {
        SV_ASSIGN_OR_RETURN(ExprPtr first, ParseExpr());
        if (Match(TokenKind::kColon)) {
          // Expression/index-keyed assignment pattern item (`1: 1`, `pkg::E: x`, `2+1: x`, §5.11).
          SV_ASSIGN_OR_RETURN(ExprPtr val, ParseExpr());
          std::string kstr;
          if (const auto* il = std::get_if<IntLiteralExpr>(&first->node); il != nullptr) {
            kstr = il->raw;
          } else if (const auto* id = std::get_if<IdentExpr>(&first->node); id != nullptr) {
            kstr = id->package_scope.empty() ? id->name : (id->package_scope + "::" + id->name);
          }
          pat.items.push_back(PatternItem{
              .key = std::move(kstr),
              .key_expr = std::move(first),
              .value = std::move(val),
          });
        } else if (Match(TokenKind::kLBrace)) {
          // Replicated assignment pattern `'{N{a, b}}` (§5.10 / §5.11 / §10.9.1).
          ReplicateExpr rep;
          rep.count = std::move(first);
          if (!Check(TokenKind::kRBrace)) {
            do {
              SV_ASSIGN_OR_RETURN(ExprPtr elem, ParseExpr());
              rep.elements.push_back(std::move(elem));
            } while (Match(TokenKind::kComma));
          }
          SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
          const SpanAnchor rep_start = rep.count != nullptr
                                           ? SpanAnchor{.loc = rep.count->span.start,
                                                        .byte_offset = rep.count->span.start_offset}
                                           : MarkSpan();
          pat.items.push_back(PatternItem{
              .key = std::nullopt,
              .is_replication = true,
              .value = MakeExpr(std::move(rep), rep_start),
          });
        } else {
          pat.items.push_back(PatternItem{.key = std::nullopt, .value = std::move(first)});
        }
      }
    } while (Match(TokenKind::kComma));
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
  return pat;
}

}  // namespace sv::syntax::detail
