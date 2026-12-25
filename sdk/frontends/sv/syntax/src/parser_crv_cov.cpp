/// @file
/// @brief Parser routines for constrained-random (`constraint`, `randomize with`) and functional
/// coverage (`covergroup`).
///
/// Invariant: part of `sv::syntax::detail::Parser`.

#include <algorithm>
#include <cstdlib>

#include "parser_internal.hpp"
#include "sv/base/format.hpp"

namespace sv::syntax::detail {

Result<ConstraintDecl> Parser::ParseConstraintDecl(bool is_static, bool is_extern) {
  const SourceLoc loc = Peek().loc;
  SV_RETURN_IF_ERROR(CheckUnsupportedGuard());
  SV_RETURN_IF_ERROR(Expect(TokenKind::kKwConstraint, "'constraint'"));
  ConstraintDecl constr_decl;
  SV_RETURN_IF_ERROR(ParseOptionalOverrideSpecifiers(constr_decl.override_specs));
  constr_decl.loc = loc;
  constr_decl.is_static = is_static;
  constr_decl.is_extern = is_extern;
  SV_ASSIGN_OR_RETURN(std::string first_name, ExpectIdent("constraint name"));
  if (Match(TokenKind::kDoubleColon)) {
    constr_decl.class_scope = std::move(first_name);
    SV_ASSIGN_OR_RETURN(constr_decl.name, ExpectIdent("constraint name after '::'"));
  } else {
    constr_decl.name = std::move(first_name);
  }
  if (Match(TokenKind::kSemicolon)) {
    constr_decl.is_extern = true;
    return constr_decl;
  }
  SV_RETURN_IF_ERROR(ParseConstraintBlockItems(constr_decl.items));
  return constr_decl;
}

Status Parser::ParseConstraintBlockItems(std::vector<AstConstraintItem>& out) {
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' in constraint block"));
  while (!AtEof() && !Check(TokenKind::kRBrace)) {
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    auto item = ParseConstraintItem();
    if (!item.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(item).error());
      }
      RecordError(item.error());
      Synchronize(SyncScope::kBraceBlock);
      if (Check(TokenKind::kKwEndclass) || Check(TokenKind::kKwEndmodule)) {
        break;
      }
      continue;
    }
    out.push_back(std::move(*item));
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}' in constraint block"));
  return OkStatus();
}

Result<std::pair<std::string, ExprPtr>> Parser::ParseSolveVarRef() {
  const SpanAnchor start = MarkSpan();
  std::string ref;
  ExprPtr expr;
  if ((Check(TokenKind::kKwThis) || Check(TokenKind::kKwSuper)) && Peek(1).Is(TokenKind::kDot)) {
    const Token kw = Advance();
    ref = kw.text;
    if (kw.Is(TokenKind::kKwThis)) {
      expr = MakeExpr(ThisExpr{}, start);
    } else {
      expr = MakeExpr(SuperExpr{}, start);
    }
  } else {
    SV_ASSIGN_OR_RETURN(ref, ExpectIdent("variable name in 'solve ... before'"));
    expr = MakeExpr(IdentExpr{.name = ref}, start);
  }
  while (!AtEof()) {
    if (Match(TokenKind::kDot)) {
      SV_ASSIGN_OR_RETURN(std::string mem, ExpectMemberName());
      ref += '.';
      ref += mem;
      expr = MakeExpr(MemberExpr{.base = std::move(expr), .member = std::move(mem)}, start);
      if (Match(TokenKind::kLParen)) {
        ref += "()";
        SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
        CallExpr call;
        call.callee = std::move(expr);
        expr = MakeExpr(std::move(call), start);
      }
    } else if (Match(TokenKind::kLBracket)) {
      ref += '[';
      do {
        SV_ASSIGN_OR_RETURN(ExprPtr idx, ParseExpr());
        if (Match(TokenKind::kColon)) {
          SV_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
          expr = MakeExpr(SliceExpr{.base = std::move(expr),
                                    .kind = SliceKind::kConstRange,
                                    .lhs = std::move(idx),
                                    .rhs = std::move(rhs)},
                          start);
        } else if (Match(TokenKind::kPlusColon)) {
          SV_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
          expr = MakeExpr(SliceExpr{.base = std::move(expr),
                                    .kind = SliceKind::kIndexedPlus,
                                    .lhs = std::move(idx),
                                    .rhs = std::move(rhs)},
                          start);
        } else if (Match(TokenKind::kMinusColon)) {
          SV_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
          expr = MakeExpr(SliceExpr{.base = std::move(expr),
                                    .kind = SliceKind::kIndexedMinus,
                                    .lhs = std::move(idx),
                                    .rhs = std::move(rhs)},
                          start);
        } else {
          expr = MakeExpr(IndexExpr{.base = std::move(expr), .index = std::move(idx)}, start);
        }
      } while (Match(TokenKind::kComma));
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
      ref += ']';
    } else if (Match(TokenKind::kLParen)) {
      ref += "()";
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      CallExpr call;
      call.callee = std::move(expr);
      expr = MakeExpr(std::move(call), start);
    } else {
      break;
    }
  }
  return std::pair<std::string, ExprPtr>{std::move(ref), std::move(expr)};
}

