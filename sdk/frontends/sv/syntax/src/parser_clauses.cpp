/// @file
/// @brief Parser routines for gate/switch primitives, `specify` blocks, timing checks, `config`,
/// and `defparam`.
///
/// Invariant: part of `sv::syntax::detail::Parser`.

// =============================================================================
// libs/svpp_lang/src/parser_clauses.cpp — IEEE 1800-2023 Clause Extensions
// =============================================================================
// Modular parser helpers kept out of parser_core.cpp / parser_stmt.cpp /
// parser_decl.cpp to preserve <=1,000 LOC per translation unit:
//   - IEEE §6.6.7  User-defined `nettype <type> <name> [with <resolve_fn>];`
//   - IEEE §6.23   `type(expr_or_type)` operator (data type & expression forms)
//   - IEEE §11.12  `let <name> [(args)] = <expr>;` inline template declaration
//   - IEEE §18.16  `randcase <weight> : <stmt> ... endcase`
//   - IEEE §18.17  `randsequence([start]) ... endsequence` (full expansion with
//                  weights, if/else, case, repeat, rand join, break/return, args)
// =============================================================================

#include <unordered_map>
#include <utility>
#include <vector>

#include "parser_internal.hpp"
#include "sv/base/format.hpp"

namespace sv::syntax::detail {

namespace {

/// Builds an integer literal expression from a 32-bit unsigned value.
ExprPtr MakeIntLit(uint32_t v, SourceLoc loc) {
  return std::make_unique<Expr>(Expr{.node = IntLiteralExpr{.raw = std::to_string(v)}, .loc = loc});
}

/// Builds a simple identifier expression.
ExprPtr MakeIdentExpr(std::string name, SourceLoc loc) {
  return std::make_unique<Expr>(
      Expr{.node = IdentExpr{.package_scope = {}, .name = std::move(name)}, .loc = loc});
}

/// Deep-clones simple AST statements/expressions needed for randsequence expansion.
/// Only clones statements that can appear inside randsequence code blocks.
StmtPtr CloneStmtForRs(const Stmt* s);

ExprPtr CloneExprForRs(const Expr* e) {
  if (e == nullptr) {
    return nullptr;
  }
  if (const auto* lit = std::get_if<IntLiteralExpr>(&e->node); lit != nullptr) {
    return std::make_unique<Expr>(Expr{.node = *lit, .loc = e->loc});
  }
  if (const auto* r = std::get_if<RealLiteralExpr>(&e->node); r != nullptr) {
    return std::make_unique<Expr>(Expr{.node = *r, .loc = e->loc});
  }
  if (const auto* s = std::get_if<StringLiteralExpr>(&e->node); s != nullptr) {
    return std::make_unique<Expr>(Expr{.node = *s, .loc = e->loc});
  }
  if (const auto* id = std::get_if<IdentExpr>(&e->node); id != nullptr) {
    return std::make_unique<Expr>(Expr{
        .node = IdentExpr{.package_scope = id->package_scope, .name = id->name}, .loc = e->loc});
  }
  if (const auto* u = std::get_if<UnaryExpr>(&e->node); u != nullptr) {
    return std::make_unique<Expr>(
        Expr{.node = UnaryExpr{.op = u->op, .operand = CloneExprForRs(u->operand.get())},
             .loc = e->loc});
  }
  if (const auto* b = std::get_if<BinaryExpr>(&e->node); b != nullptr) {
    return std::make_unique<Expr>(Expr{.node = BinaryExpr{.op = b->op,
                                                          .lhs = CloneExprForRs(b->lhs.get()),
                                                          .rhs = CloneExprForRs(b->rhs.get())},
                                       .loc = e->loc});
  }
  if (const auto* t = std::get_if<TernaryExpr>(&e->node); t != nullptr) {
    return std::make_unique<Expr>(
        Expr{.node = TernaryExpr{.cond = CloneExprForRs(t->cond.get()),
                                 .then_expr = CloneExprForRs(t->then_expr.get()),
                                 .else_expr = CloneExprForRs(t->else_expr.get())},
             .loc = e->loc});
  }
  if (const auto* ix = std::get_if<IndexExpr>(&e->node); ix != nullptr) {
    return std::make_unique<Expr>(Expr{.node = IndexExpr{.base = CloneExprForRs(ix->base.get()),
                                                         .index = CloneExprForRs(ix->index.get())},
                                       .loc = e->loc});
  }
  if (const auto* c = std::get_if<CallExpr>(&e->node); c != nullptr) {
    CallExpr copy;
    copy.callee = CloneExprForRs(c->callee.get());
    copy.arg_names = c->arg_names;
    for (const auto& a : c->args) {
      copy.args.push_back(CloneExprForRs(a.get()));
    }
    return std::make_unique<Expr>(Expr{.node = std::move(copy), .loc = e->loc});
  }
  return MakeIntLit(0u, e->loc);
}

StmtPtr CloneStmtForRs(const Stmt* s) {
  if (s == nullptr) {
    return nullptr;
  }
  if (std::holds_alternative<EmptyStmt>(s->node)) {
    return std::make_unique<Stmt>(Stmt{.node = EmptyStmt{}, .loc = s->loc});
  }
  if (std::holds_alternative<BreakStmt>(s->node)) {
    return std::make_unique<Stmt>(Stmt{.node = BreakStmt{}, .loc = s->loc});
  }
  if (std::holds_alternative<ContinueStmt>(s->node)) {
    return std::make_unique<Stmt>(Stmt{.node = ContinueStmt{}, .loc = s->loc});
  }
  if (const auto* r = std::get_if<ReturnStmt>(&s->node); r != nullptr) {
    return std::make_unique<Stmt>(
        Stmt{.node = ReturnStmt{.value = CloneExprForRs(r->value.get())}, .loc = s->loc});
  }
  if (const auto* es = std::get_if<ExprStmt>(&s->node); es != nullptr) {
    return std::make_unique<Stmt>(
        Stmt{.node = ExprStmt{.expr = CloneExprForRs(es->expr.get())}, .loc = s->loc});
  }
  if (const auto* as = std::get_if<AssignStmt>(&s->node); as != nullptr) {
    return std::make_unique<Stmt>(Stmt{.node = AssignStmt{.lhs = CloneExprForRs(as->lhs.get()),
                                                          .rhs = CloneExprForRs(as->rhs.get()),
                                                          .kind = as->kind,
                                                          .compound_op = as->compound_op},
                                       .loc = s->loc});
  }
  if (const auto* blk = std::get_if<BlockStmt>(&s->node); blk != nullptr) {
    BlockStmt nb;
    nb.label = blk->label;
    for (const auto& st : blk->stmts) {
      nb.stmts.push_back(CloneStmtForRs(st.get()));
    }
    return std::make_unique<Stmt>(Stmt{.node = std::move(nb), .loc = s->loc});
  }
  if (const auto* ifs = std::get_if<IfStmt>(&s->node); ifs != nullptr) {
    return std::make_unique<Stmt>(
        Stmt{.node = IfStmt{.cond = CloneExprForRs(ifs->cond.get()),
                            .then_branch = CloneStmtForRs(ifs->then_branch.get()),
                            .else_branch = CloneStmtForRs(ifs->else_branch.get())},
             .loc = s->loc});
  }
  if (const auto* rep = std::get_if<RepeatStmt>(&s->node); rep != nullptr) {
    return std::make_unique<Stmt>(Stmt{.node = RepeatStmt{.count = CloneExprForRs(rep->count.get()),
                                                          .body = CloneStmtForRs(rep->body.get())},
                                       .loc = s->loc});
  }
  return std::make_unique<Stmt>(Stmt{.node = EmptyStmt{}, .loc = s->loc});
}

/// Rewrites `break;` (abort whole randsequence) and `return;` (abort current production)
/// inside a randsequence code block.
StmtPtr RewriteRsControlFlow(StmtPtr stmt, const std::string& abort_var,
                             const std::string& prod_ret_var) {
  if (stmt == nullptr) {
    return nullptr;
  }
  const SourceLoc loc = stmt->loc;
  if (std::holds_alternative<BreakStmt>(stmt->node)) {
    BlockStmt blk;
    blk.stmts.push_back(
        std::make_unique<Stmt>(Stmt{.node = AssignStmt{.lhs = MakeIdentExpr(abort_var, loc),
                                                       .rhs = MakeIntLit(1u, loc),
                                                       .kind = AssignKind::kBlocking},
                                    .loc = loc}));
    blk.stmts.push_back(
        std::make_unique<Stmt>(Stmt{.node = AssignStmt{.lhs = MakeIdentExpr(prod_ret_var, loc),
                                                       .rhs = MakeIntLit(1u, loc),
                                                       .kind = AssignKind::kBlocking},
                                    .loc = loc}));
    return std::make_unique<Stmt>(Stmt{.node = std::move(blk), .loc = loc});
  }
  if (std::holds_alternative<ReturnStmt>(stmt->node)) {
    return std::make_unique<Stmt>(Stmt{.node = AssignStmt{.lhs = MakeIdentExpr(prod_ret_var, loc),
                                                          .rhs = MakeIntLit(1u, loc),
                                                          .kind = AssignKind::kBlocking},
                                       .loc = loc});
  }
  if (auto* blk = std::get_if<BlockStmt>(&stmt->node); blk != nullptr) {
    std::vector<StmtPtr> orig = std::move(blk->stmts);
    blk->stmts.clear();
    for (auto& s : orig) {
      StmtPtr rw = RewriteRsControlFlow(std::move(s), abort_var, prod_ret_var);
      // Guard each statement so setting `prod_ret_var` skips subsequent statements in the block.
      ExprPtr guard = std::make_unique<Expr>(Expr{
          .node = UnaryExpr{.op = UnaryOp::kLogNot, .operand = MakeIdentExpr(prod_ret_var, loc)},
          .loc = loc});
      blk->stmts.push_back(std::make_unique<Stmt>(Stmt{
          .node = IfStmt{.cond = std::move(guard), .then_branch = std::move(rw)}, .loc = loc}));
    }
    return stmt;
  }
  if (auto* ifs = std::get_if<IfStmt>(&stmt->node); ifs != nullptr) {
    ifs->then_branch = RewriteRsControlFlow(std::move(ifs->then_branch), abort_var, prod_ret_var);
    ifs->else_branch = RewriteRsControlFlow(std::move(ifs->else_branch), abort_var, prod_ret_var);
    return stmt;
  }
  return stmt;
}

struct RsProdItem {
  enum class Kind : uint8_t { kCall, kCode, kIf, kCase, kRepeat };
  Kind kind = Kind::kCall;
  SourceLoc loc = SourceLoc::Unknown();
  std::string target_name;
  std::vector<ExprPtr> call_args;
  StmtPtr code_block;
  ExprPtr cond_or_count;
  std::vector<RsProdItem> then_items;
  std::vector<RsProdItem> else_items;
  struct CaseArm {
    bool is_default = false;
    std::vector<ExprPtr> pats;
    std::vector<RsProdItem> items;
  };
  std::vector<CaseArm> case_arms;
};

struct RsRule {
  std::vector<RsProdItem> items;
  ExprPtr weight;  // nullptr => default weight 1
};

struct RsProduction {
  std::string name;
  SourceLoc loc = SourceLoc::Unknown();
  std::vector<SubprogramArg> formals;
  std::vector<RsRule> rules;
};

}  // namespace

Status Parser::ParseNettypeDecl(std::vector<ModuleItem>& items) {
  SV_RETURN_IF_ERROR(
      RequireFeature(LrmFeature::kSv2012NettypeInterconnect, "'nettype' declaration", Peek().loc));
  const SourceLoc loc = Advance().loc;  // 'nettype'
  SV_ASSIGN_OR_RETURN(DataType dt, ParseDataType());
  SV_ASSIGN_OR_RETURN(std::string name, ExpectIdent("nettype name"));
  std::string res_pkg;
  std::string res_fn;
  if (Match(TokenKind::kKwWith)) {
    SV_ASSIGN_OR_RETURN(std::string first, ExpectIdent("nettype resolution function"));
    if (Match(TokenKind::kDoubleColon)) {
      res_pkg = std::move(first);
      SV_ASSIGN_OR_RETURN(res_fn, ExpectIdent("nettype resolution function"));
    } else {
      res_fn = std::move(first);
    }
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  dt.net_kind = NetKind::kUserDefined;
  TypedefDecl td;
  td.type = std::move(dt);
  td.name = std::move(name);
  td.is_nettype = true;
  td.nettype_resolve_fn = std::move(res_fn);
  td.nettype_resolve_pkg = std::move(res_pkg);
  td.loc = loc;
  items.push_back(ModuleItem{.node = std::move(td), .loc = loc});
  return OkStatus();
}

Status Parser::ParseLetDecl(std::vector<ModuleItem>& items) {
  SV_RETURN_IF_ERROR(RequireFeature(LrmFeature::kSv2009Let, "'let' declaration", Peek().loc));
  const SpanAnchor start = MarkSpan();
  const SourceLoc loc = Advance().loc;  // 'let'
  SV_ASSIGN_OR_RETURN(std::string name, ExpectIdent("let identifier"));
  SubprogramDecl sub;
  sub.is_task = false;
  sub.is_automatic = true;
  sub.is_let = true;
  sub.name = std::move(name);
  sub.loc = loc;
  sub.return_type.kind = BaseTypeKind::kLogic;
  sub.return_type.packed_dims.push_back(RangeDim{
      .kind = RangeDim::Kind::kRange,
      .msb = MakeIntLit(31u, loc),
      .lsb = MakeIntLit(0u, loc),
  });

  if (Match(TokenKind::kLParen)) {
    if (!Check(TokenKind::kRParen)) {
      do {
        const SourceLoc aloc = Peek().loc;
        DataType atype;
        atype.kind = BaseTypeKind::kLogic;
        atype.packed_dims.push_back(RangeDim{
            .kind = RangeDim::Kind::kRange,
            .msb = MakeIntLit(31u, aloc),
            .lsb = MakeIntLit(0u, aloc),
        });
        if (CheckIdentKw("untyped")) {
          Advance();
        } else if (IsBuiltinTypeStart(Peek().kind) || IsNamedTypeBeforeIdent()) {
          SV_ASSIGN_OR_RETURN(atype, ParseDataType());
        }
        SV_ASSIGN_OR_RETURN(std::string aname, ExpectIdent("let argument name"));
        ExprPtr def_val;
        if (Match(TokenKind::kAssign)) {
          SV_ASSIGN_OR_RETURN(def_val, ParseExpr());
        }
        sub.args.push_back(SubprogramArg{
            .dir = PortDir::kInput,
            .type = std::move(atype),
            .name = std::move(aname),
            .default_value = std::move(def_val),
            .loc = aloc,
        });
      } while (Match(TokenKind::kComma));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'=' in let declaration"));
  SV_ASSIGN_OR_RETURN(ExprPtr body_expr, ParseExpr());
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  sub.body.push_back(MakeStmt(ReturnStmt{.value = std::move(body_expr)}, start));
  sub.span = SpanFrom(start);
  items.push_back(ModuleItem{.node = std::move(sub), .loc = loc});
  return OkStatus();
}

Result<DataType> Parser::ParseTypeOpDataType() {
  const SourceLoc loc = Advance().loc;  // 'type'
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'type'"));
  DataType dt;
  dt.loc = loc;
  dt.is_type_op = true;
  if (IsBuiltinTypeStart(Peek().kind) && !Peek(1).Is(TokenKind::kTick)) {
    SV_ASSIGN_OR_RETURN(dt, ParseDataType());
    dt.is_type_op = true;
  } else if (Match(TokenKind::kKwThis)) {
    dt.kind = BaseTypeKind::kNamed;
    dt.type_name = "this";
  } else if (Check(TokenKind::kIdent) && Peek(1).Is(TokenKind::kDoubleColon) &&
             Peek(2).Is(TokenKind::kIdent) && Peek(3).Is(TokenKind::kRParen)) {
    dt.kind = BaseTypeKind::kNamed;
    dt.package_name = Advance().text;
    Advance();  // '::'
    dt.type_name = Advance().text;
  } else if (Check(TokenKind::kIdent)) {
    size_t la = 1;
    while (Peek(la).Is(TokenKind::kDot) && Peek(la + 1).Is(TokenKind::kIdent)) {
      la += 2;
    }
    if (Peek(la).Is(TokenKind::kRParen)) {
      dt.kind = BaseTypeKind::kNamed;
      dt.type_name = Advance().text;
      while (Match(TokenKind::kDot)) {
        dt.type_name.push_back('.');
        dt.type_name += Advance().text;
      }
    } else {
      SV_ASSIGN_OR_RETURN(ExprPtr op_expr, ParseExpr());
      dt.kind = BaseTypeKind::kLogic;
      dt.type_op_expr = std::move(op_expr);
    }
  } else {
    SV_ASSIGN_OR_RETURN(ExprPtr op_expr, ParseExpr());
    dt.kind = BaseTypeKind::kLogic;
    dt.type_op_expr = std::move(op_expr);
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')' after type(...)"));
  return dt;
}

Result<ExprPtr> Parser::ParseTypeOpExpr(SpanAnchor start) {
  Advance();  // 'type'
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'type'"));
  TypeOpExpr top;
  if (IsBuiltinTypeStart(Peek().kind) && !Peek(1).Is(TokenKind::kTick)) {
    SV_ASSIGN_OR_RETURN(DataType dt, ParseDataType());
    top.data_type = std::make_unique<DataType>(std::move(dt));
  } else if (Check(TokenKind::kIdent) && Peek(1).Is(TokenKind::kHash)) {
    SpeculativeCheckpoint cp(*this);
    auto dt_res = ParseDataType();
    if (dt_res.has_value() && Check(TokenKind::kRParen)) {
      cp.Commit();
      top.data_type = std::make_unique<DataType>(std::move(*dt_res));
    } else {
      cp.Rollback();
      SV_ASSIGN_OR_RETURN(top.expr, ParseExpr());
    }
  } else {
    SV_ASSIGN_OR_RETURN(top.expr, ParseExpr());
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')' after type(...)"));
  return MakeExpr(std::move(top), start);
}

Result<StmtPtr> Parser::ParseRandcaseStmt(SpanAnchor start) {
  const SourceLoc loc = start.loc;
  Advance();  // 'randcase'
  struct Arm {
    ExprPtr weight;
    StmtPtr body;
    SourceLoc arm_loc;
  };
  std::vector<Arm> arms;
  while (!AtEof() && !Check(TokenKind::kKwEndcase)) {
    const SourceLoc aloc = Peek().loc;
    SV_ASSIGN_OR_RETURN(ExprPtr w, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' in randcase item"));
    SV_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    arms.push_back(Arm{.weight = std::move(w), .body = std::move(body), .arm_loc = aloc});
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kKwEndcase, "'endcase'"));

  // Build weighted selection chain: pick first arm with positive weight (guarantees zero-weight
  // branches are never taken per IEEE 1800 §18.16).
  StmtPtr chain = std::make_unique<Stmt>(Stmt{.node = EmptyStmt{}, .loc = loc});
  for (size_t i = arms.size(); i-- > 0;) {
    ExprPtr cond =
        std::make_unique<Expr>(Expr{.node = BinaryExpr{.op = BinaryOp::kGt,
                                                       .lhs = std::move(arms[i].weight),
                                                       .rhs = MakeIntLit(0u, arms[i].arm_loc)},
                                    .loc = arms[i].arm_loc});
    chain = std::make_unique<Stmt>(
        Stmt{.node = IfStmt{.cond = std::move(cond),
                            .then_branch = std::move(arms[i].body),
                            .else_branch = std::move(chain)},
             .loc = arms[i].arm_loc,
             .span = SourceSpan{.start = arms[i].arm_loc, .end = arms[i].arm_loc}});
  }
  chain->span = SpanFrom(start);
  chain->loc = chain->span.start;
  return chain;
}

Result<StmtPtr> Parser::ParseRandsequenceStmt(SpanAnchor start) {
  const SourceLoc loc = start.loc;
  Advance();  // 'randsequence'
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'randsequence'"));
  std::string start_prod;
  if (!Check(TokenKind::kRParen)) {
    SV_ASSIGN_OR_RETURN(start_prod, ExpectIdent("randsequence start production"));
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));

  auto parse_code_block = [&]() -> Result<StmtPtr> {
    const SpanAnchor bstart = MarkSpan();
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' in randsequence code block"));
    BlockStmt blk;
    while (!AtEof() && !Check(TokenKind::kRBrace)) {
      if (LooksLikeLocalVarDecl()) {
        SV_RETURN_IF_ERROR(ParseLocalVarDeclList(blk.local_vars));
        continue;
      }
      SV_ASSIGN_OR_RETURN(StmtPtr s, ParseStmt());
      blk.stmts.push_back(std::move(s));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
    return MakeStmt(std::move(blk), bstart);
  };

  auto parse_prod_item = [&](auto& self_ref) -> Result<RsProdItem> {
    RsProdItem item;
    item.loc = Peek().loc;
    if (Check(TokenKind::kLBrace)) {
      item.kind = RsProdItem::Kind::kCode;
      SV_ASSIGN_OR_RETURN(item.code_block, parse_code_block());
      return item;
    }
    if (Match(TokenKind::kKwIf)) {
      item.kind = RsProdItem::Kind::kIf;
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      SV_ASSIGN_OR_RETURN(item.cond_or_count, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      SV_ASSIGN_OR_RETURN(RsProdItem t_item, self_ref(self_ref));
      item.then_items.push_back(std::move(t_item));
      if (Match(TokenKind::kKwElse)) {
        SV_ASSIGN_OR_RETURN(RsProdItem e_item, self_ref(self_ref));
        item.else_items.push_back(std::move(e_item));
      }
      return item;
    }
    if (Match(TokenKind::kKwRepeat)) {
      item.kind = RsProdItem::Kind::kRepeat;
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      SV_ASSIGN_OR_RETURN(item.cond_or_count, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      SV_ASSIGN_OR_RETURN(RsProdItem body_item, self_ref(self_ref));
      item.then_items.push_back(std::move(body_item));
      return item;
    }
    if (Match(TokenKind::kKwCase)) {
      item.kind = RsProdItem::Kind::kCase;
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      SV_ASSIGN_OR_RETURN(item.cond_or_count, ParseExpr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      while (!AtEof() && !Check(TokenKind::kKwEndcase)) {
        RsProdItem::CaseArm arm;
        if (Match(TokenKind::kKwDefault)) {
          arm.is_default = true;
          (void)Match(TokenKind::kColon);
        } else {
          do {
            SV_ASSIGN_OR_RETURN(ExprPtr p, ParseExpr());
            arm.pats.push_back(std::move(p));
          } while (Match(TokenKind::kComma));
          SV_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':'"));
        }
        SV_ASSIGN_OR_RETURN(RsProdItem body_item, self_ref(self_ref));
        arm.items.push_back(std::move(body_item));
        SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
        item.case_arms.push_back(std::move(arm));
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kKwEndcase, "'endcase'"));
      return item;
    }
    item.kind = RsProdItem::Kind::kCall;
    SV_ASSIGN_OR_RETURN(item.target_name, ExpectIdent("randsequence production item"));
    if (Match(TokenKind::kLParen)) {
      if (!Check(TokenKind::kRParen)) {
        do {
          SV_ASSIGN_OR_RETURN(ExprPtr arg, ParseExpr());
          item.call_args.push_back(std::move(arg));
        } while (Match(TokenKind::kComma));
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    return item;
  };

  std::vector<RsProduction> prods;
  std::unordered_map<std::string, size_t> prod_idx;
  while (!AtEof() && !Check(TokenKind::kKwEndsequence)) {
    RsProduction prod;
    prod.loc = Peek().loc;
    // Optional return type (`void`, `int`, etc.) before production name.
    if (IsBuiltinTypeStart(Peek().kind) && Peek(1).Is(TokenKind::kIdent)) {
      SV_ASSIGN_OR_RETURN(DataType ignored_ret, ParseDataType());
      (void)ignored_ret;
    }
    SV_ASSIGN_OR_RETURN(prod.name, ExpectIdent("randsequence production name"));
    if (Match(TokenKind::kLParen)) {
      if (!Check(TokenKind::kRParen)) {
        CompactVector<SubprogramArg> formal_args;
        SV_RETURN_IF_ERROR(ParseSubprogramArgs(formal_args));
        for (SubprogramArg& fa : formal_args) {
          prod.formals.push_back(std::move(fa));
        }
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' after production name"));

    do {
      RsRule rule;
      if (Check(TokenKind::kKwRand) && Peek(1).Is(TokenKind::kKwJoin)) {
        Advance();  // 'rand'
        Advance();  // 'join'
        if (Match(TokenKind::kLParen)) {
          SV_ASSIGN_OR_RETURN(ExprPtr ignored_w, ParseExpr());
          (void)ignored_w;
          SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
        }
      }
      while (!AtEof() && !Check(TokenKind::kSemicolon) && !Check(TokenKind::kPipe) &&
             !Check(TokenKind::kColonEq)) {
        SV_ASSIGN_OR_RETURN(RsProdItem pi, parse_prod_item(parse_prod_item));
        rule.items.push_back(std::move(pi));
      }
      if (Match(TokenKind::kColonEq)) {
        // Stop before `|` (prec 4) so `a := 1 | b := 0` separates alternatives cleanly.
        SV_ASSIGN_OR_RETURN(rule.weight, ParseExprPrec(5));
        if (Check(TokenKind::kLBrace)) {
          RsProdItem cb;
          cb.kind = RsProdItem::Kind::kCode;
          cb.loc = Peek().loc;
          SV_ASSIGN_OR_RETURN(cb.code_block, parse_code_block());
          rule.items.push_back(std::move(cb));
        }
      }
      prod.rules.push_back(std::move(rule));
    } while (Match(TokenKind::kPipe));

    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    if (start_prod.empty()) {
      start_prod = prod.name;
    }
    prod_idx.emplace(prod.name, prods.size());
    prods.push_back(std::move(prod));
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kKwEndsequence, "'endsequence'"));

  // Validate all referenced production names exist (catches typos cleanly!).
  auto validate_items = [&](const std::vector<RsProdItem>& items_vec, auto& self_ref) -> Status {
    for (const RsProdItem& it : items_vec) {
      if (it.kind == RsProdItem::Kind::kCall && !prod_idx.contains(it.target_name)) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, sv::Format("unknown randsequence production '{}'", it.target_name),
            it.loc));
      }
      SV_RETURN_IF_ERROR(self_ref(it.then_items, self_ref));
      SV_RETURN_IF_ERROR(self_ref(it.else_items, self_ref));
      for (const auto& arm : it.case_arms) {
        SV_RETURN_IF_ERROR(self_ref(arm.items, self_ref));
      }
    }
    return OkStatus();
  };
  for (const RsProduction& p : prods) {
    for (const RsRule& r : p.rules) {
      SV_RETURN_IF_ERROR(validate_items(r.items, validate_items));
    }
  }

  if (start_prod.empty() || !prod_idx.contains(start_prod)) {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile,
                    sv::Format("unknown randsequence start production '{}'", start_prod), loc));
  }

  // Expand production graph into standard SV AST statements with break/return flags.
  const std::string abort_var = "__svpp_rs_abort";
  uint32_t ret_counter = 0;

  auto expand_prod = [&](const std::string& pname, const std::vector<ExprPtr>& actuals,
                         uint32_t depth, auto& self_prod) -> Result<StmtPtr> {
    if (depth > 32u) {
      return std::make_unique<Stmt>(Stmt{.node = EmptyStmt{}, .loc = loc});
    }
    const RsProduction& prod = prods[prod_idx.at(pname)];
    const std::string ret_var = sv::Format("__svpp_rs_ret_{}", ret_counter++);

    BlockStmt pblk;
    DataType int_dt;
    int_dt.kind = BaseTypeKind::kInt;
    int_dt.is_signed = true;
    pblk.local_vars.push_back(VarDecl{.type = CloneDataType(int_dt),
                                      .name = ret_var,
                                      .init = MakeIntLit(0u, prod.loc),
                                      .is_automatic = true,
                                      .loc = prod.loc});
    for (size_t fi = 0; fi < prod.formals.size(); ++fi) {
      VarDecl fvar;
      fvar.type = CloneDataType(prod.formals[fi].type);
      fvar.name = prod.formals[fi].name;
      fvar.is_automatic = true;
      fvar.loc = prod.formals[fi].loc;
      if (fi < actuals.size() && actuals[fi] != nullptr) {
        fvar.init = CloneExprForRs(actuals[fi].get());
      } else if (prod.formals[fi].default_value != nullptr) {
        fvar.init = CloneExprForRs(prod.formals[fi].default_value.get());
      }
      pblk.local_vars.push_back(std::move(fvar));
    }

    auto expand_item_list = [&](const std::vector<RsProdItem>& list,
                                auto& self_list) -> Result<StmtPtr> {
      BlockStmt iblk;
      for (const RsProdItem& it : list) {
        StmtPtr step;
        if (it.kind == RsProdItem::Kind::kCode) {
          step = RewriteRsControlFlow(CloneStmtForRs(it.code_block.get()), abort_var, ret_var);
        } else if (it.kind == RsProdItem::Kind::kCall) {
          SV_ASSIGN_OR_RETURN(step, self_prod(it.target_name, it.call_args, depth + 1u, self_prod));
        } else if (it.kind == RsProdItem::Kind::kIf) {
          SV_ASSIGN_OR_RETURN(StmtPtr tb, self_list(it.then_items, self_list));
          StmtPtr eb;
          if (!it.else_items.empty()) {
            SV_ASSIGN_OR_RETURN(eb, self_list(it.else_items, self_list));
          }
          step = std::make_unique<Stmt>(
              Stmt{.node = IfStmt{.cond = CloneExprForRs(it.cond_or_count.get()),
                                  .then_branch = std::move(tb),
                                  .else_branch = std::move(eb)},
                   .loc = it.loc});
        } else if (it.kind == RsProdItem::Kind::kRepeat) {
          SV_ASSIGN_OR_RETURN(StmtPtr rb, self_list(it.then_items, self_list));
          step = std::make_unique<Stmt>(
              Stmt{.node = RepeatStmt{.count = CloneExprForRs(it.cond_or_count.get()),
                                      .body = std::move(rb)},
                   .loc = it.loc});
        } else if (it.kind == RsProdItem::Kind::kCase) {
          CaseStmt cs;
          cs.selector = CloneExprForRs(it.cond_or_count.get());
          for (const auto& arm : it.case_arms) {
            CaseItem ci;
            ci.is_default = arm.is_default;
            for (const auto& pe : arm.pats) {
              ci.patterns.push_back(CloneExprForRs(pe.get()));
            }
            SV_ASSIGN_OR_RETURN(ci.body, self_list(arm.items, self_list));
            cs.items.push_back(std::move(ci));
          }
          step = std::make_unique<Stmt>(Stmt{.node = std::move(cs), .loc = it.loc});
        }
        // Guard each step on `!__svpp_rs_abort && !ret_var`.
        ExprPtr not_ab = std::make_unique<Expr>(Expr{
            .node = UnaryExpr{.op = UnaryOp::kLogNot, .operand = MakeIdentExpr(abort_var, it.loc)},
            .loc = it.loc});
        ExprPtr not_ret = std::make_unique<Expr>(Expr{
            .node = UnaryExpr{.op = UnaryOp::kLogNot, .operand = MakeIdentExpr(ret_var, it.loc)},
            .loc = it.loc});
        ExprPtr guard = std::make_unique<Expr>(Expr{.node = BinaryExpr{.op = BinaryOp::kLogAnd,
                                                                       .lhs = std::move(not_ab),
                                                                       .rhs = std::move(not_ret)},
                                                    .loc = it.loc});
        iblk.stmts.push_back(std::make_unique<Stmt>(
            Stmt{.node = IfStmt{.cond = std::move(guard), .then_branch = std::move(step)},
                 .loc = it.loc}));
      }
      return std::make_unique<Stmt>(Stmt{.node = std::move(iblk), .loc = prod.loc});
    };

    if (prod.rules.size() == 1u) {
      SV_ASSIGN_OR_RETURN(StmtPtr rbody, expand_item_list(prod.rules[0].items, expand_item_list));
      pblk.stmts.push_back(std::move(rbody));
    } else if (!prod.rules.empty()) {
      StmtPtr chain = std::make_unique<Stmt>(Stmt{.node = EmptyStmt{}, .loc = prod.loc});
      for (size_t ri = prod.rules.size(); ri-- > 0;) {
        SV_ASSIGN_OR_RETURN(StmtPtr rbody,
                            expand_item_list(prod.rules[ri].items, expand_item_list));
        ExprPtr wexpr = (prod.rules[ri].weight != nullptr)
                            ? CloneExprForRs(prod.rules[ri].weight.get())
                            : MakeIntLit(1u, prod.loc);
        ExprPtr cond =
            std::make_unique<Expr>(Expr{.node = BinaryExpr{.op = BinaryOp::kGt,
                                                           .lhs = std::move(wexpr),
                                                           .rhs = MakeIntLit(0u, prod.loc)},
                                        .loc = prod.loc});
        chain = std::make_unique<Stmt>(Stmt{.node = IfStmt{.cond = std::move(cond),
                                                           .then_branch = std::move(rbody),
                                                           .else_branch = std::move(chain)},
                                            .loc = prod.loc});
      }
      pblk.stmts.push_back(std::move(chain));
    }
    return std::make_unique<Stmt>(Stmt{.node = std::move(pblk), .loc = prod.loc});
  };

  BlockStmt outer;
  DataType int_dt;
  int_dt.kind = BaseTypeKind::kInt;
  int_dt.is_signed = true;
  outer.local_vars.push_back(VarDecl{.type = std::move(int_dt),
                                     .name = abort_var,
                                     .init = MakeIntLit(0u, loc),
                                     .is_automatic = true,
                                     .loc = loc});
  std::vector<ExprPtr> empty_args;
  SV_ASSIGN_OR_RETURN(StmtPtr root_stmt, expand_prod(start_prod, empty_args, 0u, expand_prod));
  outer.stmts.push_back(std::move(root_stmt));
  return MakeStmt(std::move(outer), start);
}

namespace {

bool IsStrengthToken(const Token& tok) noexcept {
  if (tok.Is(TokenKind::kKwSupply0) || tok.Is(TokenKind::kKwSupply1)) {
    return true;
  }
  if (!tok.Is(TokenKind::kIdent)) {
    return false;
  }
  const std::string_view s = tok.text;
  return s == "strong0" || s == "strong1" || s == "pull0" || s == "pull1" || s == "weak0" ||
         s == "weak1" || s == "highz0" || s == "highz1" || s == "small" || s == "medium" ||
         s == "large";
}

bool IsSwitchOrPullKw(std::string_view s) noexcept {
  return s == "pullup" || s == "pulldown" || s == "tran" || s == "rtran" || s == "tranif0" ||
         s == "tranif1" || s == "rtranif0" || s == "rtranif1" || s == "nmos" || s == "pmos" ||
         s == "rnmos" || s == "rpmos" || s == "cmos" || s == "rcmos";
}

}  // namespace

bool Parser::IsDriveStrengthAhead() const noexcept {
  if (!Check(TokenKind::kLParen) || !IsStrengthToken(Peek(1))) {
    return false;
  }
  if (Peek(2).Is(TokenKind::kRParen)) {
    return true;
  }
  return Peek(2).Is(TokenKind::kComma) && IsStrengthToken(Peek(3)) &&
         Peek(4).Is(TokenKind::kRParen);
}

Status Parser::TryParseStrength(DriveStrengthSpec& drive_out, ChargeStrength& charge_out) {
  if (!IsDriveStrengthAhead()) {
    return OkStatus();
  }
  const SourceLoc sloc = Advance().loc;  // '('
  auto classify_drive = [](const Token& tok) noexcept -> DriveStrength {
    if (tok.Is(TokenKind::kKwSupply0))
      return DriveStrength::kSupply0;
    if (tok.Is(TokenKind::kKwSupply1))
      return DriveStrength::kSupply1;
    const std::string_view s = tok.text;
    if (s == "strong0")
      return DriveStrength::kStrong0;
    if (s == "pull0")
      return DriveStrength::kPull0;
    if (s == "weak0")
      return DriveStrength::kWeak0;
    if (s == "highz0")
      return DriveStrength::kHighz0;
    if (s == "strong1")
      return DriveStrength::kStrong1;
    if (s == "pull1")
      return DriveStrength::kPull1;
    if (s == "weak1")
      return DriveStrength::kWeak1;
    if (s == "highz1")
      return DriveStrength::kHighz1;
    return DriveStrength::kNone;
  };
  auto is_s0 = [](DriveStrength ds) noexcept -> bool {
    return ds == DriveStrength::kSupply0 || ds == DriveStrength::kStrong0 ||
           ds == DriveStrength::kPull0 || ds == DriveStrength::kWeak0 ||
           ds == DriveStrength::kHighz0;
  };
  auto classify_charge = [](const Token& tok) noexcept -> ChargeStrength {
    if (tok.text == "small")
      return ChargeStrength::kSmall;
    if (tok.text == "medium")
      return ChargeStrength::kMedium;
    if (tok.text == "large")
      return ChargeStrength::kLarge;
    return ChargeStrength::kNone;
  };

  const Token t1 = Advance();
  if (const ChargeStrength cs = classify_charge(t1); cs != ChargeStrength::kNone) {
    charge_out = cs;
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')' after charge strength"));
    return OkStatus();
  }
  const DriveStrength d1 = classify_drive(t1);
  if (d1 != DriveStrength::kNone) {
    if (is_s0(d1)) {
      drive_out.strength0 = d1;
    } else {
      drive_out.strength1 = d1;
    }
  }
  if (Match(TokenKind::kComma)) {
    const Token t2 = Advance();
    const DriveStrength d2 = classify_drive(t2);
    if (d1 != DriveStrength::kNone && d2 != DriveStrength::kNone) {
      if (is_s0(d1) == is_s0(d2)) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile,
            sv::Format("drive strength pair '({}, {})' must specify one 0-strength and one "
                       "1-strength (IEEE 1800-2023 §28.11)",
                       t1.text, t2.text),
            sloc));
      }
      if ((d1 == DriveStrength::kHighz0 && d2 == DriveStrength::kHighz1) ||
          (d1 == DriveStrength::kHighz1 && d2 == DriveStrength::kHighz0)) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile,
            "drive strength pair cannot specify both 'highz0' and 'highz1' (IEEE 1800-2023 §28.11)",
            sloc));
      }
      if (is_s0(d2)) {
        drive_out.strength0 = d2;
      } else {
        drive_out.strength1 = d2;
      }
    }
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')' after drive strength"));
  return OkStatus();
}

bool Parser::IsSwitchOrPullPrimitiveAhead() const noexcept {
  if (!Check(TokenKind::kIdent) || !IsSwitchOrPullKw(Peek().text)) {
    return false;
  }
  const TokenKind k1 = Peek(1).kind;
  return k1 == TokenKind::kLParen || k1 == TokenKind::kHash || k1 == TokenKind::kIdent;
}

Status Parser::ParseSwitchOrPullInstDecl(std::vector<ModuleItem>& items) {
  const Token kw = Advance();  // primitive keyword
  GateKind gk = GateKind::kSwitchUni;
  if (kw.text == "pullup" || kw.text == "pulldown") {
    gk = GateKind::kPull;
  } else if (kw.text == "tran" || kw.text == "tranif0" || kw.text == "tranif1" ||
             kw.text == "rtran" || kw.text == "rtranif0" || kw.text == "rtranif1") {
    gk = GateKind::kSwitchBidi;
  }
  DriveStrengthSpec drive_str{};
  ChargeStrength ignored_charge = ChargeStrength::kNone;
  SV_RETURN_IF_ERROR(TryParseStrength(drive_str, ignored_charge));
  if (Match(TokenKind::kHash)) {
    SV_ASSIGN_OR_RETURN(ExprPtr ignored_delay, ParseDelayExpr());
    (void)ignored_delay;
  }
  do {
    GateInstDecl g;
    g.kind = gk;
    g.drive_strength = drive_str;
    g.primitive_kw = kw.text;
    g.loc = kw.loc;
    if (Check(TokenKind::kIdent)) {
      g.inst_name = Advance().text;
    }
    if (Check(TokenKind::kLBracket)) {
      SV_ASSIGN_OR_RETURN(RangeDim r, ParseSingleDim());
      g.array_range = std::move(r);
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    if (!Check(TokenKind::kRParen)) {
      do {
        if (!Check(TokenKind::kComma) && !Check(TokenKind::kRParen)) {
          SV_ASSIGN_OR_RETURN(ExprPtr term, ParseExpr());
          g.terminals.push_back(std::move(term));
        }
      } while (Match(TokenKind::kComma));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    items.push_back(ModuleItem{.node = std::move(g), .loc = kw.loc});
  } while (Match(TokenKind::kComma));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return OkStatus();
}

Status Parser::ParseGenerateCase(std::vector<ModuleItem>& items) {
  const SourceLoc loc = Advance().loc;  // 'case' | 'casex' | 'casez'
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
  SV_ASSIGN_OR_RETURN(ExprPtr selector, ParseExpr());
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));

  struct GenCaseArm {
    std::vector<ExprPtr> patterns;
    std::string label;
    std::vector<ModuleItem> body;
    SourceLoc arm_loc = SourceLoc::Unknown();
  };
  std::vector<GenCaseArm> arms;
  std::string default_label;
  std::vector<ModuleItem> default_items;
  bool has_default = false;

  while (!AtEof() && !Check(TokenKind::kKwEndcase)) {
    if (Match(TokenKind::kKwDefault)) {
      (void)Match(TokenKind::kColon);
      has_default = true;
      SV_RETURN_IF_ERROR(ParseGenerateBlockItems(default_items, default_label));
    } else {
      GenCaseArm arm;
      arm.arm_loc = Peek().loc;
      do {
        SV_ASSIGN_OR_RETURN(ExprPtr pat, ParseExpr());
        arm.patterns.push_back(std::move(pat));
      } while (Match(TokenKind::kComma));
      SV_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':'"));
      SV_RETURN_IF_ERROR(ParseGenerateBlockItems(arm.body, arm.label));
      arms.push_back(std::move(arm));
    }
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kKwEndcase, "'endcase'"));

