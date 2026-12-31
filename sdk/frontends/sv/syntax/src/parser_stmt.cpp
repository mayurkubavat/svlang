/// @file
/// @brief Procedural statement parser (`begin/end`, `if`, `case`, loops, `fork/join`, assignments,
/// event controls).
///
/// Invariant: part of `sv::syntax::detail::Parser`.

#include <algorithm>
#include <cstdlib>

#include "parser_internal.hpp"
#include "sv/base/format.hpp"

namespace sv::syntax::detail {

Result<StmtPtr> Parser::ParseStmt() {
  SV_RETURN_IF_ERROR(CheckUnsupportedGuard());
  const SpanAnchor start = MarkSpan();
  const Token& t = Peek();
  const SourceLoc loc = t.loc;

  // Empty statement `;`
  if (Match(TokenKind::kSemicolon)) {
    return MakeStmt(EmptyStmt{}, start);
  }

  // IEEE 1800-2023 §9.3.5 statement label prefix `label : stmt` (`name: begin`, `name: fork`, ...).
  if (t.Is(TokenKind::kIdent) && Peek(1).Is(TokenKind::kColon)) {
    const std::string stmt_label = Advance().text;
    Advance();  // ':'
    SV_ASSIGN_OR_RETURN(StmtPtr labeled, ParseStmt());
    if (auto* blk = std::get_if<BlockStmt>(&labeled->node); blk != nullptr && blk->label.empty()) {
      blk->label = stmt_label;
    } else if (auto* fk = std::get_if<ForkStmt>(&labeled->node);
               fk != nullptr && fk->label.empty()) {
      fk->label = stmt_label;
    } else if (auto* ia = std::get_if<ImmediateAssertStmt>(&labeled->node);
               ia != nullptr && ia->label.empty()) {
      ia->label = stmt_label;
    }
    labeled->span = SpanFrom(start);
    labeled->loc = labeled->span.start;
    return labeled;
  }

  // IEEE 1800-2023 §18.16 `randcase` & §18.17 `randsequence` statements.
  if (CheckIdentKw("randcase")) {
    return ParseRandcaseStmt(start);
  }
  if (CheckIdentKw("randsequence")) {
    return ParseRandsequenceStmt(start);
  }

  // IEEE 1800-2023 §15.5.4 `wait_order (e1, e2, ...) action_stmt [else else_stmt]`.
  if (CheckIdentKw("wait_order") && Peek(1).Is(TokenKind::kLParen)) {
    Advance();  // 'wait_order'
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'wait_order'"));
    WaitOrderStmt wo;
    if (!Check(TokenKind::kRParen)) {
      do {
        SV_ASSIGN_OR_RETURN(ExprPtr ev, ParseExpr());
        wo.events.push_back(std::move(ev));
      } while (Match(TokenKind::kComma));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    if (!Check(TokenKind::kSemicolon) && !Check(TokenKind::kKwElse)) {
      SV_ASSIGN_OR_RETURN(wo.pass_stmt, ParseStmt());
    } else {
      (void)Match(TokenKind::kSemicolon);
    }
    if (Match(TokenKind::kKwElse)) {
      SV_ASSIGN_OR_RETURN(wo.fail_stmt, ParseStmt());
    }
    return MakeStmt(std::move(wo), start);
  }

  // IEEE 1800-2023 §16.17 procedural `expect (property_spec) [pass_stmt] [else fail_stmt]`.
  if (CheckIdentKw("expect") && Peek(1).Is(TokenKind::kLParen)) {
    Advance();  // 'expect'
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'expect'"));
    SV_ASSIGN_OR_RETURN(SvaPropertyExpr prop_expr, ParseSvaPropertyExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    ExpectStmt exp;
    exp.prop = std::make_unique<SvaPropertyExpr>(std::move(prop_expr));
    if (!Check(TokenKind::kSemicolon) && !Check(TokenKind::kKwElse)) {
      SV_ASSIGN_OR_RETURN(exp.pass_stmt, ParseStmt());
    } else {
      (void)Match(TokenKind::kSemicolon);
    }
    if (Match(TokenKind::kKwElse)) {
      SV_ASSIGN_OR_RETURN(exp.fail_stmt, ParseStmt());
    }
    return MakeStmt(std::move(exp), start);
  }

  // `begin [: label] ... end`
  if (Match(TokenKind::kKwBegin)) {
    BlockStmt blk;
    if (Match(TokenKind::kColon)) {
      SV_ASSIGN_OR_RETURN(blk.label, ExpectIdent("block label"));
    }
    while (!AtEof() && !Check(TokenKind::kKwEnd)) {
      if (auto g = CheckUnsupportedGuard(); !g.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(g).error());
        }
        RecordError(g.error());
        Synchronize(SyncScope::kStmtBlock);
        if (Check(TokenKind::kKwEndmodule) || Check(TokenKind::kKwEndfunction) ||
            Check(TokenKind::kKwEndtask) || Check(TokenKind::kKwEndclass) ||
            Check(TokenKind::kKwEndpackage)) {
          break;
        }
        continue;
      }
      if (Check(TokenKind::kKwParameter) || Check(TokenKind::kKwLocalparam)) {
        std::vector<ModuleItem> tmp_items;
        if (auto pst = ParseParamStmt(tmp_items); !pst.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(pst).error());
          }
          RecordError(pst.error());
          Synchronize(SyncScope::kStmtBlock);
        } else {
          for (ModuleItem& mi : tmp_items) {
            if (auto* pd = std::get_if<ParamDecl>(&mi.node); pd != nullptr) {
              if (pd->is_type_param) {
                blk.local_typedefs.push_back(std::make_unique<TypedefDecl>(TypedefDecl{
                    .type = std::move(pd->type), .name = std::move(pd->name), .loc = pd->loc}));
              } else {
                blk.local_vars.push_back(VarDecl{
                    .type = std::move(pd->type),
                    .name = std::move(pd->name),
                    .unpacked_dims = std::move(pd->unpacked_dims),
                    .init = std::move(pd->default_value),
                    .is_static = true,
                    .is_const = true,
                    .is_localparam = true,
                    .loc = pd->loc,
                    .span = SourceSpan{.start = pd->loc, .end = pd->loc},
                });
              }
            }
          }
        }
        continue;
      }
      if (Check(TokenKind::kKwImport)) {
        std::vector<ModuleItem> tmp_items;
        if (auto ist = ParseImportDecl(tmp_items); !ist.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(ist).error());
          }
          RecordError(ist.error());
          Synchronize(SyncScope::kStmtBlock);
        } else {
          for (ModuleItem& mi : tmp_items) {
            if (auto* imp = std::get_if<ImportDecl>(&mi.node); imp != nullptr) {
              blk.local_imports.push_back(std::move(*imp));
            }
          }
        }
        continue;
      }
      if (Check(TokenKind::kKwTypedef)) {
        if (auto td = ParseSingleTypedef(); !td.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(td).error());
          }
          RecordError(td.error());
          Synchronize(SyncScope::kStmtBlock);
        } else {
          blk.local_typedefs.push_back(std::make_unique<TypedefDecl>(std::move(*td)));
        }
        continue;
      }
      if (LooksLikeLocalVarDecl()) {
        if (auto vst = ParseLocalVarDeclList(blk.local_vars); !vst.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(vst).error());
          }
          RecordError(vst.error());
          Synchronize(SyncScope::kStmtBlock);
          if (Check(TokenKind::kKwEndmodule) || Check(TokenKind::kKwEndfunction) ||
              Check(TokenKind::kKwEndtask) || Check(TokenKind::kKwEndclass) ||
              Check(TokenKind::kKwEndpackage)) {
            break;
          }
        }
        continue;
      }
      auto s = ParseStmt();
      if (!s.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(s).error());
        }
        RecordError(s.error());
        Synchronize(SyncScope::kStmtBlock);
        if (Check(TokenKind::kKwEndmodule) || Check(TokenKind::kKwEndfunction) ||
            Check(TokenKind::kKwEndtask) || Check(TokenKind::kKwEndclass) ||
            Check(TokenKind::kKwEndpackage)) {
          break;
        }
        continue;
      }
      blk.stmts.push_back(std::move(*s));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kKwEnd, "'end'"));
    ConsumeOptionalEndLabel();
    return MakeStmt(std::move(blk), start);
  }

  // `fork [: label] ... join | join_any | join_none`
  if (Match(TokenKind::kKwFork)) {
    ForkStmt fk;
    if (Match(TokenKind::kColon)) {
      SV_ASSIGN_OR_RETURN(fk.label, ExpectIdent("fork label"));
    }
    std::vector<VarDecl> fork_locals;
    while (!AtEof() && !Check(TokenKind::kKwJoin) && !Check(TokenKind::kKwJoinAny) &&
           !Check(TokenKind::kKwJoinNone)) {
      if (Check(TokenKind::kKwParameter) || Check(TokenKind::kKwLocalparam)) {
        std::vector<ModuleItem> tmp_items;
        SV_RETURN_IF_ERROR(ParseParamStmt(tmp_items));
        for (ModuleItem& mi : tmp_items) {
          if (auto* pd = std::get_if<ParamDecl>(&mi.node); pd != nullptr && !pd->is_type_param) {
            fork_locals.push_back(VarDecl{
                .type = std::move(pd->type),
                .name = std::move(pd->name),
                .unpacked_dims = std::move(pd->unpacked_dims),
                .init = std::move(pd->default_value),
                .is_static = true,
                .is_const = true,
                .is_localparam = true,
                .loc = pd->loc,
                .span = SourceSpan{.start = pd->loc, .end = pd->loc},
            });
          }
        }
        continue;
      }
      if (Check(TokenKind::kKwImport)) {
        std::vector<ModuleItem> tmp_items;
        SV_RETURN_IF_ERROR(ParseImportDecl(tmp_items));
        for (ModuleItem& mi : tmp_items) {
          if (auto* imp = std::get_if<ImportDecl>(&mi.node); imp != nullptr) {
            fk.local_imports.push_back(std::move(*imp));
          }
        }
        continue;
      }
      if (Check(TokenKind::kKwTypedef)) {
        SV_ASSIGN_OR_RETURN(TypedefDecl td, ParseSingleTypedef());
        (void)td;
        continue;
      }
      if (LooksLikeLocalVarDecl()) {
        SV_RETURN_IF_ERROR(ParseLocalVarDeclList(fork_locals));
        continue;
      }
      SV_ASSIGN_OR_RETURN(StmtPtr b, ParseStmt());
      fk.branches.push_back(std::move(b));
    }
    fk.locals = std::move(fork_locals);
    if (Match(TokenKind::kKwJoin)) {
      fk.join_kind = ForkJoinKind::kJoin;
    } else if (Match(TokenKind::kKwJoinAny)) {
      fk.join_kind = ForkJoinKind::kJoinAny;
    } else if (Match(TokenKind::kKwJoinNone)) {
      fk.join_kind = ForkJoinKind::kJoinNone;
    } else {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile, "expected 'join', 'join_any', or 'join_none'", Peek().loc));
    }
    ConsumeOptionalEndLabel();
    return MakeStmt(std::move(fk), start);
  }

  // Optional `unique` / `unique0` / `priority` prefix on `if` / `case` (IEEE 1800-2023 §12.5.3).
  CaseQualifier case_qual = CaseQualifier::kNone;
  if (Check(TokenKind::kKwUnique)) {
    case_qual = CaseQualifier::kUnique;
    Advance();
  } else if (Check(TokenKind::kKwUnique0)) {
    SV_RETURN_IF_ERROR(
        RequireFeature(LrmFeature::kSv2009Unique0, "'unique0' qualifier", Peek().loc));
    case_qual = CaseQualifier::kUnique0;
    Advance();
  } else if (Check(TokenKind::kKwPriority)) {
    case_qual = CaseQualifier::kPriority;
    Advance();
  }

  // `if (cond) stmt [else stmt]`
  if (Match(TokenKind::kKwIf)) {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SV_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SV_ASSIGN_OR_RETURN(StmtPtr then_b, ParseStmt());
    StmtPtr else_b;
    if (Match(TokenKind::kKwElse)) {
      SV_ASSIGN_OR_RETURN(else_b, ParseStmt());
    }
    return MakeStmt(IfStmt{.qualifier = case_qual,
                           .cond = std::move(cond),
                           .then_branch = std::move(then_b),
                           .else_branch = std::move(else_b)},
                    start);
  }

  // `case` / `casex` / `casez` [inside | matches]
  if (Check(TokenKind::kKwCase) || Check(TokenKind::kKwCasex) || Check(TokenKind::kKwCasez)) {
    const Token ckw = Advance();
    CaseStmt cs;
    cs.qualifier = case_qual;
    if (ckw.Is(TokenKind::kKwCasex)) {
      cs.kind = CaseKind::kCasex;
    } else if (ckw.Is(TokenKind::kKwCasez)) {
      cs.kind = CaseKind::kCasez;
    } else {
      cs.kind = CaseKind::kCase;
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SV_ASSIGN_OR_RETURN(cs.selector, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    if (Match(TokenKind::kKwInside)) {
      cs.kind = CaseKind::kCaseInside;
    } else if (Match(TokenKind::kKwMatches)) {
      cs.kind = CaseKind::kCaseMatches;
    }
    while (!AtEof() && !Check(TokenKind::kKwEndcase)) {
      CaseItem item;
      if (Match(TokenKind::kKwDefault)) {
        item.is_default = true;
        (void)Match(TokenKind::kColon);
      } else {
        do {
          if (cs.kind == CaseKind::kCaseMatches && Check(TokenKind::kKwTagged)) {
            SV_ASSIGN_OR_RETURN(ExprPtr pat, ParseMatchesExpr(nullptr, MarkSpan()));
            item.patterns.push_back(std::move(pat));
          } else if (cs.kind == CaseKind::kCaseInside && Check(TokenKind::kLBracket)) {
            const SpanAnchor rstart = MarkSpan();
            Advance();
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
            InsideExpr ie;
            ie.ranges.push_back(InsideRange{.low = std::move(lo),
                                            .high = std::move(hi),
                                            .is_tol_plus_minus = tol_pm,
                                            .is_tol_plus_pct = tol_pct});
            item.patterns.push_back(MakeExpr(std::move(ie), rstart));
          } else {
            SV_ASSIGN_OR_RETURN(ExprPtr pat, ParseExpr());
            item.patterns.push_back(std::move(pat));
          }
        } while (Match(TokenKind::kComma));
        SV_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':'"));
      }
      SV_ASSIGN_OR_RETURN(item.body, ParseStmt());
      cs.items.push_back(std::move(item));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kKwEndcase, "'endcase'"));
    return MakeStmt(std::move(cs), start);
  }

  // `for (init; cond; step) body`
  if (Match(TokenKind::kKwFor)) {
    return ParseForStmt(start);
  }

  // `foreach (arr[i, j]) body` (supports `this.arr[i]`, `pkg::arr[i]`, `a[i][j].b[k]`)
  if (Match(TokenKind::kKwForeach)) {
    ForeachStmt fe;
    SV_RETURN_IF_ERROR(ParseForeachHeader(fe.array_expr, fe.loop_vars));
    SV_ASSIGN_OR_RETURN(fe.body, ParseStmt());
    return MakeStmt(std::move(fe), start);
  }

  // `while (cond) body`
  if (Match(TokenKind::kKwWhile)) {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SV_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SV_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return MakeStmt(
        WhileStmt{.is_do_while = false, .cond = std::move(cond), .body = std::move(body)}, start);
  }

  // `do body while (cond);`
  if (Match(TokenKind::kKwDo)) {
    SV_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kKwWhile, "'while'"));
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SV_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return MakeStmt(
        WhileStmt{.is_do_while = true, .cond = std::move(cond), .body = std::move(body)}, start);
  }

  // `repeat (count) body`
  if (Match(TokenKind::kKwRepeat)) {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SV_ASSIGN_OR_RETURN(ExprPtr count, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SV_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return MakeStmt(RepeatStmt{.count = std::move(count), .body = std::move(body)}, start);
  }

  // `forever body`
  if (Match(TokenKind::kKwForever)) {
    SV_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return MakeStmt(ForeverStmt{.body = std::move(body)}, start);
  }

  // `#delay stmt`
  if (Match(TokenKind::kHash)) {
    SV_ASSIGN_OR_RETURN(ExprPtr delay, ParseDelayExpr());
    SV_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return MakeStmt(DelayStmt{.delay = std::move(delay), .body = std::move(body)}, start);
  }

  // `##cycles stmt`
  if (Match(TokenKind::kDoubleHash)) {
    SV_ASSIGN_OR_RETURN(ExprPtr cycles, ParseDelayExpr());
    SV_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return MakeStmt(CycleDelayStmt{.cycles = std::move(cycles), .body = std::move(body)}, start);
  }

  // `@(event) stmt` or `@* stmt`
  if (Match(TokenKind::kAt)) {
    SV_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
    SV_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return MakeStmt(EventCtrlStmt{.control = std::move(ev), .body = std::move(body)}, start);
  }

  // `wait fork;` or `wait (cond) stmt`
  if (Match(TokenKind::kKwWait)) {
    if (Match(TokenKind::kKwFork)) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      return MakeStmt(WaitStmt{.is_wait_fork = true, .cond = nullptr, .body = nullptr}, start);
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SV_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    SV_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
    return MakeStmt(
        WaitStmt{.is_wait_fork = false, .cond = std::move(cond), .body = std::move(body)}, start);
  }

  // `disable fork;` or `disable block_name;`
  if (Match(TokenKind::kKwDisable)) {
    if (Match(TokenKind::kKwFork)) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      return MakeStmt(DisableStmt{.is_disable_fork = true, .target_block = {}}, start);
    }
    SV_ASSIGN_OR_RETURN(std::string target, ExpectIdent("disable target"));
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return MakeStmt(DisableStmt{.is_disable_fork = false, .target_block = std::move(target)},
                    start);
  }

  // `-> ev;` or `->> [#delay] ev;` (IEEE 1800-2023 §15.5.1)
  if (Check(TokenKind::kArrow) || Check(TokenKind::kDoubleArrow)) {
    const bool nb = Advance().Is(TokenKind::kDoubleArrow);
    ExprPtr delay;
    if (nb && Match(TokenKind::kHash)) {
      SV_ASSIGN_OR_RETURN(delay, ParseDelayExpr());
    }
    SV_ASSIGN_OR_RETURN(ExprPtr ev, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return MakeStmt(
        TriggerStmt{.non_blocking = nb, .delay = std::move(delay), .event_expr = std::move(ev)},
        start);
  }

  // `force` / `release` / procedural `assign` / `deassign`
  if (Check(TokenKind::kKwForce) || Check(TokenKind::kKwRelease) || Check(TokenKind::kKwAssign) ||
      Check(TokenKind::kKwDeassign)) {
    const Token fkw = Advance();
    ForceReleaseStmt fr;
    if (fkw.Is(TokenKind::kKwForce))
      fr.kind = ForceReleaseStmt::Kind::kForce;
    else if (fkw.Is(TokenKind::kKwRelease))
      fr.kind = ForceReleaseStmt::Kind::kRelease;
    else if (fkw.Is(TokenKind::kKwAssign))
      fr.kind = ForceReleaseStmt::Kind::kAssign;
    else
      fr.kind = ForceReleaseStmt::Kind::kDeassign;

    SV_ASSIGN_OR_RETURN(fr.lhs, ParseExpr());
    if (fr.kind == ForceReleaseStmt::Kind::kForce || fr.kind == ForceReleaseStmt::Kind::kAssign) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'='"));
      SV_ASSIGN_OR_RETURN(fr.rhs, ParseExpr());
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return MakeStmt(std::move(fr), start);
  }

  // `return [expr];` / `break;` / `continue;`
  if (Match(TokenKind::kKwReturn)) {
    ExprPtr val;
    if (!Check(TokenKind::kSemicolon)) {
      SV_ASSIGN_OR_RETURN(val, ParseExpr());
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return MakeStmt(ReturnStmt{.value = std::move(val)}, start);
  }
  if (Match(TokenKind::kKwBreak)) {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return MakeStmt(BreakStmt{}, start);
  }
  if (Match(TokenKind::kKwContinue)) {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return MakeStmt(ContinueStmt{}, start);
  }

  // Optional label before immediate/deferred `assert` / `assume` / `cover`
  // (`lbl: assert [#0 | final] (c) ...;`)
  if (Check(TokenKind::kIdent) && Peek(1).Is(TokenKind::kColon) &&
      (Peek(2).Is(TokenKind::kKwAssert) || Peek(2).Is(TokenKind::kKwAssume) ||
       Peek(2).Is(TokenKind::kKwCover))) {
    const std::string lbl = Advance().text;
    Advance();  // ':'
    const Token akw = Advance();
    ImmediateAssertStmt ia;
    ia.label = lbl;
    if (akw.Is(TokenKind::kKwAssume))
      ia.kind = ImmediateAssertStmt::Kind::kAssume;
    else if (akw.Is(TokenKind::kKwCover))
      ia.kind = ImmediateAssertStmt::Kind::kCover;
    if (Match(TokenKind::kHash)) {
      SV_ASSIGN_OR_RETURN(Token ztok, Expect(TokenKind::kIntLiteral, "'0'"));
      (void)ztok;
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
      return MakeStmt(std::move(ia), start);
    }
    if (Match(TokenKind::kKwElse)) {
      SV_ASSIGN_OR_RETURN(ia.fail_stmt, ParseStmt());
    }
    return MakeStmt(std::move(ia), start);
  }

  // Procedural concurrent assertion (§16.14.6): `assert/assume/cover/restrict property (...)`
  // or `cover sequence (...)` inside a procedural block.
  if (((Check(TokenKind::kKwAssert) || Check(TokenKind::kKwAssume) || Check(TokenKind::kKwCover)) &&
       (Peek(1).Is(TokenKind::kKwProperty) ||
        (Check(TokenKind::kKwCover) && Peek(1).Is(TokenKind::kKwSequence)))) ||
      (CheckIdentKw("restrict") && Peek(1).Is(TokenKind::kKwProperty))) {
    Advance();  // 'assert' | 'assume' | 'cover' | 'restrict'
    const bool is_seq = Match(TokenKind::kKwSequence);
    if (!is_seq) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kKwProperty, "'property'"));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    if (is_seq) {
      if (Match(TokenKind::kAt)) {
        SV_ASSIGN_OR_RETURN(EventControl ev, ParseEventControl());
        (void)ev;
      }
      if (Check(TokenKind::kKwDisable) && Peek(1).Is(TokenKind::kKwIff)) {
        Advance();
        Advance();
        SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
        SV_ASSIGN_OR_RETURN(ExprPtr dis, ParseExpr());
        (void)dis;
        SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      }
      SV_ASSIGN_OR_RETURN(SvaSeqExprPtr s, ParseSvaSeqExpr());
      (void)s;
    } else {
      SV_ASSIGN_OR_RETURN(SvaPropertyExpr ignored_prop, ParseSvaPropertyExpr());
      (void)ignored_prop;
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    if (!Check(TokenKind::kSemicolon) && !Check(TokenKind::kKwElse)) {
      SV_ASSIGN_OR_RETURN(StmtPtr pass_s, ParseStmt());
      (void)pass_s;
    } else {
      (void)Match(TokenKind::kSemicolon);
    }
    if (Match(TokenKind::kKwElse)) {
      SV_ASSIGN_OR_RETURN(StmtPtr fail_s, ParseStmt());
      (void)fail_s;
    }
    return MakeStmt(EmptyStmt{}, start);
  }

  // Immediate or deferred (`#0` / `final`) `assert` / `assume` / `cover`
  if (Check(TokenKind::kKwAssert) || Check(TokenKind::kKwAssume) || Check(TokenKind::kKwCover)) {
    const Token akw = Advance();
    ImmediateAssertStmt ia;
    if (akw.Is(TokenKind::kKwAssume))
      ia.kind = ImmediateAssertStmt::Kind::kAssume;
    else if (akw.Is(TokenKind::kKwCover))
      ia.kind = ImmediateAssertStmt::Kind::kCover;
    if (Match(TokenKind::kHash)) {
      SV_ASSIGN_OR_RETURN(Token ztok, Expect(TokenKind::kIntLiteral, "'0'"));
      (void)ztok;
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
      return MakeStmt(std::move(ia), start);
    }
    if (Match(TokenKind::kKwElse)) {
      SV_ASSIGN_OR_RETURN(ia.fail_stmt, ParseStmt());
    }
    return MakeStmt(std::move(ia), start);
  }

  // IEEE 1800-2023 §17.3 procedural checker instantiation (`chk_type inst_name (port_conns);`).
  if (Check(TokenKind::kIdent) && LooksLikeModuleInst()) {
    std::vector<ModuleItem> tmp_items;
    SV_RETURN_IF_ERROR(ParseModuleInstDecl(tmp_items));
    if (!tmp_items.empty()) {
      if (auto* mi = std::get_if<ModuleInstDecl>(&tmp_items.front().node); mi != nullptr) {
        CheckerInstStmt cis;
        cis.checker_name = std::move(mi->module_type);
        cis.inst_name = std::move(mi->inst_name);
        for (NamedConn& pc : mi->port_conns) {
          cis.port_conns.emplace_back(std::move(pc.port_name), std::move(pc.expr));
        }
        return MakeStmt(std::move(cis), start);
      }
    }
    return MakeStmt(EmptyStmt{}, start);
  }

  // Assignment or expression statement (blocking `=`, NBA `<=`, compound `+=`, call, `i++`).
  // Parse LHS with precedence > `<=` (prec 9) OR parse full LHS then inspect operator!
  // Wait: in SV, `a <= b;` is non-blocking assignment, NOT less-than-or-equal!
  // Parsing LHS via `ParseLhsOrExpr()` stops before `=`/`<=`/compound-assign so `a <= b`
  // is ALWAYS recognized as NBA!
  (void)loc;
  SV_ASSIGN_OR_RETURN(StmtPtr stmt, ParseAssignOrExprStmt(start, /*expect_semi=*/true));
  return stmt;
}