Result<AstDistConstraint> Parser::ParseDistConstraintBody(ExprPtr target, bool is_soft) {
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' after 'dist'"));
  AstDistConstraint dc;
  dc.target = std::move(target);
  dc.is_soft = is_soft;
  while (!AtEof() && !Check(TokenKind::kRBrace)) {
    AstDistItem item;
    if (Check(TokenKind::kKwDefault)) {
      // IEEE 1800-2023 §18.5.4 `default := w` / `default :/ w`.
      SV_RETURN_IF_ERROR(RequireFeature(LrmFeature::kSv2023DistDefault,
                                        "'default' item in 'dist' constraint", Peek().loc));
      Advance();
      item.is_default = true;
    } else if (Match(TokenKind::kLBracket)) {
      SV_ASSIGN_OR_RETURN(item.low, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' in dist range"));
      SV_ASSIGN_OR_RETURN(item.high, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']' in dist range"));
    } else {
      SV_ASSIGN_OR_RETURN(item.low, ParseExpr());
    }
    if (Match(TokenKind::kColonEq)) {
      item.is_per_range = false;
      SV_ASSIGN_OR_RETURN(item.weight, ParseExpr());
    } else if (Match(TokenKind::kColonSlash)) {
      item.is_per_range = true;
      SV_ASSIGN_OR_RETURN(item.weight, ParseExpr());
    } else {
      // Default weight `:= 1` per IEEE 1800 §18.5.4.
      item.is_per_range = false;
      item.weight =
          std::make_unique<Expr>(Expr{.node = IntLiteralExpr{.raw = "1"},
                                      .loc = Peek().loc,
                                      .span = SourceSpan{.start = Peek().loc,
                                                         .end = Peek().loc,
                                                         .start_offset = Peek().byte_offset,
                                                         .end_offset = Peek().byte_offset}});
    }
    dc.items.push_back(std::move(item));
    if (!Match(TokenKind::kComma)) {
      break;
    }
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}' after 'dist' items"));
  return dc;
}

Result<std::optional<AstDistConstraint>> Parser::TryParseParenDist(bool is_soft) {
  if (!Check(TokenKind::kLParen)) {
    return std::optional<AstDistConstraint>{};
  }
  SpeculativeCheckpoint outer_cp(*this);
  Advance();  // '('
  // Handle nested `((x dist { ... }))` first; roll back inner try if it is `((a + b) dist { ...
  // })`.
  if (Check(TokenKind::kLParen)) {
    SpeculativeCheckpoint inner_cp(*this);
    auto nested = TryParseParenDist(is_soft);
    if (!nested.has_value()) {
      inner_cp.Commit();
      outer_cp.Commit();
      return std::unexpected(std::move(nested).error());
    }
    if (nested->has_value() && Match(TokenKind::kRParen)) {
      inner_cp.Commit();
      outer_cp.Commit();
      return nested;
    }
  }
  auto target = ParseExprPrec(1);
  if (target.has_value() && Check(TokenKind::kIdent) && Peek().text == "dist") {
    outer_cp.Commit();
    Advance();  // 'dist'
    SV_ASSIGN_OR_RETURN(AstDistConstraint dc, ParseDistConstraintBody(std::move(*target), is_soft));
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')' after parenthesized 'dist'"));
    return std::optional<AstDistConstraint>{std::move(dc)};
  }
  return std::optional<AstDistConstraint>{};
}

Result<AstConstraintItem> Parser::ParseConstraintItem() {
  const SourceLoc loc = Peek().loc;

  // 1. `solve a, q.size() before c, d;` (IEEE 1800-2023 §18.5.9 / §18.5.10)
  if (Check(TokenKind::kIdent) && Peek().text == "solve") {
    Advance();
    AstSolveOrder so;
    do {
      SV_ASSIGN_OR_RETURN(auto b, ParseSolveVarRef());
      so.before.push_back(std::move(b.first));
      so.before_exprs.push_back(std::move(b.second));
    } while (Match(TokenKind::kComma));
    if (!Check(TokenKind::kIdent) || Peek().text != "before") {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile, "expected 'before' in 'solve ... before' constraint", Peek().loc));
    }
    Advance();  // 'before'
    do {
      SV_ASSIGN_OR_RETURN(auto a, ParseSolveVarRef());
      so.after.push_back(std::move(a.first));
      so.after_exprs.push_back(std::move(a.second));
    } while (Match(TokenKind::kComma));
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return AstConstraintItem{.node = std::move(so), .loc = loc};
  }

  // 2. `unique { a, b, c };` (IEEE 1800 §18.5.5)
  if (Match(TokenKind::kKwUnique)) {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' after 'unique'"));
    AstUniqueConstraint uq;
    if (!Check(TokenKind::kRBrace)) {
      do {
        SV_ASSIGN_OR_RETURN(ExprPtr t, ParseExpr());
        uq.targets.push_back(std::move(t));
      } while (Match(TokenKind::kComma));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return AstConstraintItem{.node = std::move(uq), .loc = loc};
  }

  // 3. `foreach (arr[i, j]) { ... }` or `foreach (a.b[, j]) item;` (IEEE 1800 §18.5.8.1)
  if (Match(TokenKind::kKwForeach)) {
    AstForeachConstraint fe;
    SV_RETURN_IF_ERROR(ParseForeachHeader(fe.array_expr, fe.iter_vars));
    // Populate legacy `array_name` & `iter_var` for downstream consumers.
    auto format_arr_name = [](const auto& self, const Expr* e) -> std::string {
      if (e == nullptr) {
        return {};
      }
      if (const auto* id = std::get_if<IdentExpr>(&e->node); id != nullptr) {
        return id->package_scope.empty() ? id->name : (id->package_scope + "::" + id->name);
      }
      if (const auto* m = std::get_if<MemberExpr>(&e->node); m != nullptr) {
        const std::string base = self(self, m->base.get());
        return base.empty() ? m->member : (base + "." + m->member);
      }
      if (const auto* ix = std::get_if<IndexExpr>(&e->node); ix != nullptr) {
        return self(self, ix->base.get());
      }
      if (std::holds_alternative<ThisExpr>(e->node)) {
        return "this";
      }
      if (std::holds_alternative<SuperExpr>(e->node)) {
        return "super";
      }
      return {};
    };
    fe.array_name = format_arr_name(format_arr_name, fe.array_expr.get());
    for (const std::string& iv : fe.iter_vars) {
      if (!iv.empty()) {
        fe.iter_var = iv;
        break;
      }
    }
    if (Check(TokenKind::kLBrace)) {
      SV_RETURN_IF_ERROR(ParseConstraintBlockItems(fe.body));
    } else {
      SV_ASSIGN_OR_RETURN(AstConstraintItem single, ParseConstraintItem());
      fe.body.push_back(std::move(single));
    }
    return AstConstraintItem{.node = std::move(fe), .loc = loc};
  }

  // 4. `if (cond) { ... } [else { ... }]` (IEEE 1800 §18.5.6)
  if (Match(TokenKind::kKwIf)) {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'if'"));
    SV_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    AstIfElseConstraint ie;
    ie.cond = std::move(cond);
    if (Check(TokenKind::kLBrace)) {
      SV_RETURN_IF_ERROR(ParseConstraintBlockItems(ie.then_body));
    } else {
      SV_ASSIGN_OR_RETURN(AstConstraintItem single, ParseConstraintItem());
      ie.then_body.push_back(std::move(single));
    }
    if (Match(TokenKind::kKwElse)) {
      if (Check(TokenKind::kLBrace)) {
        SV_RETURN_IF_ERROR(ParseConstraintBlockItems(ie.else_body));
      } else {
        SV_ASSIGN_OR_RETURN(AstConstraintItem single, ParseConstraintItem());
        ie.else_body.push_back(std::move(single));
      }
    }
    return AstConstraintItem{.node = std::move(ie), .loc = loc};
  }

  // 5. `disable soft <ref>;` (IEEE 1800 §18.5.14.2) & optional `soft` prefix (§18.5.14)
  if (Match(TokenKind::kKwDisable)) {
    if (!CheckIdentKw("soft")) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile, "expected 'soft' after 'disable' in constraint", loc));
    }
    Advance();  // 'soft'
    SV_ASSIGN_OR_RETURN(ExprPtr target, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    AstConstraintExpr ds;
    ds.expr = std::move(target);
    ds.is_soft = false;
    ds.is_disable_soft = true;
    return AstConstraintItem{.node = std::move(ds), .loc = loc};
  }
  // 5b. Optional `soft` prefix (IEEE 1800 §18.5.14)
  bool is_soft = false;
  if (Check(TokenKind::kIdent) && Peek().text == "soft" && !Peek(1).Is(TokenKind::kSemicolon) &&
      !Peek(1).Is(TokenKind::kAssign)) {
    Advance();
    is_soft = true;
  }

  // 5c. Parenthesized weighted distribution `(x dist { ... });` (IEEE 1800 §18.5.4)
  if (Check(TokenKind::kLParen)) {
    SV_ASSIGN_OR_RETURN(std::optional<AstDistConstraint> paren_dist, TryParseParenDist(is_soft));
    if (paren_dist.has_value()) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      return AstConstraintItem{.node = std::move(*paren_dist), .loc = loc};
    }
  }

  // Parse left-hand expression without consuming `->` so `cond -> { ... }` works cleanly.
  const SpanAnchor lhs_start = MarkSpan();
  SV_ASSIGN_OR_RETURN(ExprPtr lhs, ParseExprPrec(1));

  // 6. Implication `cond -> { ... }` or `cond -> item;`
  if (Match(TokenKind::kArrow)) {
    AstImplicationConstraint imp;
    imp.cond = std::move(lhs);
    if (Check(TokenKind::kLBrace)) {
      SV_RETURN_IF_ERROR(ParseConstraintBlockItems(imp.body));
    } else {
      SV_ASSIGN_OR_RETURN(AstConstraintItem single, ParseConstraintItem());
      imp.body.push_back(std::move(single));
    }
    return AstConstraintItem{.node = std::move(imp), .loc = loc};
  }

  // 7. Biconditional `a <-> b;`
  if (Match(TokenKind::kEquiv)) {
    SV_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
    lhs = MakeExpr(BinaryExpr{.op = BinaryOp::kIff, .lhs = std::move(lhs), .rhs = std::move(rhs)},
                   lhs_start);
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return AstConstraintItem{
        .node = AstConstraintExpr{.expr = std::move(lhs), .is_soft = is_soft},
        .loc = loc,
    };
  }

  // 8. Weighted distribution `x dist { v := w, [lo:hi] :/ w };` (IEEE 1800 §18.5.4)
  if (Check(TokenKind::kIdent) && Peek().text == "dist") {
    Advance();  // 'dist'
    SV_ASSIGN_OR_RETURN(AstDistConstraint dc, ParseDistConstraintBody(std::move(lhs), is_soft));
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return AstConstraintItem{.node = std::move(dc), .loc = loc};
  }

  // 9. Standard constraint expression `expr;`
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';' in constraint block"));
  return AstConstraintItem{
      .node = AstConstraintExpr{.expr = std::move(lhs), .is_soft = is_soft},
      .loc = loc,
  };
}

