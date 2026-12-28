/// @file
/// @brief Extended SVA sequence/property expression grammar (delays, repetitions, `throughout`,
/// `within`, `implies`).
///
/// Invariant: part of `sv::syntax::detail::Parser`.

// =============================================================================
// parser_sva_ext.cpp — IEEE 1800-2023 §16 Full SVA & §17 Checker Parser
// =============================================================================
//
// Parses:
//   - Full §16.9 sequence expressions:
//       * Delays: `##N`, `##[m:n]`, `##[m:$]`
//       * Repetitions: `[*m]`, `[*m:n]`, `[*m:$]`, `[*]`, `[+]`,
//                      `[->m]`, `[->m:n]`, `[->m:$]`, `[=m]`, `[=m:n]`, `[=m:$]`
//       * Composition: `throughout`, `within`, `intersect`, `and`, `or`
//       * Local variable match items: `(expr, v = data, w += 1)`
//   - Full §16.12 property expressions:
//       * Implications: `|->`, `|=>` (with arbitrary property consequents)
//       * Abort/disable: `disable iff`, `accept_on`, `reject_on`,
//                        `sync_accept_on`, `sync_reject_on`
//       * Liveness/temporal: `always`, `s_eventually`, `eventually [m:n]`,
//                            `until`, `s_until`, `until_with`, `s_until_with`
//       * Boolean property connectives: `not`, `and`, `or`, `if (...) ... else ...`
//   - §17 `checker name [(formal_args)]; ... endchecker`
// =============================================================================

#include <cstdlib>
#include <optional>

#include "parser_internal.hpp"
#include "sv/base/format.hpp"
#include "sv/base/logic4.hpp"

