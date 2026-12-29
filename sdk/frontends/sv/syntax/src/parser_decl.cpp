/// @file
/// @brief Parser routines for modules, interfaces, packages, ports, parameters, nets, variables,
/// and data types.
///
/// Invariant: part of `sv::syntax::detail::Parser`.

#include <algorithm>
#include <cstdlib>

#include "parser_internal.hpp"
#include "sv/base/format.hpp"

namespace sv::syntax::detail {

Status Parser::ParseParamStmt(std::vector<ModuleItem>& items) {
  const Token kw = Advance();
  const bool is_local = kw.Is(TokenKind::kKwLocalparam);

  if (Check(TokenKind::kKwType) && !Peek(1).Is(TokenKind::kLParen)) {
    Advance();  // 'type'
    TypeParamRestriction restriction = TypeParamRestriction::kNone;
    // IEEE 1800-2023 §6.20.3 restricted type parameter (`parameter type enum|struct|union|class`).
    if (Check(TokenKind::kKwInterface) && Peek(1).Is(TokenKind::kKwClass)) {
      SV_RETURN_IF_ERROR(RequireFeature(LrmFeature::kSv2023RestrictedTypeParams,
                                        "restricted type parameter 'type interface class'",
                                        Peek().loc));
      Advance();
      Advance();
      restriction = TypeParamRestriction::kInterfaceClass;
    } else if (Check(TokenKind::kKwEnum) || Check(TokenKind::kKwStruct) ||
               Check(TokenKind::kKwUnion) || Check(TokenKind::kKwClass)) {
      SV_RETURN_IF_ERROR(RequireFeature(LrmFeature::kSv2023RestrictedTypeParams,
                                        "restricted type parameter", Peek().loc));
      const Token rtok = Advance();
      if (rtok.Is(TokenKind::kKwEnum)) {
        restriction = TypeParamRestriction::kEnum;
      } else if (rtok.Is(TokenKind::kKwStruct)) {
        restriction = TypeParamRestriction::kStruct;
      } else if (rtok.Is(TokenKind::kKwUnion)) {
        restriction = TypeParamRestriction::kUnion;
      } else {
        restriction = TypeParamRestriction::kClass;
      }
    }
    do {
      const SourceLoc loc = Peek().loc;
      SV_ASSIGN_OR_RETURN(std::string name, ExpectIdent("type parameter name"));
      ParamDecl p;
      p.is_localparam = is_local;
      p.is_type_param = true;
      p.type_restriction = restriction;
      p.name = std::move(name);
      p.loc = loc;
      if (Match(TokenKind::kAssign)) {
        SV_ASSIGN_OR_RETURN(p.type, ParseDataType());
        p.has_default_type = true;
      }
      items.push_back(ModuleItem{.node = std::move(p), .loc = loc});
    } while (Match(TokenKind::kComma));
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return OkStatus();
  }

  DataType base_type;
  if (IsDataTypeAheadForParam()) {
    SV_ASSIGN_OR_RETURN(base_type, ParseDataType());
  } else if (Check(TokenKind::kLBracket)) {
    SV_RETURN_IF_ERROR(ParsePackedDims(base_type.packed_dims));
  }

  do {
    const SourceLoc loc = Peek().loc;
    SV_ASSIGN_OR_RETURN(std::string name, ExpectIdent("parameter name"));
    ParamDecl p;
    p.is_localparam = is_local;
    p.type = CloneDataType(base_type);
    p.name = std::move(name);
    p.loc = loc;
    SV_RETURN_IF_ERROR(ParseUnpackedDims(p.unpacked_dims));
    if (Match(TokenKind::kAssign)) {
      SV_ASSIGN_OR_RETURN(p.default_value, ParseExpr());
    }
    items.push_back(ModuleItem{.node = std::move(p), .loc = loc});
  } while (Match(TokenKind::kComma));

  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return OkStatus();
}

Status Parser::ParseTypedefDecl(std::vector<ModuleItem>& items) {
  const Token kw = Advance();  // 'typedef'
  // Forward typedef: `typedef class Foo;`, `typedef interface class Foo;`, `typedef struct Foo;`
  if (Check(TokenKind::kKwInterface) && Peek(1).Is(TokenKind::kKwClass) &&
      Peek(2).Is(TokenKind::kIdent) && Peek(3).Is(TokenKind::kSemicolon)) {
    SV_RETURN_IF_ERROR(RequireFeature(LrmFeature::kSv2012InterfaceClass,
                                      "'typedef interface class' declaration", Peek().loc));
    Advance();
    Advance();
    Advance();
    Advance();
    return OkStatus();
  }
  if ((Check(TokenKind::kKwClass) || Check(TokenKind::kKwStruct) || Check(TokenKind::kKwUnion) ||
       Check(TokenKind::kKwEnum) || Check(TokenKind::kKwInterface)) &&
      Peek(1).Is(TokenKind::kIdent) && Peek(2).Is(TokenKind::kSemicolon)) {
    Advance();
    Advance();
    Advance();
    return OkStatus();
  }
  // IEEE 1800 §6.18 unqualified forward typedef (`typedef type_identifier;`).
  if (Check(TokenKind::kIdent) && Peek(1).Is(TokenKind::kSemicolon)) {
    Advance();
    Advance();
    return OkStatus();
  }
  SV_ASSIGN_OR_RETURN(DataType dt, ParseDataType());
  SV_ASSIGN_OR_RETURN(std::string name, ExpectIdent("typedef name"));
  TypedefDecl td;
  td.type = std::move(dt);
  td.name = std::move(name);
  td.loc = kw.loc;
  SV_RETURN_IF_ERROR(ParseUnpackedDims(td.unpacked_dims));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  items.push_back(ModuleItem{.node = std::move(td), .loc = kw.loc});
  return OkStatus();
}

Status Parser::ParseImportDecl(std::vector<ModuleItem>& items) {
  const Token kw = Advance();  // 'import'
  do {
    SV_ASSIGN_OR_RETURN(std::string pkg, ExpectIdent("package name"));
    SV_RETURN_IF_ERROR(Expect(TokenKind::kDoubleColon, "'::'"));
    std::string sym;
    if (Match(TokenKind::kStar)) {
      sym = "*";
    } else {
      SV_ASSIGN_OR_RETURN(sym, ExpectIdent("imported symbol name"));
    }
    items.push_back(ModuleItem{
        .node =
            ImportDecl{
                .package_name = std::move(pkg), .symbol_name = std::move(sym), .loc = kw.loc},
        .loc = kw.loc,
    });
  } while (Match(TokenKind::kComma));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return OkStatus();
}

Status Parser::ParsePackageExportDecl(std::vector<ModuleItem>& items) {
  SV_RETURN_IF_ERROR(
      RequireFeature(LrmFeature::kSv2009PackageExport, "package 'export' declaration", Peek().loc));
  const Token kw = Advance();  // 'export'
  do {
    const SourceLoc item_loc = Peek().loc;
    if (Match(TokenKind::kStar)) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kDoubleColon, "'::'"));
      SV_RETURN_IF_ERROR(Expect(TokenKind::kStar, "'*'"));
      items.push_back(ModuleItem{
          .node = PackageExportDecl{.package_name = "*", .symbol_name = "*", .loc = item_loc},
          .loc = kw.loc,
      });
    } else {
      SV_ASSIGN_OR_RETURN(std::string pkg, ExpectIdent("exported package name"));
      SV_RETURN_IF_ERROR(Expect(TokenKind::kDoubleColon, "'::'"));
      std::string sym;
      if (Match(TokenKind::kStar)) {
        sym = "*";
      } else {
        SV_ASSIGN_OR_RETURN(sym, ExpectIdent("exported symbol name"));
      }
      items.push_back(ModuleItem{
          .node =
              PackageExportDecl{
                  .package_name = std::move(pkg), .symbol_name = std::move(sym), .loc = item_loc},
          .loc = kw.loc,
      });
    }
  } while (Match(TokenKind::kComma));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return OkStatus();
}