  if (arms.empty()) {
    if (has_default) {
      GenerateIfDecl gif;
      gif.cond = MakeIntLit(1u, loc);
      gif.then_label = std::move(default_label);
      gif.then_items = std::move(default_items);
      gif.loc = loc;
      items.push_back(ModuleItem{.node = std::move(gif), .loc = loc});
    }
    return OkStatus();
  }

  // Lower generate `case` into a nested `GenerateIfDecl` chain using `===` comparisons so
  // elaboration, RTL lowering, and lint handle generate scoping and labels uniformly.
  std::vector<ModuleItem> tail_else = std::move(default_items);
  std::string tail_else_label = std::move(default_label);
  for (size_t i = arms.size(); i-- > 0;) {
    GenCaseArm& arm = arms[i];
    ExprPtr cond;
    for (ExprPtr& pat : arm.patterns) {
      ExprPtr eq = std::make_unique<Expr>(Expr{
          .node = BinaryExpr{.op = BinaryOp::kCaseEq,
                             .lhs = CloneExprSimple(selector.get()),
                             .rhs = std::move(pat)},
          .loc = arm.arm_loc,
      });
      if (cond == nullptr) {
        cond = std::move(eq);
      } else {
        cond = std::make_unique<Expr>(Expr{
            .node =
                BinaryExpr{.op = BinaryOp::kLogOr, .lhs = std::move(cond), .rhs = std::move(eq)},
            .loc = arm.arm_loc,
        });
      }
    }
    GenerateIfDecl gif;
    gif.cond = std::move(cond);
    gif.then_label = std::move(arm.label);
    gif.then_items = std::move(arm.body);
    gif.else_label = std::move(tail_else_label);
    gif.else_items = std::move(tail_else);
    gif.loc = arm.arm_loc;
    tail_else.clear();
    tail_else_label.clear();
    if (i == 0) {
      items.push_back(ModuleItem{.node = std::move(gif), .loc = loc});
    } else {
      tail_else.push_back(ModuleItem{.node = std::move(gif), .loc = arm.arm_loc});
    }
  }
  return OkStatus();
}