namespace sv::syntax::detail {

namespace {

bool IsSvaPropOnlyStartKw(const Token& t) noexcept {
  if (t.Is(TokenKind::kKwAlways) || t.Is(TokenKind::kKwNot) || t.Is(TokenKind::kKwIf) ||
      t.Is(TokenKind::kKwDisable)) {
    return true;
  }
  if (!t.Is(TokenKind::kIdent)) {
    return false;
  }
  return t.text == "accept_on" || t.text == "reject_on" || t.text == "sync_accept_on" ||
         t.text == "sync_reject_on" || t.text == "s_eventually" || t.text == "eventually" ||
         t.text == "s_always" || t.text == "nexttime" || t.text == "s_nexttime" ||
         t.text == "strong" || t.text == "weak";
}

bool IsSvaPropStartKw(const Token& t) noexcept {
  return t.Is(TokenKind::kAt) || IsSvaPropOnlyStartKw(t);
}

bool IsSvaUntilKw(const Token& t) noexcept {
  if (!t.Is(TokenKind::kIdent)) {
    return false;
  }
  return t.text == "until" || t.text == "s_until" || t.text == "until_with" ||
         t.text == "s_until_with";
}

SvaPropExpr::Kind SvaUntilOrImpliesKind(std::string_view kw) noexcept {
  if (kw == "s_until") {
    return SvaPropExpr::Kind::kSUntil;
  }
  if (kw == "until_with") {
    return SvaPropExpr::Kind::kUntilWith;
  }
  if (kw == "s_until_with") {
    return SvaPropExpr::Kind::kSUntilWith;
  }
  if (kw == "implies") {
    return SvaPropExpr::Kind::kImplies;
  }
  return SvaPropExpr::Kind::kUntil;
}

bool IsExprContinuationAfterParen(const Token& t, const Token& next) noexcept {
  if (LookupInfix(t.kind).has_value() || t.Is(TokenKind::kQuestion) || t.Is(TokenKind::kDot) ||
      t.Is(TokenKind::kTick) || t.Is(TokenKind::kKwInside) || t.Is(TokenKind::kArrow) ||
      t.Is(TokenKind::kEquiv)) {
    return true;
  }
  if (t.Is(TokenKind::kLBracket) && !next.Is(TokenKind::kStar) && !next.Is(TokenKind::kArrow) &&
      !next.Is(TokenKind::kAssign) && !next.Is(TokenKind::kPlus)) {
    return true;
  }
  return false;
}

std::optional<uint32_t> TryExtractSvaLiteralU32(const Expr* e) noexcept {
  if (e == nullptr) {
    return std::nullopt;
  }
  if (const auto* il = std::get_if<IntLiteralExpr>(&e->node); il != nullptr) {
    if (auto lv = Logic4::ParseSvLiteral(il->raw); lv.has_value()) {
      if (auto u = lv->ToU64(); u.has_value()) {
        return static_cast<uint32_t>(*u);
      }
    }
  }
  return std::nullopt;
}

bool IsBareSequenceProp(const SvaPropExpr& p) noexcept {
  return p.kind == SvaPropExpr::Kind::kSequence && !p.is_strong && !p.has_explicit_strength &&
         p.seq != nullptr;
}

SvaPropExprPtr MakePropAndOrFold(SvaPropExprPtr lhs, SvaPropExprPtr rhs, SvaPropExpr::Kind pkind,
                                 SvaSeqExpr::Kind skind, SourceLoc loc) {
  if (IsBareSequenceProp(*lhs) && IsBareSequenceProp(*rhs)) {
    auto seq = std::make_unique<SvaSeqExpr>();
    seq->kind = skind;
    seq->lhs = std::move(lhs->seq);
    seq->rhs = std::move(rhs->seq);
    seq->loc = loc;
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = SvaPropExpr::Kind::kSequence;
    p->seq = std::move(seq);
    p->loc = loc;
    return p;
  }
  auto p = std::make_unique<SvaPropExpr>();
  p->kind = pkind;
  p->lhs = std::move(lhs);
  p->rhs = std::move(rhs);
  p->loc = loc;
  return p;
}

}  // namespace

bool Parser::CheckIdentKw(std::string_view kw) const noexcept {
  return Check(TokenKind::kIdent) && Peek().text == kw;
}

bool Parser::IsSvaFollowedBy() const noexcept {
  return Check(TokenKind::kHash) &&
         (Peek(1).Is(TokenKind::kMinus) || Peek(1).Is(TokenKind::kAssign)) &&
         Peek(2).Is(TokenKind::kHash);
}

Status Parser::ParseSvaRangeBounds(uint32_t& r_min, uint32_t& r_max, ExprPtr& min_expr,
                                   ExprPtr& max_expr) {
  SV_ASSIGN_OR_RETURN(min_expr, ParseExpr());
  r_min = TryExtractSvaLiteralU32(min_expr.get()).value_or(0u);
  if (Match(TokenKind::kColon)) {
    if (Match(TokenKind::kDollar)) {
      r_max = kSvaUnbounded;
      max_expr = nullptr;
    } else {
      SV_ASSIGN_OR_RETURN(max_expr, ParseExpr());
      r_max = TryExtractSvaLiteralU32(max_expr.get()).value_or(0u);
    }
  } else {
    r_max = r_min;
    max_expr = CloneExprSimple(min_expr.get());
  }
  return OkStatus();
}

Status Parser::ParseSvaDelayRange(uint32_t& d_min, uint32_t& d_max, ExprPtr& min_expr,
                                  ExprPtr& max_expr) {
  if (Match(TokenKind::kLBracket)) {
    if (Match(TokenKind::kStar)) {
      d_min = 0;
      d_max = kSvaUnbounded;
      min_expr = nullptr;
      max_expr = nullptr;
    } else if (Match(TokenKind::kPlus)) {
      d_min = 1;
      d_max = kSvaUnbounded;
      min_expr = nullptr;
      max_expr = nullptr;
    } else {
      SV_RETURN_IF_ERROR(ParseSvaRangeBounds(d_min, d_max, min_expr, max_expr));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    return OkStatus();
  }
  if (Match(TokenKind::kLParen)) {
    SV_RETURN_IF_ERROR(ParseSvaRangeBounds(d_min, d_max, min_expr, max_expr));
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    return OkStatus();
  }
  if (Check(TokenKind::kIntLiteral)) {
    const Token t0 = Advance();
    min_expr = MakeExpr(IntLiteralExpr{.raw = t0.text}, t0);
    max_expr = CloneExprSimple(min_expr.get());
    d_min = TryExtractSvaLiteralU32(min_expr.get()).value_or(0u);
    d_max = d_min;
    return OkStatus();
  }
  // Parameterized bare cycle delay: `##D`, `##pkg::D`, `##pkg::C#(8)::D` (IEEE §16.7).
  if (Check(TokenKind::kIdent)) {
    const SpanAnchor id_start = MarkSpan();
    std::string cur_name = Advance().text;
    std::vector<ScopeSegment> chain;
    while (true) {
      std::vector<ClassParamArg> seg_args;
      if (Check(TokenKind::kHash) && Peek(1).Is(TokenKind::kLParen)) {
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
        if (depth == 0 && Peek(look).Is(TokenKind::kDoubleColon)) {
          Advance();  // '#'
          SV_RETURN_IF_ERROR(ParseClassParamArgs(seg_args));
        }
      }
      if (!Match(TokenKind::kDoubleColon)) {
        break;
      }
      chain.push_back(ScopeSegment{.name = std::move(cur_name), .param_args = std::move(seg_args)});
      SV_ASSIGN_OR_RETURN(cur_name, ExpectIdent("scoped delay parameter"));
    }
    IdentExpr id;
    id.name = std::move(cur_name);
    if (chain.size() == 1u && chain[0].param_args.empty()) {
      id.package_scope = chain[0].name;
    }
    id.scope_chain = std::move(chain);
    min_expr = MakeExpr(std::move(id), id_start);
    max_expr = CloneExprSimple(min_expr.get());
    d_min = 0;
    d_max = 0;
    return OkStatus();
  }
  return std::unexpected(Error::Make(
      ErrorCode::kCompile, sv::Format("expected cycle delay after '##', got '{}'", Peek().text),
      Peek().loc));
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqExpr() {
  return ParseSvaSeqOr();
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqOr() {
  SV_ASSIGN_OR_RETURN(SvaSeqExprPtr lhs, ParseSvaSeqAnd());
  while (Check(TokenKind::kKwOr)) {
    SpeculativeCheckpoint cp(*this);
    const SourceLoc loc = Advance().loc;
    if (IsSvaPropOnlyStartKw(Peek())) {
      break;
    }
    auto rhs = ParseSvaSeqAnd();
    if (!rhs.has_value() || Check(TokenKind::kKwAnd)) {
      break;
    }
    cp.Commit();
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kOr;
    node->lhs = std::move(lhs);
    node->rhs = std::move(*rhs);
    node->loc = loc;
    lhs = std::move(node);
  }
  return lhs;
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqAnd() {
  SV_ASSIGN_OR_RETURN(SvaSeqExprPtr lhs, ParseSvaSeqIntersect());
  while (Check(TokenKind::kKwAnd)) {
    SpeculativeCheckpoint cp(*this);
    const SourceLoc loc = Advance().loc;
    if (IsSvaPropOnlyStartKw(Peek())) {
      break;
    }
    auto rhs = ParseSvaSeqIntersect();
    if (!rhs.has_value()) {
      break;
    }
    cp.Commit();
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kAnd;
    node->lhs = std::move(lhs);
    node->rhs = std::move(*rhs);
    node->loc = loc;
    lhs = std::move(node);
  }
  return lhs;
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqIntersect() {
  SV_ASSIGN_OR_RETURN(SvaSeqExprPtr lhs, ParseSvaSeqWithin());
  while (CheckIdentKw("intersect")) {
    const SourceLoc loc = Advance().loc;
    SV_ASSIGN_OR_RETURN(SvaSeqExprPtr rhs, ParseSvaSeqWithin());
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kIntersect;
    node->lhs = std::move(lhs);
    node->rhs = std::move(rhs);
    node->loc = loc;
    lhs = std::move(node);
  }
  return lhs;
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqWithin() {
  SV_ASSIGN_OR_RETURN(SvaSeqExprPtr lhs, ParseSvaSeqThroughout());
  while (CheckIdentKw("within")) {
    const SourceLoc loc = Advance().loc;
    SV_ASSIGN_OR_RETURN(SvaSeqExprPtr rhs, ParseSvaSeqThroughout());
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kWithin;
    node->lhs = std::move(lhs);
    node->rhs = std::move(rhs);
    node->loc = loc;
    lhs = std::move(node);
  }
  return lhs;
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqThroughout() {
  SV_ASSIGN_OR_RETURN(SvaSeqExprPtr lhs, ParseSvaSeqConcat());
  if (CheckIdentKw("throughout")) {
    const SourceLoc loc = Advance().loc;
    if (lhs->kind != SvaSeqExpr::Kind::kBool || lhs->expr == nullptr) {
      return std::unexpected(Error::Make(ErrorCode::kCompile,
                                         "LHS of 'throughout' must be a boolean expression", loc));
    }
    SV_ASSIGN_OR_RETURN(SvaSeqExprPtr rhs, ParseSvaSeqThroughout());
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kThroughout;
    node->expr = std::move(lhs->expr);
    node->rhs = std::move(rhs);
    node->loc = loc;
    return node;
  }
  return lhs;
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqConcat() {
  SvaSeqExprPtr lhs;
  if (Match(TokenKind::kDoubleHash)) {
    const SourceLoc loc = tokens_[pos_ - 1].loc;
    uint32_t d_min = 0;
    uint32_t d_max = 0;
    ExprPtr min_e;
    ExprPtr max_e;
    SV_RETURN_IF_ERROR(ParseSvaDelayRange(d_min, d_max, min_e, max_e));
    SV_ASSIGN_OR_RETURN(SvaSeqExprPtr rhs, ParseSvaSeqRepeat());
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kConcat;
    node->lhs = nullptr;
    node->rhs = std::move(rhs);
    node->min_val = d_min;
    node->max_val = d_max;
    node->min_expr = std::move(min_e);
    node->max_expr = std::move(max_e);
    node->loc = loc;
    lhs = std::move(node);
  } else {
    SV_ASSIGN_OR_RETURN(lhs, ParseSvaSeqRepeat());
  }

  while (Match(TokenKind::kDoubleHash)) {
    const SourceLoc loc = tokens_[pos_ - 1].loc;
    uint32_t d_min = 0;
    uint32_t d_max = 0;
    ExprPtr min_e;
    ExprPtr max_e;
    SV_RETURN_IF_ERROR(ParseSvaDelayRange(d_min, d_max, min_e, max_e));
    SV_ASSIGN_OR_RETURN(SvaSeqExprPtr rhs, ParseSvaSeqRepeat());
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kConcat;
    node->lhs = std::move(lhs);
    node->rhs = std::move(rhs);
    node->min_val = d_min;
    node->max_val = d_max;
    node->min_expr = std::move(min_e);
    node->max_expr = std::move(max_e);
    node->loc = loc;
    lhs = std::move(node);
  }
  return lhs;
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqRepeat() {
  SV_ASSIGN_OR_RETURN(SvaSeqExprPtr atom, ParseSvaSeqAtom());
  return FinishSvaSeqRepeat(std::move(atom));
}

Result<SvaSeqExprPtr> Parser::FinishSvaSeqRepeat(SvaSeqExprPtr atom) {
  while (Check(TokenKind::kLBracket)) {
    const TokenKind k1 = Peek(1).kind;
    const bool is_plus_rep = (k1 == TokenKind::kPlus && Peek(2).Is(TokenKind::kRBracket));
    if (k1 != TokenKind::kStar && k1 != TokenKind::kArrow && k1 != TokenKind::kAssign &&
        !is_plus_rep) {
      break;
    }
    const SourceLoc loc = Advance().loc;  // '['
    SvaRepeatKind rk = SvaRepeatKind::kConsecutive;
    uint32_t r_min = 0;
    uint32_t r_max = 0;
    ExprPtr min_e;
    ExprPtr max_e;
    if (Match(TokenKind::kStar)) {
      rk = SvaRepeatKind::kConsecutive;
      if (Check(TokenKind::kRBracket)) {
        r_min = 0;
        r_max = kSvaUnbounded;
      } else {
        SV_RETURN_IF_ERROR(ParseSvaRangeBounds(r_min, r_max, min_e, max_e));
      }
    } else if (Match(TokenKind::kPlus)) {
      rk = SvaRepeatKind::kConsecutive;
      r_min = 1;
      r_max = kSvaUnbounded;
    } else if (Match(TokenKind::kArrow)) {
      rk = SvaRepeatKind::kGoto;
      SV_RETURN_IF_ERROR(ParseSvaRangeBounds(r_min, r_max, min_e, max_e));
    } else if (Match(TokenKind::kAssign)) {
      rk = SvaRepeatKind::kNonConsecutive;
      SV_RETURN_IF_ERROR(ParseSvaRangeBounds(r_min, r_max, min_e, max_e));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    auto rep = std::make_unique<SvaSeqExpr>();
    rep->kind = SvaSeqExpr::Kind::kRepeat;
    rep->lhs = std::move(atom);
    rep->repeat_kind = rk;
    rep->min_val = r_min;
    rep->max_val = r_max;
    rep->min_expr = std::move(min_e);
    rep->max_expr = std::move(max_e);
    rep->loc = loc;
    atom = std::move(rep);
  }
  return atom;
}

Result<SvaSeqExprPtr> Parser::FinishSvaSeqFromAtom(SvaSeqExprPtr atom) {
  SV_ASSIGN_OR_RETURN(SvaSeqExprPtr lhs, FinishSvaSeqRepeat(std::move(atom)));
  while (Match(TokenKind::kDoubleHash)) {
    const SourceLoc loc = tokens_[pos_ - 1].loc;
    uint32_t d_min = 0;
    uint32_t d_max = 0;
    ExprPtr min_e;
    ExprPtr max_e;
    SV_RETURN_IF_ERROR(ParseSvaDelayRange(d_min, d_max, min_e, max_e));
    SV_ASSIGN_OR_RETURN(SvaSeqExprPtr rhs, ParseSvaSeqRepeat());
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kConcat;
    node->lhs = std::move(lhs);
    node->rhs = std::move(rhs);
    node->min_val = d_min;
    node->max_val = d_max;
    node->min_expr = std::move(min_e);
    node->max_expr = std::move(max_e);
    node->loc = loc;
    lhs = std::move(node);
  }
  if (CheckIdentKw("throughout")) {
    const SourceLoc loc = Advance().loc;
    if (lhs->kind != SvaSeqExpr::Kind::kBool || lhs->expr == nullptr) {
      return std::unexpected(Error::Make(ErrorCode::kCompile,
                                         "LHS of 'throughout' must be a boolean expression", loc));
    }
    SV_ASSIGN_OR_RETURN(SvaSeqExprPtr rhs, ParseSvaSeqThroughout());
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kThroughout;
    node->expr = std::move(lhs->expr);
    node->rhs = std::move(rhs);
    node->loc = loc;
    lhs = std::move(node);
  }
  while (CheckIdentKw("within")) {
    const SourceLoc loc = Advance().loc;
    SV_ASSIGN_OR_RETURN(SvaSeqExprPtr rhs, ParseSvaSeqThroughout());
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kWithin;
    node->lhs = std::move(lhs);
    node->rhs = std::move(rhs);
    node->loc = loc;
    lhs = std::move(node);
  }
  while (CheckIdentKw("intersect")) {
    const SourceLoc loc = Advance().loc;
    SV_ASSIGN_OR_RETURN(SvaSeqExprPtr rhs, ParseSvaSeqWithin());
    auto node = std::make_unique<SvaSeqExpr>();
    node->kind = SvaSeqExpr::Kind::kIntersect;
    node->lhs = std::move(lhs);
    node->rhs = std::move(rhs);
    node->loc = loc;
    lhs = std::move(node);
  }
  // Stop at `intersect`: property-context callers let `ParseSvaPropAnd()` / `ParseSvaPropOr()`
  // own `and`/`or` at IEEE 1800-2023 Table 16-1 precedence and fold bare sequences back.
  return lhs;
}

Result<SvaSeqExprPtr> Parser::ParseSvaSeqAtom() {
  const SourceLoc loc = Peek().loc;
  // Guard against misparsing contextual-ident SVA property operators (`s_eventually`, `strong`,
  // `weak`, `nexttime`, `s_nexttime`, `eventually`, `s_always`, `accept_on`, etc.) as ordinary
  // identifiers or `CallExpr`s inside sequence expressions.
  if (IsSvaPropOnlyStartKw(Peek())) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        sv::Format("property operator '{}' cannot appear as a sequence expression", Peek().text),
        loc));
  }
  if (Match(TokenKind::kAt)) {
    // IEEE 1800-2023 §16.13 multi-clock sequence expression `@(event) seq`.
    SV_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
    SV_ASSIGN_OR_RETURN(SvaSeqExprPtr inner, ParseSvaSeqAtom());
    auto clk_node = std::make_unique<SvaSeqExpr>();
    clk_node->kind = SvaSeqExpr::Kind::kClocked;
    clk_node->clock_event = std::move(ev);
    clk_node->lhs = std::move(inner);
    clk_node->loc = loc;
    return clk_node;
  }
  if (Check(TokenKind::kLParen)) {
    size_t lp = 1;
    while (pos_ + lp < tokens_.size() && Peek(lp).Is(TokenKind::kLParen)) {
      ++lp;
    }
    if (IsSvaPropOnlyStartKw(Peek(lp))) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      sv::Format("property operator '{}' cannot appear as a sequence expression",
                                 Peek(lp).text),
                      Peek(lp).loc));
    }
    SpeculativeCheckpoint cp(*this);
    Advance();  // '('
    auto inner_res = ParseSvaSeqExpr();
    if (inner_res.has_value()) {
      std::vector<SvaLocalAssignAst> match_items;
      std::vector<ExprPtr> match_calls;
      bool match_err = false;
      bool saw_match_item = false;
      while (Match(TokenKind::kComma)) {
        saw_match_item = true;
        const SourceLoc mloc = Peek().loc;
        // Subroutine call match item: `$display(...)` or `fn(...)` (§16.11).
        if (Check(TokenKind::kSystemIdent) ||
            (Check(TokenKind::kIdent) &&
             (Peek(1).Is(TokenKind::kLParen) || Peek(1).Is(TokenKind::kDot) ||
              Peek(1).Is(TokenKind::kDoubleColon)))) {
          auto call_r = ParseExpr();
          if (!call_r.has_value()) {
            match_err = true;
            break;
          }
          match_calls.push_back(std::move(*call_r));
          continue;
        }
        // Prefix `++v` / `--v` match item.
        if (Check(TokenKind::kPlusPlus) || Check(TokenKind::kMinusMinus)) {
          const bool is_inc = Advance().Is(TokenKind::kPlusPlus);
          if (!Check(TokenKind::kIdent)) {
            match_err = true;
            break;
          }
          SvaLocalAssignAst ma;
          ma.var_name = Advance().text;
          ma.loc = mloc;
          ma.compound_op = is_inc ? BinaryOp::kAdd : BinaryOp::kSub;
          ma.rhs = std::make_unique<Expr>(Expr{.node = IntLiteralExpr{.raw = "1"},
                                               .loc = mloc,
                                               .span = SourceSpan{.start = mloc, .end = mloc}});
          match_items.push_back(std::move(ma));
          continue;
        }
        if (!Check(TokenKind::kIdent)) {
          match_err = true;
          break;
        }
        std::string vname = Advance().text;
        SvaLocalAssignAst ma;
        ma.var_name = std::move(vname);
        ma.loc = mloc;
        if (Match(TokenKind::kAssign)) {
          auto rhs_r = ParseExpr();
          if (!rhs_r.has_value()) {
            match_err = true;
            break;
          }
          ma.rhs = std::move(*rhs_r);
        } else if (const auto cop = TokenToCompoundOp(Peek().kind); cop.has_value()) {
          Advance();
          auto rhs_r = ParseExpr();
          if (!rhs_r.has_value()) {
            match_err = true;
            break;
          }
          ma.compound_op = cop;
          ma.rhs = std::move(*rhs_r);
        } else if (Match(TokenKind::kPlusPlus)) {
          ma.compound_op = BinaryOp::kAdd;
          ma.rhs = std::make_unique<Expr>(Expr{.node = IntLiteralExpr{.raw = "1"},
                                               .loc = mloc,
                                               .span = SourceSpan{.start = mloc, .end = mloc}});
        } else if (Match(TokenKind::kMinusMinus)) {
          ma.compound_op = BinaryOp::kSub;
          ma.rhs = std::make_unique<Expr>(Expr{.node = IntLiteralExpr{.raw = "1"},
                                               .loc = mloc,
                                               .span = SourceSpan{.start = mloc, .end = mloc}});
        } else {
          match_err = true;
          break;
        }
        match_items.push_back(std::move(ma));
      }
      if (!match_err && Match(TokenKind::kRParen)) {
        const bool is_complex_seq = saw_match_item || (*inner_res)->kind != SvaSeqExpr::Kind::kBool;
        if (is_complex_seq || !IsExprContinuationAfterParen(Peek(), Peek(1))) {
          cp.Commit();
          if (!match_items.empty() || !match_calls.empty()) {
            auto mi = std::make_unique<SvaSeqExpr>();
            mi->kind = SvaSeqExpr::Kind::kMatchItem;
            mi->lhs = std::move(*inner_res);
            mi->match_items = std::move(match_items);
            mi->match_calls = std::move(match_calls);
            mi->loc = loc;
            return mi;
          }
          return std::move(*inner_res);
        }
      }
    }
  }

  SV_ASSIGN_OR_RETURN(ExprPtr e, ParseExpr());
  auto node = std::make_unique<SvaSeqExpr>();
  node->kind = SvaSeqExpr::Kind::kBool;
  node->expr = std::move(e);
  node->loc = loc;
  return node;
}

bool Parser::IsSvaLowPrecPrefixStart() const noexcept {
  return Check(TokenKind::kAt) || Check(TokenKind::kKwAlways) || Check(TokenKind::kKwIf) ||
         CheckIdentKw("accept_on") || CheckIdentKw("reject_on") || CheckIdentKw("sync_accept_on") ||
         CheckIdentKw("sync_reject_on") || CheckIdentKw("s_always") ||
         CheckIdentKw("s_eventually") || CheckIdentKw("eventually");
}

Result<SvaPropExprPtr> Parser::ParseSvaLowPrecPrefixProp() {
  const SourceLoc loc = Peek().loc;

  if (Match(TokenKind::kAt)) {
    // IEEE 1800-2023 §16.13 multi-clock property (`@(posedge c1) a |=> @(negedge c2) b`).
    SV_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
    if (Check(TokenKind::kKwDisable) && Peek(1).Is(TokenKind::kKwIff)) {
      Advance();
      Advance();
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      SV_ASSIGN_OR_RETURN(ExprPtr dis, ParseExpr());
      (void)dis;
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    SV_ASSIGN_OR_RETURN(SvaPropExprPtr inner, ParseSvaPropExpr());
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = SvaPropExpr::Kind::kClocked;
    p->clock_event = std::move(ev);
    p->lhs = std::move(inner);
    p->loc = loc;
    return p;
  }

  if (CheckIdentKw("accept_on") || CheckIdentKw("reject_on") || CheckIdentKw("sync_accept_on") ||
      CheckIdentKw("sync_reject_on")) {
    const std::string kw = Advance().text;
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SV_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SV_ASSIGN_OR_RETURN(SvaPropExprPtr sub, ParseSvaPropExpr());
    auto p = std::make_unique<SvaPropExpr>();
    if (kw == "accept_on") {
      p->kind = SvaPropExpr::Kind::kAcceptOn;
    } else if (kw == "reject_on") {
      p->kind = SvaPropExpr::Kind::kRejectOn;
    } else if (kw == "sync_accept_on") {
      p->kind = SvaPropExpr::Kind::kSyncAcceptOn;
    } else {
      p->kind = SvaPropExpr::Kind::kSyncRejectOn;
    }
    p->cond = std::move(cond);
    p->lhs = std::move(sub);
    p->loc = loc;
    return p;
  }

  if (Check(TokenKind::kKwAlways) || CheckIdentKw("s_always")) {
    const bool is_strong = CheckIdentKw("s_always");
    Advance();
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = is_strong ? SvaPropExpr::Kind::kSAlways : SvaPropExpr::Kind::kAlways;
    p->is_strong = is_strong;
    p->loc = loc;
    if (Match(TokenKind::kLBracket)) {
      p->has_range = true;
      SV_RETURN_IF_ERROR(
          ParseSvaRangeBounds(p->range_min, p->range_max, p->range_min_expr, p->range_max_expr));
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    }
    SV_ASSIGN_OR_RETURN(p->lhs, ParseSvaPropExpr());
    return p;
  }

  if (CheckIdentKw("s_eventually") || CheckIdentKw("eventually")) {
    const bool is_strong = (Advance().text == "s_eventually");
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = is_strong ? SvaPropExpr::Kind::kSEventually : SvaPropExpr::Kind::kEventually;
    p->is_strong = is_strong;
    p->loc = loc;
    if (Match(TokenKind::kLBracket)) {
      p->has_range = true;
      SV_RETURN_IF_ERROR(
          ParseSvaRangeBounds(p->range_min, p->range_max, p->range_min_expr, p->range_max_expr));
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    }
    SV_ASSIGN_OR_RETURN(p->lhs, ParseSvaPropExpr());
    return p;
  }

  SV_RETURN_IF_ERROR(Expect(TokenKind::kKwIf, "'if'"));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
  SV_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  SV_ASSIGN_OR_RETURN(SvaPropExprPtr then_p, ParseSvaPropExpr());
  SvaPropExprPtr else_p;
  if (Match(TokenKind::kKwElse)) {
    SV_ASSIGN_OR_RETURN(else_p, ParseSvaPropExpr());
  }
  auto p = std::make_unique<SvaPropExpr>();
  p->kind = SvaPropExpr::Kind::kIfElse;
  p->cond = std::move(cond);
  p->lhs = std::move(then_p);
  p->rhs = std::move(else_p);
  p->loc = loc;
  return p;
}

// IEEE 1800-2023 Table 16-1 property operator precedence (lowest -> highest):
//   1. Prefix low-precedence forms: `@`, `accept_on`/`reject_on`/`sync_*`, `always`/`s_always`,
//      `eventually`/`s_eventually`, `if-else`
//   2. Implication / followed-by (right-assoc): `|->`, `|=>`, `#-#`, `#=#`
//   3. Until / implies (right-assoc): `until`, `s_until`, `until_with`, `s_until_with`, `implies`
//   4. Equivalence (right-assoc): `iff`
//   5. Disjunction (left-assoc): `or`
//   6. Conjunction (left-assoc): `and`
//   7. Prefix high-precedence unary: `not`, `nexttime`, `s_nexttime`
//   8. Primary: `strong(seq)`, `weak(seq)`, `(prop)`, or `sequence_expr`
Result<SvaPropExprPtr> Parser::ParseSvaPropExpr() {
  if (IsSvaLowPrecPrefixStart()) {
    return ParseSvaLowPrecPrefixProp();
  }
  return ParseSvaPropImpl();
}

Result<SvaPropExprPtr> Parser::ParseSvaPropImpl() {
  SV_ASSIGN_OR_RETURN(SvaPropExprPtr lhs, ParseSvaPropUntilImplies());
  if (IsBareSequenceProp(*lhs) &&
      (Check(TokenKind::kPipeArrow) || Check(TokenKind::kPipeEqArrow) || IsSvaFollowedBy())) {
    return FinishSvaPropImpl(std::move(lhs->seq), lhs->loc);
  }
  return lhs;
}

Result<SvaPropExprPtr> Parser::ParseSvaPropUntilImplies() {
  SV_ASSIGN_OR_RETURN(SvaPropExprPtr lhs, ParseSvaPropIff());
  if (IsSvaUntilKw(Peek()) || CheckIdentKw("implies")) {
    const Token op_tok = Advance();
    SV_ASSIGN_OR_RETURN(SvaPropExprPtr rhs, ParseSvaPropUntilImplies());
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = SvaUntilOrImpliesKind(op_tok.text);
    p->lhs = std::move(lhs);
    p->rhs = std::move(rhs);
    p->loc = op_tok.loc;
    return p;
  }
  return lhs;
}

Result<SvaPropExprPtr> Parser::ParseSvaPropIff() {
  SV_ASSIGN_OR_RETURN(SvaPropExprPtr lhs, ParseSvaPropOr());
  if (Match(TokenKind::kKwIff)) {
    const SourceLoc loc = tokens_[pos_ - 1].loc;
    SV_ASSIGN_OR_RETURN(SvaPropExprPtr rhs, ParseSvaPropIff());
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = SvaPropExpr::Kind::kIff;
    p->lhs = std::move(lhs);
    p->rhs = std::move(rhs);
    p->loc = loc;
    return p;
  }
  return lhs;
}

Result<SvaPropExprPtr> Parser::ParseSvaPropOr() {
  SV_ASSIGN_OR_RETURN(SvaPropExprPtr lhs, ParseSvaPropAnd());
  while (Match(TokenKind::kKwOr)) {
    const SourceLoc loc = tokens_[pos_ - 1].loc;
    SV_ASSIGN_OR_RETURN(SvaPropExprPtr rhs, ParseSvaPropAnd());
    lhs = MakePropAndOrFold(std::move(lhs), std::move(rhs), SvaPropExpr::Kind::kOr,
                            SvaSeqExpr::Kind::kOr, loc);
  }
  return lhs;
}

Result<SvaPropExprPtr> Parser::ParseSvaPropAnd() {
  SV_ASSIGN_OR_RETURN(SvaPropExprPtr lhs, ParseSvaPropUnary());
  while (Match(TokenKind::kKwAnd)) {
    const SourceLoc loc = tokens_[pos_ - 1].loc;
    SV_ASSIGN_OR_RETURN(SvaPropExprPtr rhs, ParseSvaPropUnary());
    lhs = MakePropAndOrFold(std::move(lhs), std::move(rhs), SvaPropExpr::Kind::kAnd,
                            SvaSeqExpr::Kind::kAnd, loc);
  }
  return lhs;
}

Result<SvaPropExprPtr> Parser::ParseSvaPropUnary() {
  const SourceLoc loc = Peek().loc;

  if (Match(TokenKind::kKwNot)) {
    SV_ASSIGN_OR_RETURN(SvaPropExprPtr sub, ParseSvaPropUnary());
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = SvaPropExpr::Kind::kNot;
    p->lhs = std::move(sub);
    p->loc = loc;
    return p;
  }

  if (CheckIdentKw("nexttime") || CheckIdentKw("s_nexttime")) {
    const bool is_strong = (Advance().text == "s_nexttime");
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = is_strong ? SvaPropExpr::Kind::kSNexttime : SvaPropExpr::Kind::kNexttime;
    p->is_strong = is_strong;
    p->loc = loc;
    if (Match(TokenKind::kLBracket)) {
      p->has_range = true;
      SV_RETURN_IF_ERROR(
          ParseSvaRangeBounds(p->range_min, p->range_max, p->range_min_expr, p->range_max_expr));
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    }
    SV_ASSIGN_OR_RETURN(p->lhs, ParseSvaPropUnary());
    return p;
  }

  // Allow low-precedence prefix property forms on the RHS of higher-precedence binary/unary
  // operators (e.g., `a and always b`, `a and s_eventually b`, `a until always b`).
  if (IsSvaLowPrecPrefixStart()) {
    return ParseSvaLowPrecPrefixProp();
  }

  return ParseSvaPropPrimary();
}

Result<SvaPropExprPtr> Parser::ParseSvaPropPrimary() {
  const SourceLoc loc = Peek().loc;

  if (CheckIdentKw("strong") || CheckIdentKw("weak")) {
    const bool is_strong = (Advance().text == "strong");
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SV_ASSIGN_OR_RETURN(SvaSeqExprPtr s, ParseSvaSeqExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = SvaPropExpr::Kind::kSequence;
    p->is_strong = is_strong;
    p->has_explicit_strength = true;
    p->seq = std::move(s);
    p->loc = loc;
    return p;
  }

  // Handle parenthesized property expression `(always p)`, `((a |-> b))`,
  // `((a |-> b) and (c |-> d))`, `((a) and (c |-> d))`, `(a and s_eventually b)`, etc.
  if (Check(TokenKind::kLParen)) {
    size_t lp = 1;
    while (pos_ + lp < tokens_.size() && Peek(lp).Is(TokenKind::kLParen)) {
      ++lp;
    }
    if (IsSvaPropStartKw(Peek(lp))) {
      Advance();  // '('
      SV_ASSIGN_OR_RETURN(SvaPropExprPtr inner, ParseSvaPropExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      return inner;
    }

    // Speculatively parse the inner sequence once and reuse `try_seq` directly without rolling
    // back and re-parsing (avoids exponential re-parse on nested parenthesized SVA expressions).
    std::optional<Error> best_err;
    size_t best_err_pos = 0;
    auto record_err = [&](Error err, size_t err_pos) {
      if (!best_err.has_value() || err_pos > best_err_pos) {
        best_err = std::move(err);
        best_err_pos = err_pos;
      }
    };

    bool fallthrough_to_seq = false;
    {
      SpeculativeCheckpoint cp(*this);
      Advance();  // '('
      const SourceLoc inner_loc = Peek().loc;
      auto try_seq = ParseSvaSeqExpr();
      if (try_seq.has_value()) {
        const bool is_paren_prop = Check(TokenKind::kPipeArrow) || Check(TokenKind::kPipeEqArrow) ||
                                   IsSvaFollowedBy() || IsSvaUntilKw(Peek()) ||
                                   CheckIdentKw("implies") || Check(TokenKind::kKwIff) ||
                                   Check(TokenKind::kKwAnd) || Check(TokenKind::kKwOr);
        if (is_paren_prop) {
          cp.Commit();
          SV_ASSIGN_OR_RETURN(SvaPropExprPtr inner,
                              FinishSvaPropFromSeq(std::move(*try_seq), inner_loc));
          SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
          return inner;
        }
        if (Check(TokenKind::kRParen)) {
          const bool is_complex_seq = (*try_seq)->kind != SvaSeqExpr::Kind::kBool;
          if (is_complex_seq || !IsExprContinuationAfterParen(Peek(1), Peek(2))) {
            Advance();  // ')'
            cp.Commit();
            SV_ASSIGN_OR_RETURN(SvaSeqExprPtr seq, FinishSvaSeqFromAtom(std::move(*try_seq)));
            auto p = std::make_unique<SvaPropExpr>();
            p->kind = SvaPropExpr::Kind::kSequence;
            p->seq = std::move(seq);
            p->loc = loc;
            return p;
          }
          // Boolean expression continues after `)` (e.g. `(a) && b`).
          fallthrough_to_seq = true;
        } else if (Check(TokenKind::kComma)) {
          // Sequence local-variable match item `(seq, v = expr)`.
          fallthrough_to_seq = true;
        } else {
          record_err(Error::Make(ErrorCode::kCompile,
                                 sv::Format("expected ')', got '{}'", Peek().text), Peek().loc),
                     pos_);
        }
      } else {
        record_err(std::move(try_seq).error(), pos_);
      }
    }

    // Fall back to parsing a general parenthesized property expression when the speculative
    // sequence parse failed or did not reach `)` (e.g. `((a |-> b))`, `((a |-> b) and (c |-> d))`).
    if (!fallthrough_to_seq) {
      SpeculativeCheckpoint prop_cp(*this);
      Advance();  // '('
      auto inner_prop = ParseSvaPropExpr();
      if (inner_prop.has_value()) {
        auto rp = Expect(TokenKind::kRParen, "')'");
        if (rp.has_value()) {
          prop_cp.Commit();
          return inner_prop;
        }
        record_err(std::move(rp).error(), pos_);
      } else {
        record_err(std::move(inner_prop).error(), pos_);
      }
      prop_cp.Rollback();
      if (best_err.has_value()) {
        return std::unexpected(std::move(*best_err));
      }
    }
  }

  SV_ASSIGN_OR_RETURN(SvaSeqExprPtr seq, ParseSvaSeqIntersect());
  auto p = std::make_unique<SvaPropExpr>();
  p->kind = SvaPropExpr::Kind::kSequence;
  p->seq = std::move(seq);
  p->loc = loc;
  return p;
}

Result<SvaPropExprPtr> Parser::FinishSvaPropImpl(SvaSeqExprPtr seq, SourceLoc loc) {
  if (Match(TokenKind::kPipeArrow) || Match(TokenKind::kPipeEqArrow)) {
    const bool non_overlap = tokens_[pos_ - 1].Is(TokenKind::kPipeEqArrow);
    SV_ASSIGN_OR_RETURN(SvaPropExprPtr rhs, ParseSvaPropExpr());
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = non_overlap ? SvaPropExpr::Kind::kNonOverlapImpl : SvaPropExpr::Kind::kOverlapImpl;
    p->seq = std::move(seq);
    p->rhs = std::move(rhs);
    p->loc = loc;
    return p;
  }

  // IEEE 1800-2023 §16.12.9 followed-by operators `#-#` and `#=#`:
  //   `seq #-# prop` === `not (seq |-> not prop)`
  //   `seq #=# prop` === `not (seq |=> not prop)`
  if (IsSvaFollowedBy()) {
    const bool non_overlap = Peek(1).Is(TokenKind::kAssign);
    Advance();  // '#'
    Advance();  // '-' or '='
    Advance();  // '#'
    SV_ASSIGN_OR_RETURN(SvaPropExprPtr rhs, ParseSvaPropExpr());
    auto not_rhs = std::make_unique<SvaPropExpr>();
    not_rhs->kind = SvaPropExpr::Kind::kNot;
    not_rhs->lhs = std::move(rhs);
    not_rhs->loc = loc;
    auto impl = std::make_unique<SvaPropExpr>();
    impl->kind = non_overlap ? SvaPropExpr::Kind::kNonOverlapImpl : SvaPropExpr::Kind::kOverlapImpl;
    impl->seq = std::move(seq);
    impl->rhs = std::move(not_rhs);
    impl->loc = loc;
    auto outer = std::make_unique<SvaPropExpr>();
    outer->kind = SvaPropExpr::Kind::kNot;
    outer->lhs = std::move(impl);
    outer->loc = loc;
    return outer;
  }

  auto base = std::make_unique<SvaPropExpr>();
  base->kind = SvaPropExpr::Kind::kSequence;
  base->seq = std::move(seq);
  base->loc = loc;
  return base;
}

Result<SvaPropExprPtr> Parser::FinishSvaPropFromSeq(SvaSeqExprPtr seq, SourceLoc loc) {
  auto lhs = std::make_unique<SvaPropExpr>();
  lhs->kind = SvaPropExpr::Kind::kSequence;
  lhs->seq = std::move(seq);
  lhs->loc = loc;

  while (Match(TokenKind::kKwAnd)) {
    const SourceLoc op_loc = tokens_[pos_ - 1].loc;
    SV_ASSIGN_OR_RETURN(SvaPropExprPtr rhs, ParseSvaPropUnary());
    lhs = MakePropAndOrFold(std::move(lhs), std::move(rhs), SvaPropExpr::Kind::kAnd,
                            SvaSeqExpr::Kind::kAnd, op_loc);
  }
  while (Match(TokenKind::kKwOr)) {
    const SourceLoc op_loc = tokens_[pos_ - 1].loc;
    SV_ASSIGN_OR_RETURN(SvaPropExprPtr rhs, ParseSvaPropAnd());
    lhs = MakePropAndOrFold(std::move(lhs), std::move(rhs), SvaPropExpr::Kind::kOr,
                            SvaSeqExpr::Kind::kOr, op_loc);
  }
  if (Match(TokenKind::kKwIff)) {
    const SourceLoc op_loc = tokens_[pos_ - 1].loc;
    SV_ASSIGN_OR_RETURN(SvaPropExprPtr rhs, ParseSvaPropIff());
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = SvaPropExpr::Kind::kIff;
    p->lhs = std::move(lhs);
    p->rhs = std::move(rhs);
    p->loc = op_loc;
    lhs = std::move(p);
  }
  if (IsSvaUntilKw(Peek()) || CheckIdentKw("implies")) {
    const Token op_tok = Advance();
    SV_ASSIGN_OR_RETURN(SvaPropExprPtr rhs, ParseSvaPropUntilImplies());
    auto p = std::make_unique<SvaPropExpr>();
    p->kind = SvaUntilOrImpliesKind(op_tok.text);
    p->lhs = std::move(lhs);
    p->rhs = std::move(rhs);
    p->loc = op_tok.loc;
    lhs = std::move(p);
  }
  if (IsBareSequenceProp(*lhs) &&
      (Check(TokenKind::kPipeArrow) || Check(TokenKind::kPipeEqArrow) || IsSvaFollowedBy())) {
    return FinishSvaPropImpl(std::move(lhs->seq), lhs->loc);
  }
  return lhs;
}

Status Parser::ParseCheckerPortList(std::vector<PortDecl>& out) {
  PortDir sticky_dir = PortDir::kInput;
  DataType sticky_type;
  bool sticky_untyped = true;

  while (!AtEof() && !Check(TokenKind::kRParen)) {
    const SourceLoc loc = Peek().loc;
    if (IsDirectionToken(Peek().kind)) {
      sticky_dir = TokenToPortDir(Advance().kind);
      sticky_type = DataType{};
      sticky_untyped = true;
    }
    if (CheckIdentKw("untyped")) {
      Advance();
      sticky_type = DataType{};
      sticky_untyped = true;
    } else if (IsBuiltinTypeStart(Peek().kind)) {
      SV_ASSIGN_OR_RETURN(sticky_type, ParseDataType());
      sticky_untyped = false;
    } else if (Check(TokenKind::kLBracket)) {
      sticky_type = DataType{};
      SV_RETURN_IF_ERROR(ParsePackedDims(sticky_type.packed_dims));
      sticky_untyped = false;
    } else if (IsNamedTypeBeforeIdent()) {
      SV_ASSIGN_OR_RETURN(sticky_type, ParseDataType());
      sticky_untyped = false;
    }

    SV_ASSIGN_OR_RETURN(std::string name, ExpectIdent("checker formal arg name"));
    PortDecl port;
    port.dir = sticky_dir;
    port.type = CloneDataType(sticky_type);
    port.name = std::move(name);
    port.is_untyped = sticky_untyped;
    port.loc = loc;
    SV_RETURN_IF_ERROR(ParseUnpackedDims(port.unpacked_dims));
    if (Match(TokenKind::kAssign)) {
      SV_ASSIGN_OR_RETURN(port.default_value, ParseExpr());
    }
    out.push_back(std::move(port));

    if (!Match(TokenKind::kComma)) {
      break;
    }
  }
  return OkStatus();
}

Result<ModuleDecl> Parser::ParseCheckerDecl() {
  const SpanAnchor start = MarkSpan();
  const Token kw = Advance();  // contextual keyword 'checker'
  ModuleDecl chk;
  chk.is_checker = true;
  chk.loc = kw.loc;
  SV_ASSIGN_OR_RETURN(chk.name, ExpectIdent("checker name"));

  if (Match(TokenKind::kLParen)) {
    if (!Check(TokenKind::kRParen)) {
      SV_RETURN_IF_ERROR(ParseCheckerPortList(chk.ports));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  while (!AtEof() && !CheckIdentKw("endchecker")) {
    const size_t loop_pos = pos_;
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    if (auto ist = ParseModuleItem(chk.items); !ist.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(ist).error());
      }
      RecordError(ist.error());
      Synchronize(SyncScope::kModule);
      if (pos_ == loop_pos && !CheckIdentKw("endchecker")) {
        Advance();
      }
      continue;
    }
  }

  if (!CheckIdentKw("endchecker")) {
    return std::unexpected(Error::Make(ErrorCode::kCompile,
                                       sv::Format("expected 'endchecker', got '{}'", Peek().text),
                                       Peek().loc));
  }
  Advance();  // 'endchecker'
  ConsumeOptionalEndLabel();
  chk.span = SpanFrom(start);
  return chk;
}

}  // namespace sv::syntax::detail