Status Parser::ParseAliasDecl(std::vector<ModuleItem>& items) {
  SV_RETURN_IF_ERROR(
      RequireFeature(LrmFeature::kSv2005NetAlias, "net 'alias' declaration", Peek().loc));
  const Token kw = Advance();  // 'alias'
  AliasDecl ad;
  ad.loc = kw.loc;
  SV_ASSIGN_OR_RETURN(ExprPtr first, ParseExpr());
  ad.nets.push_back(std::move(first));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'=' in net alias declaration"));
  do {
    SV_ASSIGN_OR_RETURN(ExprPtr net, ParseExpr());
    ad.nets.push_back(std::move(net));
  } while (Match(TokenKind::kAssign));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  items.push_back(ModuleItem{.node = std::move(ad), .loc = kw.loc});
  return OkStatus();
}

Status Parser::ParseDpiDecl(std::vector<ModuleItem>& items, bool is_export) {
  const Token kw = Advance();  // 'import' | 'export'
  if (!Check(TokenKind::kStringLiteral)) {
    return std::unexpected(Error::Make(ErrorCode::kCompile, "expected \"DPI-C\"", Peek().loc));
  }
  const Token spec_tok = Advance();

  DpiImportDecl dpi;
  dpi.is_export = is_export;
  dpi.spec_string = spec_tok.text;
  dpi.loc = kw.loc;

  if (Match(TokenKind::kKwPure)) {
    dpi.is_pure = true;
  } else if (Match(TokenKind::kKwContext)) {
    dpi.is_context = true;
  }

  // Optional C identifier alias: `c_name = function ...`
  if (Check(TokenKind::kIdent) && Peek(1).Is(TokenKind::kAssign)) {
    dpi.c_name = Advance().text;
    Advance();  // '='
  }

  if (Match(TokenKind::kKwTask)) {
    dpi.is_task = true;
  } else {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kKwFunction, "'function' or 'task'"));
  }

  if (is_export) {
    SV_ASSIGN_OR_RETURN(dpi.sv_name, ExpectIdent("DPI exported name"));
    if (dpi.c_name.empty()) {
      dpi.c_name = dpi.sv_name;
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    items.push_back(ModuleItem{.node = std::move(dpi), .loc = kw.loc});
    return OkStatus();
  }

  if (!dpi.is_task) {
    if (IsBuiltinTypeStart(Peek().kind) || IsNamedTypeBeforeIdent()) {
      SV_ASSIGN_OR_RETURN(dpi.return_type, ParseDataType());
    } else if (Check(TokenKind::kLBracket)) {
      SV_RETURN_IF_ERROR(ParsePackedDims(dpi.return_type.packed_dims));
    }
  }
  SV_ASSIGN_OR_RETURN(dpi.sv_name, ExpectIdent("DPI function/task name"));
  if (dpi.c_name.empty()) {
    dpi.c_name = dpi.sv_name;
  }
  if (Match(TokenKind::kLParen)) {
    if (!Check(TokenKind::kRParen)) {
      SV_RETURN_IF_ERROR(ParseSubprogramArgs(dpi.args));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  items.push_back(ModuleItem{.node = std::move(dpi), .loc = kw.loc});
  return OkStatus();
}

// Note: `ParseModportDecl`, `ParseClockingDecl`, and `ParseBindDecl` live in
// `parser_clocking_bind.cpp`.

Status Parser::ParseContinuousAssign(std::vector<ModuleItem>& items) {
  const Token kw = Advance();  // 'assign'
  DriveStrengthSpec drive_str{};
  ChargeStrength ignored_charge = ChargeStrength::kNone;
  SV_RETURN_IF_ERROR(TryParseStrength(drive_str, ignored_charge));
  ExprPtr delay;
  if (Match(TokenKind::kHash)) {
    SV_ASSIGN_OR_RETURN(delay, ParseDelayExpr());
  }
  do {
    SV_ASSIGN_OR_RETURN(ExprPtr lhs, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'='"));
    SV_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
    items.push_back(ModuleItem{
        .node = ContinuousAssignDecl{.lhs = std::move(lhs),
                                     .rhs = std::move(rhs),
                                     .delay = std::move(delay),
                                     .drive_strength = drive_str,
                                     .loc = kw.loc},
        .loc = kw.loc,
    });
  } while (Match(TokenKind::kComma));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return OkStatus();
}

Status Parser::ParseProcessDecl(std::vector<ModuleItem>& items) {
  const Token kw = Advance();
  ProcessKind kind = ProcessKind::kInitial;
  switch (kw.kind) {
    case TokenKind::kKwInitial:
      kind = ProcessKind::kInitial;
      break;
    case TokenKind::kKwFinal:
      kind = ProcessKind::kFinal;
      break;
    case TokenKind::kKwAlways:
      kind = ProcessKind::kAlways;
      break;
    case TokenKind::kKwAlwaysComb:
      kind = ProcessKind::kAlwaysComb;
      break;
    case TokenKind::kKwAlwaysFf:
      kind = ProcessKind::kAlwaysFf;
      break;
    case TokenKind::kKwAlwaysLatch:
      kind = ProcessKind::kAlwaysLatch;
      break;
    default:
      break;
  }
  SV_ASSIGN_OR_RETURN(StmtPtr body, ParseStmt());
  items.push_back(ModuleItem{
      .node = ProcessDecl{.kind = kind, .body = std::move(body), .loc = kw.loc},
      .loc = kw.loc,
  });
  return OkStatus();
}

Status Parser::ParseGateInstDecl(std::vector<ModuleItem>& items) {
  const Token kw = Advance();
  const GateKind gk = TokenToGateKind(kw.kind);
  // Optional drive strength `(strong0, weak1)` and/or delay `#(rise, fall, turnoff)`.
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
        SV_ASSIGN_OR_RETURN(ExprPtr term, ParseExpr());
        g.terminals.push_back(std::move(term));
      } while (Match(TokenKind::kComma));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    items.push_back(ModuleItem{.node = std::move(g), .loc = kw.loc});
  } while (Match(TokenKind::kComma));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return OkStatus();
}

Status Parser::ParseGenvarDecl(std::vector<ModuleItem>& items) {
  const Token kw = Advance();
  GenvarDecl gv;
  gv.loc = kw.loc;
  do {
    SV_ASSIGN_OR_RETURN(std::string name, ExpectIdent("genvar name"));
    gv.names.push_back(std::move(name));
  } while (Match(TokenKind::kComma));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  items.push_back(ModuleItem{.node = std::move(gv), .loc = kw.loc});
  return OkStatus();
}

Status Parser::ParseGenerateBlockItems(std::vector<ModuleItem>& out, std::string& label) {
  if (Match(TokenKind::kKwBegin)) {
    if (Match(TokenKind::kColon)) {
      SV_ASSIGN_OR_RETURN(label, ExpectIdent("generate block label"));
    }
    while (!AtEof() && !Check(TokenKind::kKwEnd)) {
      if (Match(TokenKind::kSemicolon)) {
        continue;
      }
      SV_RETURN_IF_ERROR(ParseModuleItem(out));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kKwEnd, "'end'"));
    ConsumeOptionalEndLabel();
    return OkStatus();
  }
  return ParseModuleItem(out);
}

