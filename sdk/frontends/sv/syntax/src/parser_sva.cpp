#include <algorithm>
#include <cstdlib>

#include "parser_internal.hpp"
#include "sv/base/format.hpp"

namespace sv::syntax::detail {

Status Parser::ParseSvaSeqSteps(CompactVector<SvaSeqStep>& out) {
  auto parse_one_step = [&](uint32_t min_d, uint32_t max_d, ExprPtr min_e,
                            ExprPtr max_e) -> Status {
    SV_ASSIGN_OR_RETURN(ExprPtr e, ParseExpr());
    SvaSeqStep step;
    step.min_delay = min_d;
    step.max_delay = max_d;
    step.min_delay_expr = std::move(min_e);
    step.max_delay_expr = std::move(max_e);
    step.expr = std::move(e);
    out.push_back(std::move(step));
    return OkStatus();
  };

  uint32_t init_min = 0;
  uint32_t init_max = 0;
  ExprPtr init_min_e;
  ExprPtr init_max_e;
  if (Match(TokenKind::kDoubleHash)) {
    SV_RETURN_IF_ERROR(ParseSvaDelayRange(init_min, init_max, init_min_e, init_max_e));
  }
  SV_RETURN_IF_ERROR(
      parse_one_step(init_min, init_max, std::move(init_min_e), std::move(init_max_e)));
  while (Match(TokenKind::kDoubleHash)) {
    uint32_t d_min = 0;
    uint32_t d_max = 0;
    ExprPtr min_e;
    ExprPtr max_e;
    SV_RETURN_IF_ERROR(ParseSvaDelayRange(d_min, d_max, min_e, max_e));
    SV_RETURN_IF_ERROR(parse_one_step(d_min, d_max, std::move(min_e), std::move(max_e)));
  }
  return OkStatus();
}

Result<SvaPropertyExpr> Parser::ParseSvaPropertyExpr() {
  SvaPropertyExpr prop;
  if (Match(TokenKind::kAt)) {
    SV_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
    prop.clock_event = std::move(ev);
  }
  if (Check(TokenKind::kKwDisable) && Peek(1).Is(TokenKind::kKwIff)) {
    Advance();  // 'disable'
    Advance();  // 'iff'
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SV_ASSIGN_OR_RETURN(prop.disable_iff, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }

  // Optional parenthesized property body (when wrapping `@(...)` / `disable iff`).
  const bool outer_paren = Check(TokenKind::kLParen) &&
                           (Peek(1).Is(TokenKind::kAt) || Peek(1).Is(TokenKind::kKwDisable));
  if (outer_paren) {
    Advance();  // '('
    if (Match(TokenKind::kAt)) {
      SV_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
      prop.clock_event = std::move(ev);
    }
    if (Check(TokenKind::kKwDisable) && Peek(1).Is(TokenKind::kKwIff)) {
      Advance();
      Advance();
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      SV_ASSIGN_OR_RETURN(prop.disable_iff, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
  }

  SV_ASSIGN_OR_RETURN(prop.root_prop, ParseSvaPropExpr());

  if (outer_paren) {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  return prop;
}

Status Parser::ParseSvaNamedDecl(std::vector<ModuleItem>& items) {
  const Token kw = Advance();  // 'property' | 'sequence'
  SvaNamedDecl decl;
  decl.is_sequence = kw.Is(TokenKind::kKwSequence);
  decl.loc = kw.loc;
  SV_ASSIGN_OR_RETURN(decl.name, ExpectIdent("property/sequence name"));
  if (Match(TokenKind::kLParen)) {
    if (!Check(TokenKind::kRParen)) {
      do {
        // IEEE 1800-2009 §16.7 / §16.12: optional `local [input|inout|output]`, formal type
        // (`untyped`, `sequence`, `property`, `event`, or data type), optional dims, and `=
        // default`.
        if (Match(TokenKind::kKwLocal)) {
          if (IsDirectionToken(Peek().kind)) {
            Advance();
          }
        }
        if (CheckIdentKw("untyped")) {
          Advance();
        } else if (Match(TokenKind::kKwSequence) || Match(TokenKind::kKwProperty) ||
                   Match(TokenKind::kKwEvent)) {
          // Typed SVA sequence/property/event formal argument.
        } else if (IsBuiltinTypeStart(Peek().kind) || IsNamedTypeBeforeIdent()) {
          SV_ASSIGN_OR_RETURN(DataType ignored_dt, ParseDataType());
          (void)ignored_dt;
        }
        SV_ASSIGN_OR_RETURN(std::string arg_name, ExpectIdent("formal arg name"));
        std::vector<RangeDim> ignored_udims;
        SV_RETURN_IF_ERROR(ParseUnpackedDims(ignored_udims));
        if (Match(TokenKind::kAssign)) {
          if (Match(TokenKind::kKwPosedge) || Match(TokenKind::kKwNegedge) ||
              Match(TokenKind::kKwEdge)) {
            // Optional edge specifier in default event expression (e.g. `= posedge clk`).
          }
          SV_ASSIGN_OR_RETURN(ExprPtr ignored_def, ParseExpr());
          (void)ignored_def;
        }
        decl.formal_args.push_back(std::move(arg_name));
      } while (Match(TokenKind::kComma));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  // Optional sequence/property local variable declarations (IEEE 1800 §16.10).
  auto is_sva_local_var_start = [&]() noexcept -> bool {
    const TokenKind k0 = Peek(0).kind;
    if (k0 == TokenKind::kKwStatic || k0 == TokenKind::kKwAutomatic || k0 == TokenKind::kKwConst ||
        IsBuiltinTypeStart(k0)) {
      return !Peek(1).Is(TokenKind::kTick);
    }
    if (!IsNamedTypeBeforeIdent()) {
      return false;
    }
    const std::string_view t0 = Peek(0).text;
    const std::string_view t1 = Peek(1).text;
    if (t0 == "accept_on" || t0 == "reject_on" || t0 == "sync_accept_on" ||
        t0 == "sync_reject_on" || t0 == "s_eventually" || t0 == "eventually" || t0 == "s_always" ||
        t0 == "nexttime" || t0 == "s_nexttime" || t0 == "strong" || t0 == "weak") {
      return false;
    }
    if (t1 == "throughout" || t1 == "within" || t1 == "intersect" || t1 == "until" ||
        t1 == "s_until" || t1 == "until_with" || t1 == "s_until_with" || t1 == "implies") {
      return false;
    }
    return true;
  };
  while (!AtEof() && is_sva_local_var_start()) {
    SV_RETURN_IF_ERROR(ParseLocalVarDeclList(decl.local_vars));
  }

  if (decl.is_sequence) {
    if (Match(TokenKind::kAt)) {
      SV_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
      decl.body.clock_event = std::move(ev);
    }
    SV_ASSIGN_OR_RETURN(decl.body.root_seq, ParseSvaSeqExpr());
  } else {
    SV_ASSIGN_OR_RETURN(decl.body, ParseSvaPropertyExpr());
  }
  (void)Match(TokenKind::kSemicolon);
  if (decl.is_sequence) {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kKwEndsequence, "'endsequence'"));
  } else {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kKwEndproperty, "'endproperty'"));
  }
  if (Match(TokenKind::kColon)) {
    SV_ASSIGN_OR_RETURN(std::string end_lbl, ExpectIdent("end label"));
    (void)end_lbl;
  }
  items.push_back(ModuleItem{.node = std::move(decl), .loc = kw.loc});
  return OkStatus();
}

Status Parser::ParseConcurrentAssertDecl(std::vector<ModuleItem>& items, std::string label) {
  const Token kw = Advance();  // 'assert' | 'assume' | 'cover' | 'restrict'
  ConcurrentAssertDecl ca;
  ca.loc = kw.loc;
  ca.label = std::move(label);
  if (kw.Is(TokenKind::kKwAssume)) {
    ca.kind = ConcurrentAssertDecl::Kind::kAssume;
  } else if (kw.Is(TokenKind::kKwCover)) {
    ca.kind = ConcurrentAssertDecl::Kind::kCover;
  } else if (kw.Is(TokenKind::kIdent) && kw.text == "restrict") {
    ca.kind = ConcurrentAssertDecl::Kind::kRestrict;
  }
  // IEEE 1800-2023 §16.4 module-level deferred immediate assertion:
  // `assert #0 (cond) ...`, `assert final (cond) ...`, `assume final (cond)`, `cover #0 (cond)`.
  if (Check(TokenKind::kHash) || Check(TokenKind::kKwFinal) || Check(TokenKind::kLParen)) {
    ImmediateAssertStmt ia;
    if (kw.Is(TokenKind::kKwAssume)) {
      ia.kind = ImmediateAssertStmt::Kind::kAssume;
    } else if (kw.Is(TokenKind::kKwCover)) {
      ia.kind = ImmediateAssertStmt::Kind::kCover;
    }
    if (Match(TokenKind::kHash)) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kIntLiteral, "'0' after '#'"));
      ia.defer_kind = ImmediateAssertStmt::DeferKind::kObserved;
    } else if (Check(TokenKind::kKwFinal)) {
      SV_RETURN_IF_ERROR(RequireFeature(LrmFeature::kSv2012DeferredFinalAssert,
                                        "deferred 'final' assertion", Peek().loc));
      Advance();
      ia.defer_kind = ImmediateAssertStmt::DeferKind::kFinal;
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SV_ASSIGN_OR_RETURN(ia.cond, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    if (!Check(TokenKind::kSemicolon) && !Check(TokenKind::kKwElse)) {
      SV_ASSIGN_OR_RETURN(ia.pass_stmt, ParseStmt());
    } else if (Match(TokenKind::kSemicolon)) {
      items.push_back(ModuleItem{.node = ProcessDecl{.kind = ProcessKind::kAlwaysComb,
                                                     .body = MakeStmt(std::move(ia), kw),
                                                     .loc = kw.loc},
                                 .loc = kw.loc});
      return OkStatus();
    }
    if (Match(TokenKind::kKwElse)) {
      SV_ASSIGN_OR_RETURN(ia.fail_stmt, ParseStmt());
    }
    items.push_back(ModuleItem{.node = ProcessDecl{.kind = ProcessKind::kAlwaysComb,
                                                   .body = MakeStmt(std::move(ia), kw),
                                                   .loc = kw.loc},
                               .loc = kw.loc});
    return OkStatus();
  }
  if (kw.Is(TokenKind::kKwCover) && Match(TokenKind::kKwSequence)) {
    // IEEE 1800-2023 §16.14.3 `cover sequence ( [clocking_event] [disable iff (...)] seq ) stmt;`
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    if (Match(TokenKind::kAt)) {
      SV_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
      ca.prop.clock_event = std::move(ev);
    }
    if (Check(TokenKind::kKwDisable) && Peek(1).Is(TokenKind::kKwIff)) {
      Advance();
      Advance();
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      SV_ASSIGN_OR_RETURN(ca.prop.disable_iff, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    SV_ASSIGN_OR_RETURN(SvaSeqExprPtr seq, ParseSvaSeqExpr());
    auto root_p = std::make_unique<SvaPropExpr>();
    root_p->kind = SvaPropExpr::Kind::kSequence;
    root_p->seq = std::move(seq);
    root_p->loc = kw.loc;
    ca.prop.root_prop = std::move(root_p);
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  } else {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kKwProperty, "'property'"));
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SV_ASSIGN_OR_RETURN(ca.prop, ParseSvaPropertyExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  if (!Check(TokenKind::kSemicolon) && !Check(TokenKind::kKwElse)) {
    SV_ASSIGN_OR_RETURN(ca.pass_stmt, ParseStmt());
  } else if (Match(TokenKind::kSemicolon)) {
    items.push_back(ModuleItem{.node = std::move(ca), .loc = kw.loc});
    return OkStatus();
  }
  if (Match(TokenKind::kKwElse)) {
    SV_ASSIGN_OR_RETURN(ca.fail_stmt, ParseStmt());
  }
  items.push_back(ModuleItem{.node = std::move(ca), .loc = kw.loc});
  return OkStatus();
}

}  // namespace sv::syntax::detail