Result<CovergroupDecl> Parser::ParseCovergroupDecl() {
  const SourceLoc loc = Peek().loc;
  SV_RETURN_IF_ERROR(CheckUnsupportedGuard());
  SV_RETURN_IF_ERROR(Expect(TokenKind::kKwCovergroup, "'covergroup'"));
  CovergroupDecl cg;
  cg.loc = loc;
  if (Check(TokenKind::kKwExtends)) {
    SV_RETURN_IF_ERROR(
        RequireFeature(LrmFeature::kSv2023CovergroupExtends, "'covergroup extends'", Peek().loc));
    Advance();
    cg.is_extends = true;
  }
  SV_ASSIGN_OR_RETURN(cg.name, ExpectIdent("covergroup name"));

  if (Match(TokenKind::kLParen)) {
    if (!Check(TokenKind::kRParen)) {
      SV_RETURN_IF_ERROR(ParseSubprogramArgs(cg.args));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }

  if (Match(TokenKind::kAt)) {
    SV_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
    cg.event = std::move(ev);
  } else if (Match(TokenKind::kKwWith)) {
    // `with function sample(int x, ...)` (IEEE 1800 §19.8.1)
    SV_RETURN_IF_ERROR(Expect(TokenKind::kKwFunction, "'function' after 'with'"));
    SV_ASSIGN_OR_RETURN(std::string fname, ExpectIdent("'sample'"));
    (void)fname;
    if (Match(TokenKind::kLParen)) {
      if (!Check(TokenKind::kRParen)) {
        SV_RETURN_IF_ERROR(ParseSubprogramArgs(cg.sample_args));
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  uint32_t anon_cp = 0;
  uint32_t anon_cx = 0;
  while (!AtEof() && !Check(TokenKind::kKwEndgroup)) {
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    // `option.<name> = <expr>;` or `type_option.<name> = <expr>;`
    if (Check(TokenKind::kIdent) && (Peek().text == "option" || Peek().text == "type_option") &&
        Peek(1).Is(TokenKind::kDot)) {
      SV_ASSIGN_OR_RETURN(AstCovOptionAssign opt, ParseCovOptionAssign());
      cg.options.push_back(std::move(opt));
      continue;
    }
    // IEEE 1800-2023 §19.3 `typedef` and `function` declarations inside `covergroup`.
    if (Check(TokenKind::kKwTypedef)) {
      SV_ASSIGN_OR_RETURN(TypedefDecl td, ParseSingleTypedef());
      cg.typedefs.push_back(std::move(td));
      continue;
    }
    if (Check(TokenKind::kKwFunction)) {
      SV_ASSIGN_OR_RETURN(SubprogramDecl fn, ParseSubprogramDecl(false, false, false));
      cg.functions.push_back(std::move(fn));
      continue;
    }
    // Optional `label :` prefix before `coverpoint` or `cross`
    std::string label;
    if (Check(TokenKind::kIdent) && Peek(1).Is(TokenKind::kColon)) {
      label = Advance().text;
      Advance();  // ':'
    }
    if (Check(TokenKind::kKwCoverpoint)) {
      SV_ASSIGN_OR_RETURN(AstCoverpointDecl cp, ParseCoverpointDecl(std::move(label), anon_cp));
      cg.coverpoints.push_back(std::move(cp));
    } else if (Check(TokenKind::kKwCross)) {
      SV_ASSIGN_OR_RETURN(AstCrossDecl cx, ParseCrossDecl(std::move(label), anon_cx));
      cg.crosses.push_back(std::move(cx));
    } else {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile,
          sv::Format("unexpected token '{}' inside covergroup '{}'", Peek().text, cg.name),
          Peek().loc));
    }
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kKwEndgroup, "'endgroup'"));
  ConsumeOptionalEndLabel();
  return cg;
}

Result<AstCovOptionAssign> Parser::ParseCovOptionAssign() {
  AstCovOptionAssign opt;
  opt.loc = Peek().loc;
  opt.is_type_option = (Advance().text == "type_option");
  SV_RETURN_IF_ERROR(Expect(TokenKind::kDot, "'.'"));
  SV_ASSIGN_OR_RETURN(opt.name, ExpectIdent("coverage option name"));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'='"));
  SV_ASSIGN_OR_RETURN(opt.value, ParseExpr());
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return opt;
}

Status Parser::ParseBinRangeList(std::vector<AstBinRange>& out) {
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' in bin range list"));
  while (!AtEof() && !Check(TokenKind::kRBrace)) {
    if (Match(TokenKind::kLBracket)) {
      AstBinRange r;
      r.is_range = true;
      if (Match(TokenKind::kDollar)) {
        r.is_open_low = true;
      } else {
        SV_ASSIGN_OR_RETURN(r.low, ParseExpr());
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' in bin range"));
      if (Match(TokenKind::kDollar)) {
        r.is_open_high = true;
      } else {
        SV_ASSIGN_OR_RETURN(r.high, ParseExpr());
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']' in bin range"));
      out.push_back(std::move(r));
    } else {
      AstBinRange r;
      r.is_range = false;
      SV_ASSIGN_OR_RETURN(r.low, ParseExpr());
      out.push_back(std::move(r));
    }
    if (!Match(TokenKind::kComma)) {
      break;
    }
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}' in bin range list"));
  return OkStatus();
}

Result<AstTransStep> Parser::ParseTransStep() {
  AstTransStep step;
  do {
    if (Check(TokenKind::kLBrace)) {
      SV_RETURN_IF_ERROR(ParseBinRangeList(step.values));
    } else if (Match(TokenKind::kLBracket)) {
      AstBinRange r;
      r.is_range = true;
      if (Match(TokenKind::kDollar)) {
        r.is_open_low = true;
      } else {
        SV_ASSIGN_OR_RETURN(r.low, ParseExpr());
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':'"));
      if (Match(TokenKind::kDollar)) {
        r.is_open_high = true;
      } else {
        SV_ASSIGN_OR_RETURN(r.high, ParseExpr());
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
      step.values.push_back(std::move(r));
    } else {
      AstBinRange r;
      r.is_range = false;
      SV_ASSIGN_OR_RETURN(r.low, ParseExpr());
      step.values.push_back(std::move(r));
    }
  } while (Match(TokenKind::kComma));
  // Optional repetition `[* m[:n]]`, `[-> m[:n]]`, `[= m[:n]]`
  if (Match(TokenKind::kLBracket)) {
    if (Match(TokenKind::kStar)) {
      step.repeat_kind = 1;
    } else if (Match(TokenKind::kArrow)) {
      step.repeat_kind = 2;
    } else if (Match(TokenKind::kAssign)) {
      step.repeat_kind = 3;
    } else {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile, "expected '*', '->', or '=' in transition repeat", Peek().loc));
    }
    SV_ASSIGN_OR_RETURN(step.min_rep, ParseExpr());
    if (Match(TokenKind::kColon)) {
      SV_ASSIGN_OR_RETURN(step.max_rep, ParseExpr());
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
  }
  return step;
}

Result<AstBinDecl> Parser::ParseBinDecl() {
  AstBinDecl bd;
  bd.loc = Peek().loc;
  if (Check(TokenKind::kIdent) && Peek().text == "wildcard") {
    Advance();
    bd.is_wildcard = true;
  }
  const std::string kw = Advance().text;  // "bins" | "ignore_bins" | "illegal_bins"
  bool is_ignore = (kw == "ignore_bins");
  bool is_illegal = (kw == "illegal_bins");
  bool is_array = false;
  bool is_fixed_array = false;

  SV_ASSIGN_OR_RETURN(bd.name, ExpectIdent("bin name"));
  if (Match(TokenKind::kLBracket)) {
    if (Match(TokenKind::kRBracket)) {
      is_array = true;
    } else {
      is_fixed_array = true;
      SV_ASSIGN_OR_RETURN(bd.fixed_count, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    }
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'=' in bin declaration"));

  if (Match(TokenKind::kKwDefault)) {
    if (Check(TokenKind::kKwSequence)) {
      Advance();
      bd.kind = 10;  // BinKind::kDefaultSequence
    } else {
      bd.kind = 3;  // BinKind::kDefault
    }
    if (Match(TokenKind::kKwIff)) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'iff'"));
      SV_ASSIGN_OR_RETURN(bd.iff_expr, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return bd;
  }

  if (Check(TokenKind::kLParen)) {
    // Transition bin list: `(a => b => c), (d => e) [iff (expr)];`
    do {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' in transition bin"));
      std::vector<AstTransStep> seq;
      do {
        SV_ASSIGN_OR_RETURN(AstTransStep step, ParseTransStep());
        seq.push_back(std::move(step));
      } while (Match(TokenKind::kEqArrow));
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')' in transition bin"));
      bd.transitions.push_back(std::move(seq));
    } while (Match(TokenKind::kComma));
    if (Match(TokenKind::kKwIff)) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'iff'"));
      SV_ASSIGN_OR_RETURN(bd.iff_expr, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    if (is_ignore) {
      bd.kind = 8;  // kIgnoreTransition
    } else if (is_illegal) {
      bd.kind = 9;  // kIllegalTransition
    } else if (is_array || is_fixed_array) {
      bd.kind = 7;  // kTransitionArray
    } else {
      bd.kind = 6;  // kTransition
    }
    return bd;
  }

  if (Check(TokenKind::kLBrace)) {
    SV_RETURN_IF_ERROR(ParseBinRangeList(bd.ranges));
  } else {
    // IEEE 1800-2023 §19.5.1.2 `set_covergroup_expression`: `bins b[] = my_queue;`.
    SV_ASSIGN_OR_RETURN(bd.set_expr, ParseExpr());
  }
  // Optional `with (item ...)` bin filter (IEEE 1800-2023 §19.5.1.1) and/or `iff (expr)`.
  while (Check(TokenKind::kKwWith) || Check(TokenKind::kKwIff)) {
    if (Match(TokenKind::kKwWith)) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'with'"));
      SV_ASSIGN_OR_RETURN(bd.with_expr, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    } else if (Match(TokenKind::kKwIff)) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'iff'"));
      SV_ASSIGN_OR_RETURN(bd.iff_expr, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  if (is_ignore) {
    bd.kind = 4;  // kIgnore
  } else if (is_illegal) {
    bd.kind = 5;  // kIllegal
  } else if (is_array) {
    bd.kind = 1;  // kArray
  } else if (is_fixed_array) {
    bd.kind = 2;  // kFixedArray
  } else {
    bd.kind = 0;  // kExplicit
  }
  return bd;
}

Result<AstCoverpointDecl> Parser::ParseCoverpointDecl(std::string label, uint32_t& anon_counter) {
  AstCoverpointDecl cp;
  cp.loc = Peek().loc;
  SV_RETURN_IF_ERROR(Expect(TokenKind::kKwCoverpoint, "'coverpoint'"));
  SV_ASSIGN_OR_RETURN(cp.expr, ParseExpr());
  if (label.empty()) {
    if (const auto* id = std::get_if<IdentExpr>(&cp.expr->node); id != nullptr) {
      cp.name = id->name;
    } else if (const auto* mem = std::get_if<MemberExpr>(&cp.expr->node); mem != nullptr) {
      cp.name = mem->member;
    } else {
      cp.name = sv::Format("cp_{}", anon_counter++);
    }
  } else {
    cp.name = std::move(label);
  }
  if (Match(TokenKind::kKwIff)) {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'iff'"));
    SV_ASSIGN_OR_RETURN(cp.iff_expr, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  if (Match(TokenKind::kSemicolon)) {
    return cp;
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' or ';' after coverpoint"));
  while (!AtEof() && !Check(TokenKind::kRBrace)) {
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    if (Check(TokenKind::kIdent) && (Peek().text == "option" || Peek().text == "type_option") &&
        Peek(1).Is(TokenKind::kDot)) {
      SV_ASSIGN_OR_RETURN(AstCovOptionAssign opt, ParseCovOptionAssign());
      cp.options.push_back(std::move(opt));
    } else if (Check(TokenKind::kIdent) &&
               (Peek().text == "bins" || Peek().text == "ignore_bins" ||
                Peek().text == "illegal_bins" ||
                (Peek().text == "wildcard" && Peek(1).Is(TokenKind::kIdent) &&
                 (Peek(1).text == "bins" || Peek(1).text == "ignore_bins" ||
                  Peek(1).text == "illegal_bins")))) {
      SV_ASSIGN_OR_RETURN(AstBinDecl bd, ParseBinDecl());
      cp.bins.push_back(std::move(bd));
    } else {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      sv::Format("unexpected token '{}' in coverpoint '{}'", Peek().text, cp.name),
                      Peek().loc));
    }
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
  return cp;
}

Result<AstCrossSelectExprPtr> Parser::ParseCrossSelectOr() {
  SV_ASSIGN_OR_RETURN(AstCrossSelectExprPtr lhs, ParseCrossSelectAnd());
  while (Match(TokenKind::kPipePipe)) {
    SV_ASSIGN_OR_RETURN(AstCrossSelectExprPtr rhs, ParseCrossSelectAnd());
    lhs = std::make_unique<AstCrossSelectExpr>(AstCrossSelectExpr{
        .node = AstCrossBinOp{.is_or = true, .lhs = std::move(lhs), .rhs = std::move(rhs)}});
  }
  return lhs;
}

Result<AstCrossSelectExprPtr> Parser::ParseCrossSelectAnd() {
  SV_ASSIGN_OR_RETURN(AstCrossSelectExprPtr lhs, ParseCrossSelectAtom());
  while (Match(TokenKind::kAmpAmp)) {
    SV_ASSIGN_OR_RETURN(AstCrossSelectExprPtr rhs, ParseCrossSelectAtom());
    lhs = std::make_unique<AstCrossSelectExpr>(AstCrossSelectExpr{
        .node = AstCrossBinOp{.is_or = false, .lhs = std::move(lhs), .rhs = std::move(rhs)}});
  }
  return lhs;
}

Result<AstCrossSelectExprPtr> Parser::ParseCrossSelectAtom() {
  if (Match(TokenKind::kBang)) {
    SV_ASSIGN_OR_RETURN(AstCrossSelectExprPtr op, ParseCrossSelectAtom());
    return std::make_unique<AstCrossSelectExpr>(
        AstCrossSelectExpr{.node = AstCrossNot{.operand = std::move(op)}});
  }
  if (Match(TokenKind::kLParen)) {
    SV_ASSIGN_OR_RETURN(AstCrossSelectExprPtr inner, ParseCrossSelectOr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    if (Match(TokenKind::kKwWith)) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'with'"));
      SV_ASSIGN_OR_RETURN(ExprPtr ignored_w, ParseExpr());
      (void)ignored_w;
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      if (Match(TokenKind::kKwMatches)) {
        if (!Match(TokenKind::kDollar)) {
          SV_ASSIGN_OR_RETURN(ExprPtr ignored_m, ParseExpr());
          (void)ignored_m;
        }
      }
    }
    return inner;
  }
  if (Check(TokenKind::kIdent) && Peek().text == "binsof") {
    Advance();  // 'binsof'
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'binsof'"));
    AstCrossBinsof bs;
    SV_ASSIGN_OR_RETURN(bs.coverpoint, ExpectIdent("coverpoint name in binsof()"));
    if (Match(TokenKind::kDot)) {
      SV_ASSIGN_OR_RETURN(bs.bin_name, ExpectIdent("bin name in binsof()"));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    if (Check(TokenKind::kIdent) && Peek().text == "intersect") {
      Advance();  // 'intersect'
      bs.has_intersect = true;
      SV_RETURN_IF_ERROR(ParseBinRangeList(bs.intersect_ranges));
    }
    if (Match(TokenKind::kKwWith)) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'with'"));
      SV_ASSIGN_OR_RETURN(ExprPtr ignored_w, ParseExpr());
      (void)ignored_w;
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      if (Match(TokenKind::kKwMatches)) {
        if (!Match(TokenKind::kDollar)) {
          SV_ASSIGN_OR_RETURN(ExprPtr ignored_m, ParseExpr());
          (void)ignored_m;
        }
      }
    }
    return std::make_unique<AstCrossSelectExpr>(AstCrossSelectExpr{.node = std::move(bs)});
  }
  return std::unexpected(Error::Make(
      ErrorCode::kCompile,
      sv::Format("expected 'binsof(...)' in cross bin select, got '{}'", Peek().text), Peek().loc));
}

Result<AstCrossDecl> Parser::ParseCrossDecl(std::string label, uint32_t& anon_counter) {
  AstCrossDecl cx;
  cx.loc = Peek().loc;
  SV_RETURN_IF_ERROR(Expect(TokenKind::kKwCross, "'cross'"));
  do {
    SV_ASSIGN_OR_RETURN(std::string cpname, ExpectIdent("coverpoint name in cross"));
    cx.coverpoints.push_back(std::move(cpname));
  } while (Match(TokenKind::kComma));
  cx.name = label.empty() ? sv::Format("cross_{}", anon_counter++) : std::move(label);
  if (Match(TokenKind::kKwIff)) {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'iff'"));
    SV_ASSIGN_OR_RETURN(cx.iff_expr, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  if (Match(TokenKind::kSemicolon)) {
    return cx;
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' or ';' after cross"));
  while (!AtEof() && !Check(TokenKind::kRBrace)) {
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    if (Check(TokenKind::kIdent) && (Peek().text == "option" || Peek().text == "type_option") &&
        Peek(1).Is(TokenKind::kDot)) {
      SV_ASSIGN_OR_RETURN(AstCovOptionAssign opt, ParseCovOptionAssign());
      cx.options.push_back(std::move(opt));
    } else if (Check(TokenKind::kKwFunction)) {
      // IEEE 1800-2023 §19.6.1.2 `function` declaration inside `cross { ... }`.
      SV_ASSIGN_OR_RETURN(SubprogramDecl fn, ParseSubprogramDecl(false, false, false));
      cx.functions.push_back(std::move(fn));
    } else if (Check(TokenKind::kKwTypedef)) {
      SV_ASSIGN_OR_RETURN(TypedefDecl td, ParseSingleTypedef());
      cx.typedefs.push_back(std::move(td));
    } else if (Check(TokenKind::kIdent) && (Peek().text == "bins" || Peek().text == "ignore_bins" ||
                                            Peek().text == "illegal_bins")) {
      AstCrossBinDecl cbd;
      cbd.loc = Peek().loc;
      const std::string kw = Advance().text;
      cbd.kind = (kw == "ignore_bins") ? 4 : ((kw == "illegal_bins") ? 5 : 0);
      SV_ASSIGN_OR_RETURN(cbd.name, ExpectIdent("cross bin name"));
      SV_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'='"));
      // Speculatively parse `binsof(...)` select expression; fall back to general
      // `cross_set_expression` (e.g. function call `my_func(1)`, ternary, queue expr, §19.6.1.2).
      SpeculativeCheckpoint cp(*this);
      if (auto sel = ParseCrossSelectOr();
          sel.has_value() && (Check(TokenKind::kSemicolon) || Check(TokenKind::kKwIff) ||
                              Check(TokenKind::kKwWith) || Check(TokenKind::kKwMatches))) {
        cp.Commit();
        cbd.select = std::move(*sel);
      } else {
        cp.Rollback();
        SV_ASSIGN_OR_RETURN(cbd.select_expr, ParseExpr());
      }
      while (Check(TokenKind::kKwWith) || Check(TokenKind::kKwMatches) ||
             Check(TokenKind::kKwIff)) {
        if (Match(TokenKind::kKwWith)) {
          SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'with'"));
          SV_ASSIGN_OR_RETURN(cbd.with_expr, ParseExpr());
          SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
        } else if (Match(TokenKind::kKwMatches)) {
          if (Match(TokenKind::kDollar)) {
            cbd.matches_expr = MakeExpr(DollarExpr{}, PreviousToken());
          } else {
            SV_ASSIGN_OR_RETURN(cbd.matches_expr, ParseExpr());
          }
        } else if (Match(TokenKind::kKwIff)) {
          SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'iff'"));
          SV_ASSIGN_OR_RETURN(cbd.iff_expr, ParseExpr());
          SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
        }
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      cx.bins.push_back(std::move(cbd));
    } else {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile,
          sv::Format("unexpected token '{}' in cross '{}'", Peek().text, cx.name), Peek().loc));
    }
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
  return cx;
}

}  // namespace sv::syntax::detail