Status Parser::ParseGenerateBlock(std::vector<ModuleItem>& items, std::string prefix_label) {
  const Token& tok = Peek();
  const SourceLoc loc = tok.loc;
  GenerateIfDecl gblk;
  gblk.cond = std::make_unique<Expr>(Expr{
      .node = IntLiteralExpr{.raw = "1"},
      .loc = loc,
      .span = SourceSpan{.start = loc,
                         .end = loc,
                         .start_offset = tok.byte_offset,
                         .end_offset = tok.byte_offset},
  });
  gblk.then_label = std::move(prefix_label);
  gblk.loc = loc;
  SV_RETURN_IF_ERROR(ParseGenerateBlockItems(gblk.then_items, gblk.then_label));
  items.push_back(ModuleItem{.node = std::move(gblk), .loc = loc});
  return OkStatus();
}

Status Parser::ParseGenerateIf(std::vector<ModuleItem>& items) {
  const Token kw = Advance();  // 'if'
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
  SV_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));

  GenerateIfDecl gif;
  gif.cond = std::move(cond);
  gif.loc = kw.loc;
  SV_RETURN_IF_ERROR(ParseGenerateBlockItems(gif.then_items, gif.then_label));
  if (Match(TokenKind::kKwElse)) {
    SV_RETURN_IF_ERROR(ParseGenerateBlockItems(gif.else_items, gif.else_label));
  }
  items.push_back(ModuleItem{.node = std::move(gif), .loc = kw.loc});
  return OkStatus();
}