namespace {

bool FormatDefparamPath(const Expr* e, std::string& out) {
  if (e == nullptr) {
    return false;
  }
  if (const auto* id = std::get_if<IdentExpr>(&e->node); id != nullptr) {
    if (!id->package_scope.empty()) {
      out.append(id->package_scope.c_str(), id->package_scope.size());
      out.append("::");
    }
    out.append(id->name);
    return !id->name.empty();
  }
  if (const auto* mem = std::get_if<MemberExpr>(&e->node); mem != nullptr) {
    if (!FormatDefparamPath(mem->base.get(), out)) {
      return false;
    }
    out.push_back('.');
    out.append(mem->member);
    return !mem->member.empty();
  }
  if (const auto* idx = std::get_if<IndexExpr>(&e->node); idx != nullptr) {
    if (!FormatDefparamPath(idx->base.get(), out)) {
      return false;
    }
    out.push_back('[');
    if (idx->index != nullptr) {
      if (const auto* lit = std::get_if<IntLiteralExpr>(&idx->index->node); lit != nullptr) {
        out.append(lit->raw);
      } else if (const auto* sub_id = std::get_if<IdentExpr>(&idx->index->node);
                 sub_id != nullptr) {
        out.append(sub_id->name);
      } else {
        out.push_back('?');
      }
    }
    out.push_back(']');
    return true;
  }
  return false;
}

}  // namespace