Result<StmtPtr> Parser::ParseForStmt(SpanAnchor start) {
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
  ForStmt fs;

  // 1. Init clause (may be empty, typed decl `int i = 0, j = 1`, or assignment list).
  if (!Check(TokenKind::kSemicolon)) {
    if (IsBuiltinTypeStart(Peek().kind) || IsNamedTypeBeforeIdent()) {
      SV_ASSIGN_OR_RETURN(DataType dt, ParseDataType());
      do {
        if (!fs.init_vars.empty() &&
            (IsBuiltinTypeStart(Peek().kind) || IsNamedTypeBeforeIdent())) {
          SV_ASSIGN_OR_RETURN(dt, ParseDataType());
        }
        const SpanAnchor vstart = MarkSpan();
        SV_ASSIGN_OR_RETURN(std::string vname, ExpectIdent("for-loop variable"));
        ExprPtr init;
        if (Match(TokenKind::kAssign)) {
          SV_ASSIGN_OR_RETURN(init, ParseExpr());
        }
        const SourceSpan vspan = SpanFrom(vstart);
        fs.init_vars.push_back(VarDecl{
            .type = CloneDataType(dt),
            .name = std::move(vname),
            .unpacked_dims = {},
            .init = std::move(init),
            .loc = vspan.start,
            .span = vspan,
        });
      } while (Match(TokenKind::kComma));
    } else {
      do {
        SV_ASSIGN_OR_RETURN(StmtPtr s, ParseAssignOrExprStmt(MarkSpan(), /*expect_semi=*/false));
        fs.init_stmts.push_back(std::move(s));
      } while (Match(TokenKind::kComma));
    }
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  // 2. Condition clause.
  if (!Check(TokenKind::kSemicolon)) {
    SV_ASSIGN_OR_RETURN(fs.cond, ParseExpr());
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  // 3. Step clause.
  if (!Check(TokenKind::kRParen)) {
    do {
      SV_ASSIGN_OR_RETURN(StmtPtr s, ParseAssignOrExprStmt(MarkSpan(), /*expect_semi=*/false));
      fs.step_stmts.push_back(std::move(s));
    } while (Match(TokenKind::kComma));
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  SV_ASSIGN_OR_RETURN(fs.body, ParseStmt());
  return MakeStmt(std::move(fs), start);
}

Result<StmtPtr> Parser::ParseAssignOrExprStmt(SpanAnchor start, bool expect_semi) {
  // Parse LHS/prefix expression stopping before `=`, `<=`, or compound assignment ops.
  SV_ASSIGN_OR_RETURN(ExprPtr lhs, ParseExprPrec(9));

  if (Match(TokenKind::kAssign) || Match(TokenKind::kLe)) {
    const AssignKind ak =
        (tokens_[pos_ - 1].Is(TokenKind::kLe)) ? AssignKind::kNonBlocking : AssignKind::kBlocking;
    ExprPtr intra_delay;
    ExprPtr intra_cycle_delay;
    std::optional<EventControl> intra_ev;
    if (Match(TokenKind::kHash)) {
      SV_ASSIGN_OR_RETURN(intra_delay, ParseDelayExpr());
    } else if (Match(TokenKind::kDoubleHash)) {
      SV_ASSIGN_OR_RETURN(intra_cycle_delay, ParseDelayExpr());
    } else if (Match(TokenKind::kAt)) {
      SV_ASSIGN_OR_RETURN(intra_ev, ParseEventControl());
    } else if (Match(TokenKind::kKwRepeat)) {
      // IEEE 1800-2023 §9.4.5 intra-assignment `repeat (expr) @(event)`.
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'(' after 'repeat'"));
      SV_ASSIGN_OR_RETURN(ExprPtr ignored_cnt, ParseExpr());
      (void)ignored_cnt;
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      if (Match(TokenKind::kAt)) {
        SV_ASSIGN_OR_RETURN(intra_ev, ParseEventControl());
      }
    }
    SV_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
    if (expect_semi) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    }
    return MakeStmt(AssignStmt{.lhs = std::move(lhs),
                               .rhs = std::move(rhs),
                               .intra_delay = std::move(intra_delay),
                               .intra_cycle_delay = std::move(intra_cycle_delay),
                               .intra_ev = std::move(intra_ev),
                               .kind = ak,
                               .compound_op = std::nullopt},
                    start);
  }

  if (const auto cop = TokenToCompoundOp(Peek().kind); cop.has_value()) {
    Advance();
    SV_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
    if (expect_semi) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    }
    return MakeStmt(AssignStmt{.lhs = std::move(lhs),
                               .rhs = std::move(rhs),
                               .intra_delay = nullptr,
                               .intra_ev = std::nullopt,
                               .kind = AssignKind::kBlocking,
                               .compound_op = cop},
                    start);
  }

  // Bare void-cast `void'(call());` or task/system call without parens `$finish;`.
  if (expect_semi) {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  }
  return MakeStmt(ExprStmt{.expr = std::move(lhs)}, start);
}

Result<EventControl> Parser::ParseEventControl() {
  EventControl ec;
  if (Match(TokenKind::kStar)) {
    ec.is_star = true;
    return ec;
  }
  if (!Match(TokenKind::kLParen)) {
    // Bare `@clk` or `@ev`
    SV_ASSIGN_OR_RETURN(ExprPtr e, ParseExprPrec(13));
    ec.terms.push_back(EventTerm{.edge = EdgeKind::kLevel, .expr = std::move(e)});
    return ec;
  }
  if (Match(TokenKind::kStar)) {
    ec.is_star = true;
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    return ec;
  }
  while (!AtEof() && !Check(TokenKind::kRParen)) {
    EdgeKind edge = EdgeKind::kLevel;
    if (Match(TokenKind::kKwPosedge))
      edge = EdgeKind::kPosedge;
    else if (Match(TokenKind::kKwNegedge))
      edge = EdgeKind::kNegedge;
    else if (Match(TokenKind::kKwEdge))
      edge = EdgeKind::kEdge;
    SV_ASSIGN_OR_RETURN(ExprPtr e, ParseExpr());
    // IEEE 1800-2023 §9.4.2.3 / §14.3 conditional event control: `@(posedge clk iff cond)`.
    ExprPtr iff_expr;
    if (Match(TokenKind::kKwIff)) {
      SV_ASSIGN_OR_RETURN(iff_expr, ParseExpr());
    }
    ec.terms.push_back(
        EventTerm{.edge = edge, .expr = std::move(e), .iff_expr = std::move(iff_expr)});
    if (!Match(TokenKind::kKwOr) && !Match(TokenKind::kComma)) {
      break;
    }
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  return ec;
}

Result<ExprPtr> Parser::ParseDelayExpr() {
  if (Match(TokenKind::kLParen)) {
    auto parse_one_mtm = [&]() -> Result<ExprPtr> {
      SV_ASSIGN_OR_RETURN(ExprPtr e, ParseExpr());
      if (Match(TokenKind::kColon)) {
        SV_ASSIGN_OR_RETURN(ExprPtr typ, ParseExpr());
        SV_RETURN_IF_ERROR(Expect(TokenKind::kColon, "':' in min:typ:max delay"));
        SV_ASSIGN_OR_RETURN(ExprPtr max_e, ParseExpr());
        (void)max_e;
        return typ;
      }
      return e;
    };
    SV_ASSIGN_OR_RETURN(ExprPtr first, parse_one_mtm());
    // IEEE 1800 §10.3.3 / §28.16 multi-value `#(rise, fall [, turnoff])` delay lists.
    while (Match(TokenKind::kComma)) {
      SV_ASSIGN_OR_RETURN(ExprPtr extra, parse_one_mtm());
      (void)extra;
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    return first;
  }
  // IEEE 1800-2023 §9.4.1 (`delay_value ::= unsigned_number | real_number | ps_identifier |
  // time_literal | 1step`): numeric and time delay literals must NOT go through
  // `ParsePrimaryAndPostfix()`, otherwise a following `[`, `.`, `(`, `'`, or `++` (e.g.,
  // `wire #5 [7:0] w;`, `and #10ns (y, a, b);`, `a = #1.5 (b);`, or malformed `#1.5 [0]` /
  // `#10ns .field`) would be consumed as a postfix operator on the literal.
  const SpanAnchor start = MarkSpan();
  const Token& t = Peek();
  if (t.Is(TokenKind::kIntLiteral)) {
    std::string raw = Advance().text;
    return MakeExpr(IntLiteralExpr{.raw = std::move(raw)}, start);
  }
  if (t.Is(TokenKind::kRealLiteral)) {
    const std::string text = Advance().text;
    const double v = std::strtod(text.c_str(), nullptr);
    return MakeExpr(RealLiteralExpr{.value = v}, start);
  }
  if (t.Is(TokenKind::kTimeLiteral)) {
    std::string raw = Advance().text;
    return MakeExpr(TimeLiteralExpr{.raw = std::move(raw)}, start);
  }
  return ParsePrimaryAndPostfix();
}

Status Parser::ParseForeachHeader(ExprPtr& array_expr, std::vector<std::string>& loop_vars) {
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
  const SpanAnchor arr_start = MarkSpan();
  if (Match(TokenKind::kKwThis)) {
    array_expr = MakeExpr(ThisExpr{}, arr_start);
  } else if (Match(TokenKind::kKwSuper)) {
    array_expr = MakeExpr(SuperExpr{}, arr_start);
  } else if (Check(TokenKind::kKwLocal) && Peek(1).Is(TokenKind::kDoubleColon)) {
    Advance();  // 'local'
    Advance();  // '::'
    std::string target;
    if (Match(TokenKind::kKwThis)) {
      target = "this";
    } else {
      SV_ASSIGN_OR_RETURN(target, ExpectIdent("foreach local:: array"));
    }
    IdentExpr id;
    id.package_scope = "local";
    id.name = std::move(target);
    array_expr = MakeExpr(std::move(id), arr_start);
  } else {
    SV_ASSIGN_OR_RETURN(std::string cur_name, ExpectIdent("foreach array"));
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
      SV_ASSIGN_OR_RETURN(cur_name, ExpectIdent("foreach scoped array"));
    }

    IdentExpr id;
    id.name = std::move(cur_name);
    if (chain.size() == 1u && chain[0].param_args.empty()) {
      id.package_scope = chain[0].name;
    }
    id.scope_chain = std::move(chain);
    array_expr = MakeExpr(std::move(id), arr_start);
  }
  while (true) {
    if (Match(TokenKind::kDot)) {
      SV_ASSIGN_OR_RETURN(std::string mem, ExpectMemberName());
      array_expr =
          MakeExpr(MemberExpr{.base = std::move(array_expr), .member = std::move(mem)}, arr_start);
      if (Check(TokenKind::kKwWith) && Peek(1).Is(TokenKind::kLParen)) {
        Advance();  // 'with'
        CallExpr call;
        call.callee = std::move(array_expr);
        SV_RETURN_IF_ERROR(ParseArrayWithClause(call));
        array_expr = MakeExpr(std::move(call), arr_start);
      }
      continue;
    }
    if (Match(TokenKind::kLParen)) {
      CallExpr call;
      call.callee = std::move(array_expr);
      SV_RETURN_IF_ERROR(ParseCallArgList(call.args, call.arg_names, /*allow_type_arg=*/false));
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      if (Check(TokenKind::kKwWith) && Peek(1).Is(TokenKind::kLParen)) {
        Advance();  // 'with'
        SV_RETURN_IF_ERROR(ParseArrayWithClause(call));
      }
      array_expr = MakeExpr(std::move(call), arr_start);
      continue;
    }
    if (Check(TokenKind::kLBracket)) {
      // Peek past matching `]` — any `[...]` followed by `.` or `[` (i.e., NOT the final
      // `[loop_vars]` immediately preceding `)`) is an index or slice expression on the
      // hierarchical/returned array prefix (e.g., `a[i].b[j].c[k]`, `obj.get_2d(1)[0][j]`,
      // `get_arr()[3:0][i]`, `get_arr()[base +: 4][i]`).
      size_t look = 1;
      int depth = 1;
      while (pos_ + look < tokens_.size() && depth > 0) {
        if (Peek(look).Is(TokenKind::kLBracket)) {
          ++depth;
        } else if (Peek(look).Is(TokenKind::kRBracket)) {
          --depth;
        }
        ++look;
      }
      if (depth == 0 && (Peek(look).Is(TokenKind::kDot) || Peek(look).Is(TokenKind::kLBracket))) {
        Advance();  // '['
        SV_ASSIGN_OR_RETURN(ExprPtr first, ParseExpr());
        if (Match(TokenKind::kColon)) {
          SV_ASSIGN_OR_RETURN(ExprPtr second, ParseExpr());
          SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
          array_expr = MakeExpr(SliceExpr{.base = std::move(array_expr),
                                          .kind = SliceKind::kConstRange,
                                          .lhs = std::move(first),
                                          .rhs = std::move(second)},
                                arr_start);
        } else if (Match(TokenKind::kPlusColon) || Match(TokenKind::kMinusColon)) {
          const SliceKind sk = PreviousToken().Is(TokenKind::kPlusColon) ? SliceKind::kIndexedPlus
                                                                         : SliceKind::kIndexedMinus;
          SV_ASSIGN_OR_RETURN(ExprPtr width, ParseExpr());
          SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
          array_expr = MakeExpr(SliceExpr{.base = std::move(array_expr),
                                          .kind = sk,
                                          .lhs = std::move(first),
                                          .rhs = std::move(width)},
                                arr_start);
        } else {
          SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
          array_expr = MakeExpr(IndexExpr{.base = std::move(array_expr), .index = std::move(first)},
                                arr_start);
        }
        continue;
      }
    }
    break;
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLBracket, "'['"));
  do {
    if (Check(TokenKind::kIdent)) {
      loop_vars.push_back(Advance().text);
    } else {
      loop_vars.emplace_back();
    }
  } while (Match(TokenKind::kComma));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  return OkStatus();
}

}  // namespace sv::syntax::detail