Status Parser::ParseGenerateFor(std::vector<ModuleItem>& items) {
  const Token kw = Advance();  // 'for'
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
  if (!Match(TokenKind::kKwGenvar)) {
    if (Match(TokenKind::kKwInt) || Match(TokenKind::kKwInteger)) {
      (void)(Match(TokenKind::kKwSigned) || Match(TokenKind::kKwUnsigned));
    }
  }

  GenerateForDecl gfor;
  gfor.loc = kw.loc;
  SV_ASSIGN_OR_RETURN(gfor.var_name, ExpectIdent("generate loop variable"));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'='"));
  SV_ASSIGN_OR_RETURN(gfor.init_expr, ParseExpr());
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  SV_ASSIGN_OR_RETURN(gfor.cond_expr, ParseExpr());
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  // Step expression: `i = i + 1` or `i++` or `i += 1`.
  const SpanAnchor step_start = MarkSpan();
  SV_ASSIGN_OR_RETURN(ExprPtr step_lhs, ParseExpr());
  if (Match(TokenKind::kAssign)) {
    SV_ASSIGN_OR_RETURN(gfor.step_expr, ParseExpr());
  } else if (const auto cop = TokenToCompoundOp(Peek().kind); cop.has_value()) {
    Advance();
    SV_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
    gfor.step_expr = MakeExpr(
        BinaryExpr{.op = *cop, .lhs = std::move(step_lhs), .rhs = std::move(rhs)}, step_start);
  } else {
    gfor.step_expr = std::move(step_lhs);
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  SV_RETURN_IF_ERROR(ParseGenerateBlockItems(gfor.body_items, gfor.block_label));
  items.push_back(ModuleItem{.node = std::move(gfor), .loc = kw.loc});
  return OkStatus();
}

Status Parser::ParseModuleInstDecl(std::vector<ModuleItem>& items) {
  const SourceLoc loc = Peek().loc;
  SV_ASSIGN_OR_RETURN(std::string mod_type, ExpectIdent("module type"));

  std::vector<NamedConn> param_overrides;
  if (Match(TokenKind::kHash)) {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    if (!Check(TokenKind::kRParen)) {
      SV_RETURN_IF_ERROR(ParseConnList(param_overrides));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }

  do {
    ModuleInstDecl inst;
    inst.module_type = mod_type;
    inst.loc = loc;
    // Copy parameter overrides for each comma-separated instance.
    // (For the common single-instance case we move directly.)
    if (Check(TokenKind::kLParen)) {
      // IEEE 1800 §29.5 unnamed UDP instantiation: `my_udp (z, a, b);` / `my_udp (z1, a1), (z2,
      // a2);`.
      inst.inst_name = sv::Format("__udp_anon_{}", pos_);
    } else {
      SV_ASSIGN_OR_RETURN(inst.inst_name, ExpectIdent("instance name"));
      if (Check(TokenKind::kLBracket)) {
        SV_ASSIGN_OR_RETURN(RangeDim r, ParseSingleDim());
        inst.array_range = std::move(r);
      }
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    if (!Check(TokenKind::kRParen)) {
      SV_RETURN_IF_ERROR(ParseConnList(inst.port_conns));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    inst.param_overrides.reserve(param_overrides.size());
    for (const NamedConn& ov : param_overrides) {
      inst.param_overrides.push_back(NamedConn{
          .is_wildcard = ov.is_wildcard,
          .is_unconnected = ov.is_unconnected,
          .port_name = ov.port_name,
          .expr = CloneExprSimple(ov.expr.get()),
      });
    }
    items.push_back(ModuleItem{.node = std::move(inst), .loc = loc});
  } while (Match(TokenKind::kComma));

  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return OkStatus();
}

Status Parser::ParseConnList(std::vector<NamedConn>& out) {
  while (!AtEof() && !Check(TokenKind::kRParen)) {
    if (Match(TokenKind::kDotStar)) {
      out.push_back(NamedConn{.is_wildcard = true, .port_name = {}, .expr = nullptr});
    } else if (Check(TokenKind::kComma)) {
      // Empty positional port connection (e.g. `dff f1 (, clk, d);`).
      out.push_back(NamedConn{
          .is_wildcard = false, .is_unconnected = true, .port_name = {}, .expr = nullptr});
    } else if (Match(TokenKind::kDot)) {
      SV_ASSIGN_OR_RETURN(std::string pname, ExpectIdent("named port/parameter"));
      ExprPtr expr;
      bool is_unconnected = false;
      if (Match(TokenKind::kLParen)) {
        if (Check(TokenKind::kRParen)) {
          is_unconnected = true;
        } else if (IsBuiltinTypeStart(Peek().kind) && !IsNetKindToken(Peek().kind)) {
          // IEEE 1800-2023 §23.10 type parameter override: `#(.data_t(logic [7:0]))`.
          SpeculativeCheckpoint cp(*this);
          const SpanAnchor tstart = MarkSpan();
          auto dt_res = ParseDataType();
          if (dt_res.has_value() && Check(TokenKind::kRParen)) {
            cp.Commit();
            expr = MakeExpr(TypeArgExpr{.type = std::make_unique<DataType>(std::move(*dt_res))},
                            tstart);
          } else {
            cp.Rollback();
            SV_ASSIGN_OR_RETURN(expr, ParseExpr());
          }
        } else {
          // IEEE 1800-2023 §17.2/§17.3 checker `event` port actual: `.clk(posedge clk [iff en])`.
          if (Match(TokenKind::kKwPosedge) || Match(TokenKind::kKwNegedge) ||
              Match(TokenKind::kKwEdge)) {
            SV_ASSIGN_OR_RETURN(expr, ParseExpr());
            if (Match(TokenKind::kKwIff)) {
              SV_ASSIGN_OR_RETURN(ExprPtr iff_e, ParseExpr());
              (void)iff_e;
            }
          } else {
            SV_ASSIGN_OR_RETURN(expr, ParseExpr());
          }
        }
        SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      }
      out.push_back(NamedConn{.is_wildcard = false,
                              .is_unconnected = is_unconnected,
                              .port_name = std::move(pname),
                              .expr = std::move(expr)});
    } else if (IsBuiltinTypeStart(Peek().kind) && !IsNetKindToken(Peek().kind)) {
      // IEEE 1800-2023 §23.10 positional type-parameter override: `sub #(logic [15:0]) u1 (...);`.
      SpeculativeCheckpoint cp(*this);
      const SpanAnchor tstart = MarkSpan();
      auto dt_res = ParseDataType();
      if (dt_res.has_value() && (Check(TokenKind::kComma) || Check(TokenKind::kRParen))) {
        cp.Commit();
        ExprPtr expr =
            MakeExpr(TypeArgExpr{.type = std::make_unique<DataType>(std::move(*dt_res))}, tstart);
        out.push_back(NamedConn{.is_wildcard = false, .port_name = {}, .expr = std::move(expr)});
      } else {
        cp.Rollback();
        SV_ASSIGN_OR_RETURN(ExprPtr expr, ParseExpr());
        out.push_back(NamedConn{.is_wildcard = false, .port_name = {}, .expr = std::move(expr)});
      }
    } else if (Match(TokenKind::kKwPosedge) || Match(TokenKind::kKwNegedge) ||
               Match(TokenKind::kKwEdge)) {
      // IEEE 1800-2023 §17.2/§17.3 positional checker `event` port actual: `chk u(posedge clk)`.
      SV_ASSIGN_OR_RETURN(ExprPtr expr, ParseExpr());
      if (Match(TokenKind::kKwIff)) {
        SV_ASSIGN_OR_RETURN(ExprPtr iff_e, ParseExpr());
        (void)iff_e;
      }
      out.push_back(NamedConn{.is_wildcard = false, .port_name = {}, .expr = std::move(expr)});
    } else {
      SV_ASSIGN_OR_RETURN(ExprPtr expr, ParseExpr());
      out.push_back(NamedConn{.is_wildcard = false, .port_name = {}, .expr = std::move(expr)});
    }
    if (!Match(TokenKind::kComma)) {
      break;
    }
    if (Check(TokenKind::kRParen)) {
      // Trailing empty positional port connection `sub u1 (a, );`.
      out.push_back(NamedConn{
          .is_wildcard = false, .is_unconnected = true, .port_name = {}, .expr = nullptr});
      break;
    }
  }
  return OkStatus();
}

Status Parser::ParseVarDeclListInto(std::vector<ModuleItem>& items) {
  std::vector<VarDecl> decls;
  SV_RETURN_IF_ERROR(ParseLocalVarDeclList(decls));
  for (VarDecl& d : decls) {
    const SourceLoc loc = d.loc;
    items.push_back(ModuleItem{.node = std::move(d), .loc = loc});
  }
  return OkStatus();
}

Status Parser::ParseLocalVarDeclList(CompactVector<VarDecl>& out) {
  return ParseLocalVarDeclList(out.MutableVec());
}

Status Parser::ParseLocalVarDeclList(std::vector<VarDecl>& out) {
  bool is_static = false;
  bool is_automatic = false;
  bool is_const = false;
  while (true) {
    if (Match(TokenKind::kKwStatic)) {
      is_static = true;
    } else if (Match(TokenKind::kKwAutomatic)) {
      is_automatic = true;
    } else if (Match(TokenKind::kKwConst)) {
      is_const = true;
    } else if (Match(TokenKind::kKwVar)) {
      // Allow `var static ...` / `var automatic ...` (IEEE 1800-2023 §6.8).
    } else {
      break;
    }
  }

  SV_ASSIGN_OR_RETURN(DataType base_type, ParseDataType());

  do {
    const SpanAnchor vstart = MarkSpan();
    SV_ASSIGN_OR_RETURN(std::string name, ExpectIdent("variable/net name"));
    VarDecl v;
    v.type = CloneDataType(base_type);
    v.name = std::move(name);
    v.is_static = is_static;
    v.is_automatic = is_automatic;
    v.is_const = is_const;
    SV_RETURN_IF_ERROR(ParseUnpackedDims(v.unpacked_dims));
    if (Match(TokenKind::kAssign)) {
      SV_ASSIGN_OR_RETURN(v.init, ParseExpr());
    }
    v.span = SpanFrom(vstart);
    v.loc = v.span.start;
    out.push_back(std::move(v));
  } while (Match(TokenKind::kComma));

  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return OkStatus();
}

Result<DataType> Parser::ParseDataType() {
  DataType dt;
  dt.loc = Peek().loc;

  // Optional `var` keyword (`var logic [7:0] x;`, `var type(a+b) c;`).
  (void)Match(TokenKind::kKwVar);

  // IEEE 1800-2023 §6.23 `type(expr_or_type)` data type operator.
  if (Check(TokenKind::kKwType) && Peek(1).Is(TokenKind::kLParen)) {
    return ParseTypeOpDataType();
  }

  // Optional net kind (`wire`, `uwire`, `tri`, `tri0`, `tri1`, `triand`, `trior`, `trireg`, ...).
  if (IsNetKindToken(Peek().kind)) {
    const SourceLoc net_loc = Peek().loc;
    const NetKind nk = TokenToNetKind(Advance().kind);
    // Optional net drive/charge strength `(strong0, weak1)` / `(small)` (IEEE 1800 §6.7 / §10.3).
    DriveStrengthSpec net_drive{};
    ChargeStrength net_charge = ChargeStrength::kNone;
    SV_RETURN_IF_ERROR(TryParseStrength(net_drive, net_charge));
    // Optional `scalared` / `vectored` qualifier (IEEE 1800 §6.9.2).
    bool vectored = CheckIdentKw("vectored");
    if (CheckIdentKw("scalared") || vectored) {
      Advance();
    }
    // Optional net declaration delay before dims/type: `wire #(1,2) [7:0] w;` (IEEE 1800 §10.3.3).
    if (Match(TokenKind::kHash)) {
      SV_ASSIGN_OR_RETURN(ExprPtr ignored_delay, ParseDelayExpr());
      (void)ignored_delay;
    }
    const bool has_explicit_dtype =
        (Check(TokenKind::kKwType) && Peek(1).Is(TokenKind::kLParen)) ||
        (IsBuiltinTypeStart(Peek().kind) && !IsNetKindToken(Peek().kind) &&
         !Check(TokenKind::kKwSigned) && !Check(TokenKind::kKwUnsigned)) ||
        IsNamedTypeBeforeIdent();
    if (has_explicit_dtype) {
      SV_ASSIGN_OR_RETURN(dt, ParseDataType());
      dt.net_kind = nk;
      dt.drive_strength = net_drive;
      dt.charge_strength = net_charge;
      dt.loc = net_loc;
    } else {
      dt.net_kind = nk;
      dt.drive_strength = net_drive;
      dt.charge_strength = net_charge;
      dt.loc = net_loc;
      ParseOptionalSigning(dt);
      if (CheckIdentKw("scalared") || CheckIdentKw("vectored")) {
        vectored = CheckIdentKw("vectored");
        Advance();
      }
      SV_RETURN_IF_ERROR(ParsePackedDims(dt.packed_dims));
    }
    dt.is_vectored = vectored;
    // Optional net declaration delay after type/dims: `wire [7:0] #10 w;` or `wire #10 w;`.
    if (Match(TokenKind::kHash)) {
      SV_ASSIGN_OR_RETURN(ExprPtr ignored_delay, ParseDelayExpr());
      (void)ignored_delay;
    }
    return dt;
  }

  // Contextual Verilog-AMS `wreal` (`nettype real`-equivalent) and IEEE §6.6.8 `interconnect`.
  if (CheckIdentKw("wreal")) {
    const SourceLoc wloc = Advance().loc;
    dt.kind = BaseTypeKind::kReal;
    dt.net_kind = NetKind::kWire;
    dt.loc = wloc;
    if (Match(TokenKind::kHash)) {
      SV_ASSIGN_OR_RETURN(ExprPtr ignored_delay, ParseDelayExpr());
      (void)ignored_delay;
    }
    return dt;
  }
  if (CheckIdentKw("interconnect")) {
    SV_RETURN_IF_ERROR(
        RequireFeature(LrmFeature::kSv2012NettypeInterconnect, "'interconnect' net", Peek().loc));
    const SourceLoc iloc = Advance().loc;
    dt.kind = BaseTypeKind::kLogic;
    dt.net_kind = NetKind::kInterconnect;
    dt.loc = iloc;
    ParseOptionalSigning(dt);
    SV_RETURN_IF_ERROR(ParsePackedDims(dt.packed_dims));
    if (Match(TokenKind::kHash)) {
      SV_ASSIGN_OR_RETURN(ExprPtr ignored_delay, ParseDelayExpr());
      (void)ignored_delay;
    }
    return dt;
  }

  // `virtual [interface] if_name [#(params)] [.modport]`
  if (Match(TokenKind::kKwVirtual)) {
    (void)Match(TokenKind::kKwInterface);
    dt.kind = BaseTypeKind::kVirtualInterface;
    SV_ASSIGN_OR_RETURN(dt.type_name, ExpectIdent("virtual interface type"));
    if (Match(TokenKind::kHash)) {
      SV_RETURN_IF_ERROR(ParseClassParamArgs(dt.class_param_args));
    }
    if (Match(TokenKind::kDot)) {
      SV_ASSIGN_OR_RETURN(dt.modport_name, ExpectIdent("modport name"));
    }
    return dt;
  }

  // `union [tagged] [packed] [signed|unsigned] { ... }` (IEEE 1800-2023 §7.3)
  if (Match(TokenKind::kKwUnion)) {
    return ParseUnionType();
  }

  // `struct [packed] [signed|unsigned] { ... }` (IEEE 1800-2023 §7.2)
  if (Match(TokenKind::kKwStruct)) {
    const bool is_packed = Match(TokenKind::kKwPacked);
    dt.kind = BaseTypeKind::kStructPacked;
    dt.is_packed = is_packed;
    ParseOptionalSigning(dt);
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{'"));
    while (!AtEof() && !Check(TokenKind::kRBrace)) {
      AstRandQual rq = AstRandQual::kNone;
      if (Check(TokenKind::kKwRand) || Check(TokenKind::kKwRandc)) {
        SV_RETURN_IF_ERROR(CheckUnsupportedGuard());
        rq = Advance().Is(TokenKind::kKwRandc) ? AstRandQual::kRandc : AstRandQual::kRand;
      }
      SV_ASSIGN_OR_RETURN(DataType ftype, ParseDataType());
      do {
        const SourceLoc floc = Peek().loc;
        SV_ASSIGN_OR_RETURN(std::string fname, ExpectIdent("struct field name"));
        std::vector<RangeDim> field_unpacked;
        SV_RETURN_IF_ERROR(ParseUnpackedDims(field_unpacked));
        ExprPtr def_init;
        if (Match(TokenKind::kAssign)) {
          const SourceLoc eq_loc = tokens_[pos_ - 1].loc;
          if (is_packed) {
            return std::unexpected(Error::Make(
                ErrorCode::kCompile,
                sv::Format("default member initializer not allowed on packed struct field '{}'",
                           fname),
                eq_loc));
          }
          SV_ASSIGN_OR_RETURN(def_init, ParseExpr());
        }
        dt.struct_fields.push_back(StructFieldDecl{
            .type = std::make_unique<DataType>(CloneDataType(ftype)),
            .name = std::move(fname),
            .unpacked_dims = std::move(field_unpacked),
            .default_init = std::move(def_init),
            .rand_qual = rq,
            .loc = floc,
        });
      } while (Match(TokenKind::kComma));
      SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
    SV_RETURN_IF_ERROR(ParsePackedDims(dt.packed_dims));
    return dt;
  }

  // `enum [base_type] { A = 0, B, C }`
  if (Match(TokenKind::kKwEnum)) {
    dt.kind = BaseTypeKind::kEnum;
    if (!Check(TokenKind::kLBrace)) {
      SV_ASSIGN_OR_RETURN(DataType eb, ParseDataType());
      dt.enum_base = std::make_unique<DataType>(std::move(eb));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{'"));
    while (!AtEof() && !Check(TokenKind::kRBrace)) {
      const SourceLoc eloc = Peek().loc;
      SV_ASSIGN_OR_RETURN(std::string ename, ExpectIdent("enum member name"));
      // IEEE 1800-2023 §6.19.2 enum name sequence / range: `step[10]`, `stop[11:13]`, `E[N]`,
      // `E[1:N]`. Literal bounds expand immediately; parameterized expressions expand in sema.
      std::optional<std::pair<int64_t, int64_t>> seq_range;
      ExprPtr range_start_expr;
      ExprPtr range_end_expr;
      if (Match(TokenKind::kLBracket)) {
        const bool is_lit_single =
            Check(TokenKind::kIntLiteral) && Peek(1).Is(TokenKind::kRBracket);
        const bool is_lit_pair = Check(TokenKind::kIntLiteral) && Peek(1).Is(TokenKind::kColon) &&
                                 Peek(2).Is(TokenKind::kIntLiteral) &&
                                 Peek(3).Is(TokenKind::kRBracket);
        if (is_lit_single) {
          const Token t0 = Advance();
          const int64_t first_n = std::strtoll(t0.text.c_str(), nullptr, 10);
          seq_range = std::make_pair(int64_t{0}, first_n - 1);
        } else if (is_lit_pair) {
          const Token t0 = Advance();
          Advance();  // ':'
          const Token t1 = Advance();
          const int64_t first_n = std::strtoll(t0.text.c_str(), nullptr, 10);
          const int64_t second_n = std::strtoll(t1.text.c_str(), nullptr, 10);
          seq_range = std::make_pair(first_n, second_n);
        } else {
          SV_ASSIGN_OR_RETURN(range_start_expr, ParseExpr());
          if (Match(TokenKind::kColon)) {
            SV_ASSIGN_OR_RETURN(range_end_expr, ParseExpr());
          }
        }
        SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
      }
      ExprPtr val;
      if (Match(TokenKind::kAssign)) {
        SV_ASSIGN_OR_RETURN(val, ParseExpr());
      }
      if (seq_range.has_value()) {
        const int64_t lo = seq_range->first;
        const int64_t hi = seq_range->second;
        const int64_t step = (lo <= hi) ? 1 : -1;
        bool first_elem = true;
        for (int64_t k = lo;; k += step) {
          dt.enum_members.push_back(EnumMemberDecl{
              .name = ename + std::to_string(k),
              .value = first_elem ? std::move(val) : nullptr,
              .range_start = nullptr,
              .range_end = nullptr,
              .loc = eloc,
          });
          first_elem = false;
          if (k == hi) {
            break;
          }
        }
      } else {
        dt.enum_members.push_back(EnumMemberDecl{
            .name = std::move(ename),
            .value = std::move(val),
            .range_start = std::move(range_start_expr),
            .range_end = std::move(range_end_expr),
            .loc = eloc,
        });
      }
      if (!Match(TokenKind::kComma)) {
        break;
      }
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}'"));
    SV_RETURN_IF_ERROR(ParsePackedDims(dt.packed_dims));
    return dt;
  }

  // Built-in scalar/integer/string/event types.
  switch (Peek().kind) {
    case TokenKind::kKwLogic:
    case TokenKind::kKwReg:
      Advance();
      dt.kind = BaseTypeKind::kLogic;
      break;
    case TokenKind::kKwBit:
      Advance();
      dt.kind = BaseTypeKind::kBit;
      break;
    case TokenKind::kKwInt:
      Advance();
      dt.kind = BaseTypeKind::kInt;
      dt.is_signed = true;
      break;
    case TokenKind::kKwInteger:
      Advance();
      dt.kind = BaseTypeKind::kInteger;
      dt.is_signed = true;
      break;
    case TokenKind::kKwShortint:
      Advance();
      dt.kind = BaseTypeKind::kShortint;
      dt.is_signed = true;
      break;
    case TokenKind::kKwLongint:
      Advance();
      dt.kind = BaseTypeKind::kLongint;
      dt.is_signed = true;
      break;
    case TokenKind::kKwByte:
      Advance();
      dt.kind = BaseTypeKind::kByte;
      dt.is_signed = true;
      break;
    case TokenKind::kKwTime:
      Advance();
      dt.kind = BaseTypeKind::kTime;
      break;
    case TokenKind::kKwReal:
      Advance();
      dt.kind = BaseTypeKind::kReal;
      break;
    case TokenKind::kKwRealtime:
      Advance();
      dt.kind = BaseTypeKind::kReal;
      dt.is_realtime = true;
      break;
    case TokenKind::kKwShortreal:
      Advance();
      dt.kind = BaseTypeKind::kReal;
      dt.is_shortreal = true;
      break;
    case TokenKind::kKwString:
      Advance();
      dt.kind = BaseTypeKind::kString;
      break;
    case TokenKind::kKwEvent:
      Advance();
      dt.kind = BaseTypeKind::kEvent;
      break;
    case TokenKind::kKwChandle:
      Advance();
      dt.kind = BaseTypeKind::kChandle;
      break;
    case TokenKind::kKwVoid:
      Advance();
      dt.kind = BaseTypeKind::kVoid;
      break;
    case TokenKind::kKwSigned:
    case TokenKind::kKwUnsigned:
      dt.kind = BaseTypeKind::kLogic;
      break;
    case TokenKind::kIdent: {
      dt.kind = BaseTypeKind::kNamed;
      std::string cur = Advance().text;
      // Support `pkg::type_t`, `C#(8)::vec_t`, `pkg::C#(8)::vec_t`, `pkg::C::vec_t`,
      // `Outer#(4)::Inner::t`, and `Outer#(4)::Inner#(8)::t`.
      while (true) {
        if (Check(TokenKind::kHash) && Peek(1).Is(TokenKind::kLParen)) {
          std::vector<ClassParamArg> seg_args;
          Advance();  // '#'
          SV_RETURN_IF_ERROR(ParseClassParamArgs(seg_args));
          if (Match(TokenKind::kDoubleColon)) {
            dt.scope_segments.push_back(ScopeSegment{
                .name = std::move(cur),
                .param_args = std::move(seg_args),
            });
            SV_ASSIGN_OR_RETURN(cur, ExpectIdent("scoped type name"));
            continue;
          }
          dt.class_param_args = std::move(seg_args);
          break;
        }
        if (Match(TokenKind::kDoubleColon)) {
          if (dt.package_name.empty() && dt.scope_segments.empty()) {
            dt.package_name = std::move(cur);
          } else {
            dt.scope_segments.push_back(ScopeSegment{.name = std::move(cur)});
          }
          SV_ASSIGN_OR_RETURN(cur, ExpectIdent("scoped type name"));
          continue;
        }
        break;
      }
      dt.type_name = std::move(cur);
      if ((dt.package_name == "std" && dt.scope_segments.empty() &&
           dt.type_name == "weak_reference") ||
          (dt.package_name.empty() && dt.scope_segments.empty() &&
           dt.type_name == "weak_reference" && !dt.class_param_args.empty())) {
        SV_RETURN_IF_ERROR(RequireFeature(LrmFeature::kSv2023WeakReference,
                                          "'weak_reference' built-in class", dt.loc));
      }
      // Optional interface modport `bus_if.master`.
      if (Match(TokenKind::kDot)) {
        SV_ASSIGN_OR_RETURN(dt.modport_name, ExpectIdent("modport name"));
      }
      break;
    }
    default:
      return std::unexpected(Error::Make(ErrorCode::kCompile,
                                         sv::Format("expected data type, got '{}'", Peek().text),
                                         Peek().loc));
  }

  ParseOptionalSigning(dt);
  SV_RETURN_IF_ERROR(ParsePackedDims(dt.packed_dims));
  return dt;
}

void Parser::ParseOptionalSigning(DataType& dt) noexcept {
  if (Match(TokenKind::kKwSigned)) {
    dt.is_signed = true;
  } else if (Match(TokenKind::kKwUnsigned)) {
    dt.is_signed = false;
    dt.explicit_unsigned = true;
  }
}

Status Parser::ParsePackedDims(CompactVector<RangeDim>& dims) {
  while (Check(TokenKind::kLBracket)) {
    SV_ASSIGN_OR_RETURN(RangeDim d, ParseSingleDim(/*allow_assoc=*/false));
    dims.push_back(std::move(d));
  }
  return OkStatus();
}

Status Parser::ParseUnpackedDims(CompactVector<RangeDim>& dims) {
  while (Check(TokenKind::kLBracket)) {
    SV_ASSIGN_OR_RETURN(RangeDim d, ParseSingleDim(/*allow_assoc=*/true));
    dims.push_back(std::move(d));
  }
  return OkStatus();
}

Status Parser::ParseUnpackedDims(std::vector<RangeDim>& dims) {
  while (Check(TokenKind::kLBracket)) {
    SV_ASSIGN_OR_RETURN(RangeDim d, ParseSingleDim(/*allow_assoc=*/true));
    dims.push_back(std::move(d));
  }
  return OkStatus();
}

Result<RangeDim> Parser::ParseSingleDim(bool allow_assoc) {
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLBracket, "'['"));
  RangeDim d;
  if (Match(TokenKind::kRBracket)) {
    d.kind = RangeDim::Kind::kDynamic;
    return d;
  }
  if (Match(TokenKind::kDollar)) {
    d.kind = RangeDim::Kind::kQueue;
    if (Match(TokenKind::kColon)) {
      SV_ASSIGN_OR_RETURN(d.msb, ParseExpr());
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    return d;
  }
  if (allow_assoc && Match(TokenKind::kStar)) {
    d.kind = RangeDim::Kind::kAssociative;
    d.assoc_key_type = "*";
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
    return d;
  }
  // Associative array keyed by built-in type (`[int]`, `[string]`, `[logic [7:0]]`).
  // Must NOT trigger for type casts inside ranges like `[int'(W)-1:0]` or `[int unsigned'(W)]`.
  if (allow_assoc && IsBuiltinTypeStart(Peek().kind)) {
    const size_t start_pos = pos_;
    SpeculativeCheckpoint cp(*this);
    if (auto kt = ParseDataType(); kt.has_value() && Check(TokenKind::kRBracket)) {
      const size_t end_pos = pos_;
      Advance();  // ']'
      cp.Commit();
      d.kind = RangeDim::Kind::kAssociative;
      if (kt->kind == BaseTypeKind::kString) {
        d.assoc_key_type = "string";
      } else {
        std::string key_str;
        for (size_t ti = start_pos; ti < end_pos; ++ti) {
          if (!key_str.empty()) {
            const char prev = key_str.back();
            const std::string_view cur = tokens_[ti].text;
            const bool no_space = prev == '[' || prev == ':' || prev == '-' || prev == '+' ||
                                  prev == '(' || cur == "]" || cur == ")" || cur == ":" ||
                                  cur == "::" || cur == "-" || cur == "+";
            if (!no_space) {
              key_str.push_back(' ');
            }
          }
          key_str.append(tokens_[ti].text);
        }
        d.assoc_key_type = key_str.empty() ? std::string("int") : std::move(key_str);
      }
      return d;
    }
  }
  // Associative array keyed by parameterized class/struct type (`[T#(cfg)]`, `[pkg::T#(cfg)]`).
  // Must NOT trigger for `[C#(8)::WIDTH]` or `[C#(8)::WIDTH-1:0]` (value expressions).
  if (allow_assoc && Peek().Is(TokenKind::kIdent)) {
    size_t i = 1;
    while (Peek(i).Is(TokenKind::kDoubleColon) && Peek(i + 1).Is(TokenKind::kIdent)) {
      i += 2;
    }
    if (Peek(i).Is(TokenKind::kHash) && Peek(i + 1).Is(TokenKind::kLParen)) {
      size_t j = i + 2;
      int depth = 1;
      while (pos_ + j < tokens_.size() && depth > 0) {
        if (Peek(j).Is(TokenKind::kLParen)) {
          ++depth;
        } else if (Peek(j).Is(TokenKind::kRParen)) {
          --depth;
        }
        ++j;
      }
      if (!Peek(j).Is(TokenKind::kDoubleColon)) {
        SpeculativeCheckpoint cp(*this);
        if (auto kt = ParseDataType(); kt.has_value() && Check(TokenKind::kRBracket)) {
          Advance();  // ']'
          cp.Commit();
          d.kind = RangeDim::Kind::kAssociative;
          d.assoc_key_type =
              kt->package_name.empty() ? kt->type_name : (kt->package_name + "::" + kt->type_name);
          return d;
        }
      }
    }
  }

  SV_ASSIGN_OR_RETURN(ExprPtr first, ParseExpr());
  if (Match(TokenKind::kColon)) {
    d.kind = RangeDim::Kind::kRange;
    d.msb = std::move(first);
    SV_ASSIGN_OR_RETURN(d.lsb, ParseExpr());
  } else {
    d.kind = RangeDim::Kind::kSize;
    d.msb = std::move(first);
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
  return d;
}

}  // namespace sv::syntax::detail