Status Parser::ParseDefparamDecl(std::vector<ModuleItem>& items) {
  SV_RETURN_IF_ERROR(
      RequireFeature(LrmFeature::kSv2005Defparam, "'defparam' statement", Peek().loc));
  const SourceLoc kw_loc = Advance().loc;  // 'defparam'
  DefparamDecl decl;
  decl.loc = kw_loc;
  do {
    const SourceLoc ov_loc = Peek().loc;
    SV_ASSIGN_OR_RETURN(ExprPtr lhs, ParsePrimaryAndPostfix());
    std::string target_path;
    if (!FormatDefparamPath(lhs.get(), target_path)) {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile, "expected hierarchical parameter path in defparam", ov_loc));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'=' in defparam"));
    SV_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
    decl.overrides.push_back(DefparamOverride{
        .target_path = std::move(target_path),
        .value = std::move(rhs),
        .loc = ov_loc,
    });
  } while (Match(TokenKind::kComma));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  items.push_back(ModuleItem{.node = std::move(decl), .loc = kw_loc});
  return OkStatus();
}

Result<ConfigDecl> Parser::ParseConfigDecl() {
  const SourceLoc kw_loc = Advance().loc;  // 'config'
  SV_ASSIGN_OR_RETURN(std::string cname, ExpectIdent("config name"));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  ConfigDecl cfg;
  cfg.name = std::move(cname);
  cfg.loc = kw_loc;

  auto parse_liblist_clause = [&](std::vector<std::string>& out_libs) -> Status {
    Advance();  // 'liblist'
    while (!AtEof() && !Check(TokenKind::kSemicolon)) {
      SV_ASSIGN_OR_RETURN(std::string lib, ExpectIdent("library name in liblist"));
      out_libs.push_back(std::move(lib));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';' after liblist clause"));
    return OkStatus();
  };

  auto parse_use_clause = [&](ConfigRuleDecl& rule) -> Status {
    Advance();  // 'use'
    if (Check(TokenKind::kIdent)) {
      std::string first = Advance().text;
      if (Match(TokenKind::kDot)) {
        SV_ASSIGN_OR_RETURN(std::string cell, ExpectIdent("cell name in use clause"));
        rule.use_lib = std::move(first);
        rule.use_cell = std::move(cell);
      } else {
        rule.use_cell = std::move(first);
      }
    }
    if (Match(TokenKind::kHash)) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      std::vector<NamedConn> ignored_overrides;
      if (!Check(TokenKind::kRParen)) {
        SV_RETURN_IF_ERROR(ParseConnList(ignored_overrides));
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    if (Match(TokenKind::kColon)) {
      if (CheckIdentKw("config")) {
        Advance();
      }
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';' after use clause"));
    return OkStatus();
  };

  while (!AtEof() && !CheckIdentKw("endconfig")) {
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    if (Check(TokenKind::kKwLocalparam)) {
      std::vector<ModuleItem> ignored_params;
      SV_RETURN_IF_ERROR(ParseParamStmt(ignored_params));
      continue;
    }
    if (CheckIdentKw("design")) {
      Advance();  // 'design'
      while (!AtEof() && !Check(TokenKind::kSemicolon)) {
        SV_ASSIGN_OR_RETURN(std::string first, ExpectIdent("design cell or library name"));
        if (Match(TokenKind::kDot)) {
          SV_ASSIGN_OR_RETURN(std::string cell, ExpectIdent("design cell name"));
          cfg.design_cells.emplace_back(std::move(first), std::move(cell));
        } else {
          cfg.design_cells.emplace_back(std::string{}, std::move(first));
        }
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';' after design statement"));
      continue;
    }
    if (Check(TokenKind::kKwDefault)) {
      const SourceLoc rloc = Advance().loc;
      if (!CheckIdentKw("liblist")) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, "expected 'liblist' after 'default' in config", Peek().loc));
      }
      ConfigRuleDecl rule;
      rule.kind = ConfigRuleDecl::Kind::kDefaultLiblist;
      rule.loc = rloc;
      SV_RETURN_IF_ERROR(parse_liblist_clause(rule.liblist));
      cfg.rules.push_back(std::move(rule));
      continue;
    }
    if (CheckIdentKw("instance")) {
      const SourceLoc rloc = Advance().loc;
      SV_ASSIGN_OR_RETURN(std::string target, ExpectIdent("instance name in config rule"));
      while (true) {
        if (Match(TokenKind::kLBracket)) {
          target.push_back('[');
          while (!AtEof() && !Check(TokenKind::kRBracket)) {
            target += Advance().text;
          }
          SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']' in instance path"));
          target.push_back(']');
        } else if (Match(TokenKind::kDot)) {
          SV_ASSIGN_OR_RETURN(std::string seg, ExpectIdent("instance path segment"));
          target.push_back('.');
          target += seg;
        } else {
          break;
        }
      }
      ConfigRuleDecl rule;
      rule.target = std::move(target);
      rule.loc = rloc;
      if (CheckIdentKw("liblist")) {
        rule.kind = ConfigRuleDecl::Kind::kInstanceLiblist;
        SV_RETURN_IF_ERROR(parse_liblist_clause(rule.liblist));
      } else if (CheckIdentKw("use")) {
        rule.kind = ConfigRuleDecl::Kind::kInstanceUse;
        SV_RETURN_IF_ERROR(parse_use_clause(rule));
      } else {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile,
                        sv::Format("expected 'liblist' or 'use' in config instance rule, got '{}'",
                                   Peek().text),
                        Peek().loc));
      }
      cfg.rules.push_back(std::move(rule));
      continue;
    }
    if (CheckIdentKw("cell")) {
      const SourceLoc rloc = Advance().loc;
      SV_ASSIGN_OR_RETURN(std::string target, ExpectIdent("cell or library name in config rule"));
      if (Match(TokenKind::kDot)) {
        SV_ASSIGN_OR_RETURN(std::string cell, ExpectIdent("cell name in config rule"));
        target.push_back('.');
        target += cell;
      }
      ConfigRuleDecl rule;
      rule.target = std::move(target);
      rule.loc = rloc;
      if (CheckIdentKw("liblist")) {
        rule.kind = ConfigRuleDecl::Kind::kCellLiblist;
        SV_RETURN_IF_ERROR(parse_liblist_clause(rule.liblist));
      } else if (CheckIdentKw("use")) {
        rule.kind = ConfigRuleDecl::Kind::kCellUse;
        SV_RETURN_IF_ERROR(parse_use_clause(rule));
      } else {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile,
            sv::Format("expected 'liblist' or 'use' in config cell rule, got '{}'", Peek().text),
            Peek().loc));
      }
      cfg.rules.push_back(std::move(rule));
      continue;
    }
    return std::unexpected(Error::Make(
        ErrorCode::kCompile, sv::Format("unexpected token '{}' in config declaration", Peek().text),
        Peek().loc));
  }
  if (!CheckIdentKw("endconfig")) {
    return std::unexpected(Error::Make(ErrorCode::kCompile, "expected 'endconfig'", Peek().loc));
  }
  Advance();  // 'endconfig'
  ConsumeOptionalEndLabel();
  return cfg;
}

}  // namespace sv::syntax::detail
