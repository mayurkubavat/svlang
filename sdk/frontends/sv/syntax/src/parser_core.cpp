#include <algorithm>
#include <cstdlib>

#include "parser_internal.hpp"
#include "sv/base/format.hpp"

namespace sv::syntax {

namespace detail {

bool IsDirectionToken(TokenKind k) noexcept {
  return k == TokenKind::kKwInput || k == TokenKind::kKwOutput || k == TokenKind::kKwInout ||
         k == TokenKind::kKwRef;
}

PortDir TokenToPortDir(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwInput:
      return PortDir::kInput;
    case TokenKind::kKwOutput:
      return PortDir::kOutput;
    case TokenKind::kKwInout:
      return PortDir::kInout;
    case TokenKind::kKwRef:
      return PortDir::kRef;
    default:
      return PortDir::kNone;
  }
}

bool IsNetKindToken(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwWire:
    case TokenKind::kKwUwire:
    case TokenKind::kKwTri:
    case TokenKind::kKwTri0:
    case TokenKind::kKwTri1:
    case TokenKind::kKwTriand:
    case TokenKind::kKwTrior:
    case TokenKind::kKwTrireg:
    case TokenKind::kKwWand:
    case TokenKind::kKwWor:
    case TokenKind::kKwSupply0:
    case TokenKind::kKwSupply1:
      return true;
    default:
      return false;
  }
}

NetKind TokenToNetKind(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwWire:
      return NetKind::kWire;
    case TokenKind::kKwUwire:
      return NetKind::kUwire;
    case TokenKind::kKwTri:
      return NetKind::kTri;
    case TokenKind::kKwTri0:
      return NetKind::kTri0;
    case TokenKind::kKwTri1:
      return NetKind::kTri1;
    case TokenKind::kKwTriand:
      return NetKind::kTriand;
    case TokenKind::kKwTrior:
      return NetKind::kTrior;
    case TokenKind::kKwTrireg:
      return NetKind::kTrireg;
    case TokenKind::kKwWand:
      return NetKind::kWand;
    case TokenKind::kKwWor:
      return NetKind::kWor;
    case TokenKind::kKwSupply0:
      return NetKind::kSupply0;
    case TokenKind::kKwSupply1:
      return NetKind::kSupply1;
    default:
      return NetKind::kNone;
  }
}

bool IsBuiltinTypeStart(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwLogic:
    case TokenKind::kKwReg:
    case TokenKind::kKwBit:
    case TokenKind::kKwInteger:
    case TokenKind::kKwInt:
    case TokenKind::kKwShortint:
    case TokenKind::kKwLongint:
    case TokenKind::kKwByte:
    case TokenKind::kKwTime:
    case TokenKind::kKwRealtime:
    case TokenKind::kKwReal:
    case TokenKind::kKwShortreal:
    case TokenKind::kKwString:
    case TokenKind::kKwEvent:
    case TokenKind::kKwChandle:
    case TokenKind::kKwVoid:
    case TokenKind::kKwStruct:
    case TokenKind::kKwUnion:
    case TokenKind::kKwEnum:
    case TokenKind::kKwVirtual:
    case TokenKind::kKwVar:
    case TokenKind::kKwType:
    case TokenKind::kKwSigned:
    case TokenKind::kKwUnsigned:
      return true;
    default:
      return IsNetKindToken(k);
  }
}

bool IsGateKindToken(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwAnd:
    case TokenKind::kKwNand:
    case TokenKind::kKwOr:
    case TokenKind::kKwNor:
    case TokenKind::kKwXor:
    case TokenKind::kKwXnor:
    case TokenKind::kKwBuf:
    case TokenKind::kKwNot:
    case TokenKind::kKwBufif0:
    case TokenKind::kKwBufif1:
    case TokenKind::kKwNotif0:
    case TokenKind::kKwNotif1:
      return true;
    default:
      return false;
  }
}

GateKind TokenToGateKind(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwAnd:
      return GateKind::kAnd;
    case TokenKind::kKwNand:
      return GateKind::kNand;
    case TokenKind::kKwOr:
      return GateKind::kOr;
    case TokenKind::kKwNor:
      return GateKind::kNor;
    case TokenKind::kKwXor:
      return GateKind::kXor;
    case TokenKind::kKwXnor:
      return GateKind::kXnor;
    case TokenKind::kKwBuf:
      return GateKind::kBuf;
    case TokenKind::kKwNot:
      return GateKind::kNot;
    case TokenKind::kKwBufif0:
      return GateKind::kBufif0;
    case TokenKind::kKwBufif1:
      return GateKind::kBufif1;
    case TokenKind::kKwNotif0:
      return GateKind::kNotif0;
    case TokenKind::kKwNotif1:
      return GateKind::kNotif1;
    default:
      return GateKind::kBufif1;
  }
}

std::optional<BinaryOp> TokenToCompoundOp(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kPlusEq:
      return BinaryOp::kAdd;
    case TokenKind::kMinusEq:
      return BinaryOp::kSub;
    case TokenKind::kStarEq:
      return BinaryOp::kMul;
    case TokenKind::kSlashEq:
      return BinaryOp::kDiv;
    case TokenKind::kPercentEq:
      return BinaryOp::kMod;
    case TokenKind::kAmpEq:
      return BinaryOp::kBitAnd;
    case TokenKind::kPipeEq:
      return BinaryOp::kBitOr;
    case TokenKind::kCaretEq:
      return BinaryOp::kBitXor;
    case TokenKind::kShlEq:
      return BinaryOp::kShl;
    case TokenKind::kShrEq:
      return BinaryOp::kShr;
    case TokenKind::kAShlEq:
      return BinaryOp::kAShl;
    case TokenKind::kAShrEq:
      return BinaryOp::kAShr;
    default:
      return std::nullopt;
  }
}

std::optional<InfixInfo> LookupInfix(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kPipePipe:
      return InfixInfo{.prec = 2, .op = BinaryOp::kLogOr};
    case TokenKind::kAmpAmp:
      return InfixInfo{.prec = 3, .op = BinaryOp::kLogAnd};
    case TokenKind::kPipe:
      return InfixInfo{.prec = 4, .op = BinaryOp::kBitOr};
    case TokenKind::kCaret:
      return InfixInfo{.prec = 5, .op = BinaryOp::kBitXor};
    case TokenKind::kTildeCaret:
      return InfixInfo{.prec = 5, .op = BinaryOp::kBitXnor};
    case TokenKind::kAmp:
      return InfixInfo{.prec = 6, .op = BinaryOp::kBitAnd};
    case TokenKind::kEqEq:
      return InfixInfo{.prec = 7, .op = BinaryOp::kEq};
    case TokenKind::kBangEq:
      return InfixInfo{.prec = 7, .op = BinaryOp::kNeq};
    case TokenKind::kEqEqEq:
      return InfixInfo{.prec = 7, .op = BinaryOp::kCaseEq};
    case TokenKind::kBangEqEq:
      return InfixInfo{.prec = 7, .op = BinaryOp::kCaseNeq};
    case TokenKind::kEqEqQ:
      return InfixInfo{.prec = 7, .op = BinaryOp::kWildEq};
    case TokenKind::kBangEqQ:
      return InfixInfo{.prec = 7, .op = BinaryOp::kWildNeq};
    case TokenKind::kLt:
      return InfixInfo{.prec = 8, .op = BinaryOp::kLt};
    case TokenKind::kLe:
      return InfixInfo{.prec = 8, .op = BinaryOp::kLe};
    case TokenKind::kGt:
      return InfixInfo{.prec = 8, .op = BinaryOp::kGt};
    case TokenKind::kGe:
      return InfixInfo{.prec = 8, .op = BinaryOp::kGe};
    case TokenKind::kShl:
      return InfixInfo{.prec = 9, .op = BinaryOp::kShl};
    case TokenKind::kShr:
      return InfixInfo{.prec = 9, .op = BinaryOp::kShr};
    case TokenKind::kAShl:
      return InfixInfo{.prec = 9, .op = BinaryOp::kAShl};
    case TokenKind::kAShr:
      return InfixInfo{.prec = 9, .op = BinaryOp::kAShr};
    case TokenKind::kPlus:
      return InfixInfo{.prec = 10, .op = BinaryOp::kAdd};
    case TokenKind::kMinus:
      return InfixInfo{.prec = 10, .op = BinaryOp::kSub};
    case TokenKind::kStar:
      return InfixInfo{.prec = 11, .op = BinaryOp::kMul};
    case TokenKind::kSlash:
      return InfixInfo{.prec = 11, .op = BinaryOp::kDiv};
    case TokenKind::kPercent:
      return InfixInfo{.prec = 11, .op = BinaryOp::kMod};
    case TokenKind::kPower:
      return InfixInfo{.prec = 12, .op = BinaryOp::kPow};
    default:
      return std::nullopt;
  }
}

void Parser::RecordError(const Error& err) {
  if (diags_ == nullptr) {
    return;
  }
  if (pos_ == last_error_pos_ && err.code != ErrorCode::kUnsupportedConstruct) {
    return;
  }
  last_error_pos_ = pos_;

  DiagnosticCode code = DiagnosticCode::kParseUnexpectedToken;
  if (err.code == ErrorCode::kUnsupportedConstruct) {
    code = DiagnosticCode::kParseUnsupportedConstruct;
  } else if (err.message.starts_with("expected identifier")) {
    code = DiagnosticCode::kParseExpectedIdent;
  } else if (err.message.starts_with("expected ")) {
    code = DiagnosticCode::kParseExpectedToken;
  }

  const Token& tok = Peek();
  uint32_t span_len = 1;
  uint32_t exp_id = tok.expansion_id;
  if (tok.loc == err.loc && !tok.text.empty()) {
    span_len = static_cast<uint32_t>(tok.text.size());
  } else if (pos_ > 0 && tokens_[pos_ - 1].loc == err.loc) {
    const Token& prev = tokens_[pos_ - 1];
    span_len = static_cast<uint32_t>(std::max<size_t>(1u, prev.text.size()));
    exp_id = prev.expansion_id;
  }

  Diagnostic d =
      Diagnostic::MakeError(code, err.message,
                            sources_ != nullptr ? sources_->MakeSpan(err.loc, span_len)
                                                : DiagnosticSpan::FromSourceLoc(err.loc, span_len));
  d.suggestions = err.suggestions;
  if (sources_ != nullptr) {
    sources_->EnrichDiagnostic(d, err.loc, exp_id);
  }
  diags_->Emit(std::move(d));
}

bool Parser::IsOuterClosingToken(SyncScope scope, TokenKind k) const noexcept {
  switch (scope) {
    case SyncScope::kTopLevel:
      return false;
    case SyncScope::kModule:
      return k == TokenKind::kKwEndmodule || k == TokenKind::kKwEndinterface ||
             k == TokenKind::kKwEndprogram;
    case SyncScope::kGenerate:
      return k == TokenKind::kKwEndgenerate || k == TokenKind::kKwEndmodule ||
             k == TokenKind::kKwEndinterface || k == TokenKind::kKwEndprogram;
    case SyncScope::kPackage:
      return k == TokenKind::kKwEndpackage;
    case SyncScope::kClass:
      return k == TokenKind::kKwEndclass;
    case SyncScope::kSubprogram:
      return k == TokenKind::kKwEndfunction || k == TokenKind::kKwEndtask ||
             k == TokenKind::kKwEndmodule || k == TokenKind::kKwEndclass ||
             k == TokenKind::kKwEndpackage;
    case SyncScope::kStmtBlock:
      return k == TokenKind::kKwEnd || k == TokenKind::kKwEndmodule ||
             k == TokenKind::kKwEndfunction || k == TokenKind::kKwEndtask ||
             k == TokenKind::kKwEndclass || k == TokenKind::kKwEndpackage;
    case SyncScope::kBraceBlock:
      return k == TokenKind::kKwEndclass || k == TokenKind::kKwEndmodule;
  }
  return false;
}

void Parser::Synchronize(SyncScope scope) noexcept {
  const size_t start_pos = pos_;
  while (!AtEof()) {
    const TokenKind k = Peek().kind;
    if (k == TokenKind::kSemicolon) {
      Advance();
      return;
    }
    if (k == TokenKind::kRBrace) {
      if (scope == SyncScope::kBraceBlock) {
        return;
      }
      Advance();
      return;
    }
    if (IsOuterClosingToken(scope, k)) {
      return;
    }
    if (pos_ > start_pos) {
      switch (k) {
        case TokenKind::kKwModule:
        case TokenKind::kKwInterface:
        case TokenKind::kKwProgram:
        case TokenKind::kKwPackage:
        case TokenKind::kKwClass:
        case TokenKind::kKwFunction:
        case TokenKind::kKwTask:
        case TokenKind::kKwInitial:
        case TokenKind::kKwFinal:
        case TokenKind::kKwAlways:
        case TokenKind::kKwAlwaysComb:
        case TokenKind::kKwAlwaysFf:
        case TokenKind::kKwAlwaysLatch:
        case TokenKind::kKwAssign:
        case TokenKind::kKwParameter:
        case TokenKind::kKwLocalparam:
        case TokenKind::kKwTypedef:
        case TokenKind::kKwCovergroup:
        case TokenKind::kKwConstraint:
          return;
        default:
          break;
      }
    }
    Advance();
  }
}

Result<CompilationUnit> Parser::ParseCompilationUnit(Timescale timescale) {
  CompilationUnit cu;
  cu.timescale = timescale;
  const size_t errs_before = (diags_ != nullptr) ? diags_->ErrorCount() : 0u;

  while (!AtEof()) {
    if (auto g = CheckUnsupportedGuard(); !g.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(g).error());
      }
      RecordError(g.error());
      Synchronize(SyncScope::kTopLevel);
      continue;
    }
    if (Check(TokenKind::kKwModule) || CheckIdentKw("macromodule") ||
        (Check(TokenKind::kKwInterface) && !Peek(1).Is(TokenKind::kKwClass)) ||
        Check(TokenKind::kKwProgram)) {
      auto mod = ParseModuleDecl();
      if (!mod.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(mod).error());
        }
        RecordError(mod.error());
        Synchronize(SyncScope::kTopLevel);
        continue;
      }
      cu.modules.push_back(std::move(*mod));
    } else if (CheckIdentKw("checker")) {
      auto chk = ParseCheckerDecl();
      if (!chk.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(chk).error());
        }
        RecordError(chk.error());
        Synchronize(SyncScope::kTopLevel);
        continue;
      }
      cu.modules.push_back(std::move(*chk));
    } else if (CheckIdentKw("primitive")) {
      // IEEE 1800-2023 §29 User-Defined Primitive (`primitive name (ports); table ... endtable
      // endprimitive`).
      const SourceLoc ploc = Advance().loc;
      SV_ASSIGN_OR_RETURN(std::string pname, ExpectIdent("primitive name"));
      ModuleDecl udp;
      udp.name = std::move(pname);
      udp.loc = ploc;
      if (Match(TokenKind::kLParen)) {
        if (!Check(TokenKind::kRParen)) {
          PortDir sticky_dir = PortDir::kInput;
          do {
            if (IsDirectionToken(Peek().kind)) {
              sticky_dir = TokenToPortDir(Advance().kind);
            }
            if (Check(TokenKind::kKwReg) || Check(TokenKind::kKwLogic) ||
                Check(TokenKind::kKwWire)) {
              Advance();
            }
            const SourceLoc port_loc = Peek().loc;
            SV_ASSIGN_OR_RETURN(std::string port_name, ExpectIdent("UDP port name"));
            udp.ports.push_back(PortDecl{
                .dir = sticky_dir,
                .type = DataType{},
                .name = std::move(port_name),
                .loc = port_loc,
            });
          } while (Match(TokenKind::kComma));
        }
        SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      while (!AtEof() && !CheckIdentKw("endprimitive")) {
        Advance();
      }
      if (CheckIdentKw("endprimitive")) {
        Advance();
        ConsumeOptionalEndLabel();
      }
      cu.modules.push_back(std::move(udp));
    } else if (CheckIdentKw("config") && Peek(1).Is(TokenKind::kIdent) &&
               Peek(2).Is(TokenKind::kSemicolon)) {
      if (auto cst = ParseConfigDecl(); !cst.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(cst).error());
        }
        RecordError(cst.error());
        Synchronize(SyncScope::kTopLevel);
        continue;
      }
    } else if (Check(TokenKind::kKwPackage)) {
      auto pkg = ParsePackageDecl();
      if (!pkg.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(pkg).error());
        }
        RecordError(pkg.error());
        Synchronize(SyncScope::kTopLevel);
        continue;
      }
      cu.packages.push_back(std::move(*pkg));
    } else if (Match(TokenKind::kSemicolon)) {
      continue;
    } else {
      auto st = ParseModuleItem(cu.unit_items);
      if (!st.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(st).error());
        }
        RecordError(st.error());
        Synchronize(SyncScope::kTopLevel);
        continue;
      }
    }
  }
  for (ModuleDecl& nested : nested_modules_) {
    cu.modules.push_back(std::move(nested));
  }
  nested_modules_.clear();
  if (diags_ != nullptr && diags_->ErrorCount() > errs_before) {
    return std::unexpected(diags_->FirstError());
  }
  return cu;
}

Result<Token> Parser::Expect(TokenKind k, std::string_view what) {
  if (Check(k)) {
    return Advance();
  }
  return std::unexpected(Error::Make(
      ErrorCode::kCompile,
      sv::Format("expected {}, got '{}' ({})", what, Peek().text, TokenKindName(Peek().kind)),
      Peek().loc));
}

Result<std::string> Parser::ExpectIdent(std::string_view context) {
  if (Check(TokenKind::kIdent)) {
    return Advance().text;
  }
  return std::unexpected(Error::Make(
      ErrorCode::kCompile, sv::Format("expected identifier for {}, got '{}'", context, Peek().text),
      Peek().loc));
}

Status Parser::CheckUnsupportedGuard() const {
  const Token& t = Peek();
  if (!features_.enable_crv &&
      (t.Is(TokenKind::kKwRand) || t.Is(TokenKind::kKwRandc) || t.Is(TokenKind::kKwConstraint))) {
    return std::unexpected(Error::Make(
        ErrorCode::kUnsupportedConstruct,
        sv::Format("'{}' requires CRV support (disabled in --sim-only mode or built with "
                   "SVPP_ENABLE_CRAVE=OFF)",
                   t.text),
        t.loc));
  }
  if (!features_.enable_coverage && (t.Is(TokenKind::kKwCovergroup) ||
                                     t.Is(TokenKind::kKwCoverpoint) || t.Is(TokenKind::kKwCross))) {
    return std::unexpected(Error::Make(
        ErrorCode::kUnsupportedConstruct,
        sv::Format("'{}' requires functional coverage support (disabled in --sim-only mode "
                   "or built with SVPP_ENABLE_FC4SC=OFF)",
                   t.text),
        t.loc));
  }
  return OkStatus();
}

void Parser::ConsumeOptionalEndLabel() {
  if (Match(TokenKind::kColon)) {
    if (Check(TokenKind::kIdent)) {
      Advance();
    }
  }
}

Result<PackageDecl> Parser::ParsePackageDecl() {
  const Token kw = Advance();  // 'package'
  // Optional `automatic` / `static` lifetime qualifier on package.
  if (Check(TokenKind::kKwAutomatic) || Check(TokenKind::kKwStatic)) {
    Advance();
  }
  SV_ASSIGN_OR_RETURN(std::string name, ExpectIdent("package name"));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  PackageDecl pkg;
  pkg.name = std::move(name);
  pkg.loc = kw.loc;

  while (!AtEof() && !Check(TokenKind::kKwEndpackage)) {
    if (auto g = CheckUnsupportedGuard(); !g.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(g).error());
      }
      RecordError(g.error());
      Synchronize(SyncScope::kPackage);
      continue;
    }
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    if (auto st = ParseModuleItem(pkg.items); !st.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(st).error());
      }
      RecordError(st.error());
      Synchronize(SyncScope::kPackage);
      continue;
    }
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kKwEndpackage, "'endpackage'"));
  ConsumeOptionalEndLabel();
  return pkg;
}

Result<ModuleDecl> Parser::ParseModuleDecl() {
  const Token kw = Advance();  // 'module' | 'interface' | 'program'
  ModuleDecl mod;
  mod.is_interface = kw.Is(TokenKind::kKwInterface);
  mod.is_program = kw.Is(TokenKind::kKwProgram);
  mod.loc = kw.loc;

  if (Check(TokenKind::kKwStatic) || Check(TokenKind::kKwAutomatic)) {
    Advance();
  }
  SV_ASSIGN_OR_RETURN(mod.name, ExpectIdent("module/interface name"));

  const TokenKind end_kw =
      mod.is_interface ? TokenKind::kKwEndinterface
                       : (mod.is_program ? TokenKind::kKwEndprogram : TokenKind::kKwEndmodule);

  auto parse_header = [&]() -> Status {
    // Optional package imports in header: `module m import pkg::*; #(...) (...);`
    while (Check(TokenKind::kKwImport)) {
      SV_RETURN_IF_ERROR(ParseImportDecl(mod.items));
    }
    // Optional parameter port list: `#(parameter ...)`
    if (Match(TokenKind::kHash)) {
      SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
      SV_RETURN_IF_ERROR(ParseParamPortList(mod.params));
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    // Optional port list: `(...)`
    if (Match(TokenKind::kLParen)) {
      if (!Check(TokenKind::kRParen)) {
        SV_RETURN_IF_ERROR(ParsePortList(mod.ports));
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return OkStatus();
  };

  if (auto hst = parse_header(); !hst.has_value()) {
    if (!Recovering()) {
      return std::unexpected(std::move(hst).error());
    }
    RecordError(hst.error());
    Synchronize(SyncScope::kModule);
  }

  while (!AtEof() && !Check(end_kw)) {
    const size_t loop_pos = pos_;
    if (auto g = CheckUnsupportedGuard(); !g.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(g).error());
      }
      RecordError(g.error());
      Synchronize(SyncScope::kModule);
      if (pos_ == loop_pos && !Check(end_kw)) {
        Advance();
      }
      continue;
    }
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    // Handle non-ANSI port declarations inside module body (`input logic a;`).
    if (IsDirectionToken(Peek().kind)) {
      if (auto pst = ParseNonAnsiPortDecl(mod); !pst.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(pst).error());
        }
        RecordError(pst.error());
        Synchronize(SyncScope::kModule);
        if (pos_ == loop_pos && !Check(end_kw)) {
          Advance();
        }
      }
      continue;
    }
    if (auto ist = ParseModuleItem(mod.items); !ist.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(ist).error());
      }
      RecordError(ist.error());
      Synchronize(SyncScope::kModule);
      if (pos_ == loop_pos && !Check(end_kw)) {
        Advance();
      }
      continue;
    }
  }
  if (auto est =
          Expect(end_kw, mod.is_interface ? "'endinterface'"
                                          : (mod.is_program ? "'endprogram'" : "'endmodule'"));
      !est.has_value()) {
    if (!Recovering()) {
      return std::unexpected(std::move(est).error());
    }
    RecordError(est.error());
    return mod;
  }
  ConsumeOptionalEndLabel();
  return mod;
}

Status Parser::ParseParamPortList(std::vector<ParamDecl>& out) {
  bool last_local = false;
  bool last_is_type = false;
  DataType last_type;
  while (!AtEof() && !Check(TokenKind::kRParen)) {
    const SourceLoc loc = Peek().loc;
    if (Match(TokenKind::kKwParameter)) {
      last_local = false;
      last_is_type = false;
      last_type = DataType{};
    } else if (Match(TokenKind::kKwLocalparam)) {
      last_local = true;
      last_is_type = false;
      last_type = DataType{};
    }

    if (Check(TokenKind::kKwType) && !Peek(1).Is(TokenKind::kLParen)) {
      Advance();  // 'type'
      last_is_type = true;
      // IEEE 1800-2023 §6.20.3 restricted type parameter (`parameter type
      // enum|struct|union|class`).
      if (Check(TokenKind::kKwInterface) && Peek(1).Is(TokenKind::kKwClass)) {
        Advance();
        Advance();
      } else if (Check(TokenKind::kKwEnum) || Check(TokenKind::kKwStruct) ||
                 Check(TokenKind::kKwUnion) || Check(TokenKind::kKwClass)) {
        Advance();
      }
    } else if (last_is_type && (IsBuiltinTypeStart(Peek().kind) || Check(TokenKind::kLBracket))) {
      last_is_type = false;
    }

    if (last_is_type) {
      SV_ASSIGN_OR_RETURN(std::string pname, ExpectIdent("type parameter name"));
      ParamDecl p;
      p.is_localparam = last_local;
      p.is_type_param = true;
      p.name = std::move(pname);
      p.loc = loc;
      if (Match(TokenKind::kAssign)) {
        SV_ASSIGN_OR_RETURN(p.type, ParseDataType());
      }
      out.push_back(std::move(p));
    } else {
      if (IsDataTypeAheadForParam()) {
        SV_ASSIGN_OR_RETURN(last_type, ParseDataType());
      } else if (Check(TokenKind::kLBracket)) {
        last_type = DataType{};
        SV_RETURN_IF_ERROR(ParsePackedDims(last_type.packed_dims));
      }
      SV_ASSIGN_OR_RETURN(std::string pname, ExpectIdent("parameter name"));
      ParamDecl p;
      p.is_localparam = last_local;
      p.type = CloneDataType(last_type);
      p.name = std::move(pname);
      p.loc = loc;
      SV_RETURN_IF_ERROR(ParseUnpackedDims(p.unpacked_dims));
      if (Match(TokenKind::kAssign)) {
        SV_ASSIGN_OR_RETURN(p.default_value, ParseExpr());
      }
      out.push_back(std::move(p));
    }

    if (!Match(TokenKind::kComma)) {
      break;
    }
  }
  return OkStatus();
}

Status Parser::ParsePortList(std::vector<PortDecl>& out) {
  PortDir sticky_dir = PortDir::kNone;
  DataType sticky_type;

  while (!AtEof() && !Check(TokenKind::kRParen)) {
    const SourceLoc loc = Peek().loc;
    bool explicit_dir = false;
    bool saw_header = false;
    if (IsDirectionToken(Peek().kind)) {
      sticky_dir = TokenToPortDir(Advance().kind);
      sticky_type = DataType{};
      explicit_dir = true;
      saw_header = true;
    }

    // Check for generic interface port (`interface [.modport] p`), explicit type, net kind,
    // packed range, or named/interface port (`bus_if.master p`, `my_if p`, `my_t p`).
    if (Match(TokenKind::kKwInterface)) {
      if (!explicit_dir) {
        sticky_dir = PortDir::kNone;
      }
      sticky_type = DataType{};
      sticky_type.kind = BaseTypeKind::kNamed;
      sticky_type.type_name = "interface";
      sticky_type.loc = loc;
      if (Match(TokenKind::kDot)) {
        SV_ASSIGN_OR_RETURN(sticky_type.modport_name, ExpectIdent("modport name"));
      }
      saw_header = true;
    } else if (IsBuiltinTypeStart(Peek().kind) || CheckIdentKw("wreal") ||
               CheckIdentKw("interconnect")) {
      SV_ASSIGN_OR_RETURN(sticky_type, ParseDataType());
      saw_header = true;
    } else if (Check(TokenKind::kLBracket)) {
      sticky_type = DataType{};
      SV_RETURN_IF_ERROR(ParsePackedDims(sticky_type.packed_dims));
      saw_header = true;
    } else if (IsNamedTypeBeforeIdent()) {
      SV_ASSIGN_OR_RETURN(sticky_type, ParseDataType());
      if (!explicit_dir && !sticky_type.modport_name.empty()) {
        sticky_dir = PortDir::kNone;
      }
      saw_header = true;
    }

    SV_ASSIGN_OR_RETURN(std::string name, ExpectIdent("port name"));
    PortDecl port;
    port.dir = sticky_dir;
    port.has_explicit_dir = explicit_dir;
    port.type = CloneDataType(sticky_type);
    port.name = std::move(name);
    port.loc = loc;
    SV_RETURN_IF_ERROR(ParseUnpackedDims(port.unpacked_dims));
    if (Match(TokenKind::kAssign)) {
      SV_ASSIGN_OR_RETURN(port.default_value, ParseExpr());
    }
    out.push_back(std::move(port));
    (void)saw_header;

    if (!Match(TokenKind::kComma)) {
      break;
    }
  }
  return OkStatus();
}

Status Parser::ParseNonAnsiPortDecl(ModuleDecl& mod) {
  const PortDir dir = TokenToPortDir(Advance().kind);
  DataType base_type;
  if (IsBuiltinTypeStart(Peek().kind) || CheckIdentKw("wreal") || CheckIdentKw("interconnect") ||
      IsNamedTypeBeforeIdent()) {
    SV_ASSIGN_OR_RETURN(base_type, ParseDataType());
  } else if (Check(TokenKind::kLBracket)) {
    SV_RETURN_IF_ERROR(ParsePackedDims(base_type.packed_dims));
  }

  do {
    const SourceLoc loc = Peek().loc;
    SV_ASSIGN_OR_RETURN(std::string name, ExpectIdent("port name"));
    std::vector<RangeDim> unpacked;
    SV_RETURN_IF_ERROR(ParseUnpackedDims(unpacked));
    ExprPtr init;
    if (Match(TokenKind::kAssign)) {
      SV_ASSIGN_OR_RETURN(init, ParseExpr());
    }
    auto it = std::ranges::find_if(mod.ports, [&](const PortDecl& p) { return p.name == name; });
    if (it != mod.ports.end()) {
      it->dir = dir;
      it->has_explicit_dir = true;
      it->type = CloneDataType(base_type);
      it->unpacked_dims = std::move(unpacked);
      it->default_value = std::move(init);
    } else {
      mod.ports.push_back(PortDecl{
          .dir = dir,
          .type = CloneDataType(base_type),
          .name = std::move(name),
          .unpacked_dims = std::move(unpacked),
          .default_value = std::move(init),
          .has_explicit_dir = true,
          .loc = loc,
      });
    }
  } while (Match(TokenKind::kComma));

  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return OkStatus();
}

Status Parser::ParseModuleItem(std::vector<ModuleItem>& items) {
  SV_RETURN_IF_ERROR(CheckUnsupportedGuard());
  const Token& t = Peek();

  if (t.Is(TokenKind::kKwParameter) || t.Is(TokenKind::kKwLocalparam)) {
    return ParseParamStmt(items);
  }
  if (t.Is(TokenKind::kKwTypedef)) {
    return ParseTypedefDecl(items);
  }
  if (t.Is(TokenKind::kKwImport)) {
    if (Peek(1).Is(TokenKind::kStringLiteral)) {
      return ParseDpiDecl(items, /*is_export=*/false);
    }
    return ParseImportDecl(items);
  }
  if (t.Is(TokenKind::kKwExport)) {
    if (Peek(1).Is(TokenKind::kStringLiteral)) {
      return ParseDpiDecl(items, /*is_export=*/true);
    }
    // Package export: skip to semicolon.
    while (!AtEof() && !Match(TokenKind::kSemicolon)) {
      Advance();
    }
    return OkStatus();
  }
  if (t.Is(TokenKind::kKwExtern)) {
    // IEEE 1800-2023 §25.7.1 / §25.7.2: `extern [forkjoin] task/function prototype;` in interface.
    Advance();  // 'extern'
    if (CheckIdentKw("forkjoin")) {
      Advance();
    }
    if (Check(TokenKind::kKwFunction) || Check(TokenKind::kKwTask)) {
      SV_ASSIGN_OR_RETURN(SubprogramDecl sub,
                          ParseSubprogramDecl(false, false, /*is_extern=*/true));
      const SourceLoc loc = sub.loc;
      items.push_back(ModuleItem{.node = std::move(sub), .loc = loc});
      return OkStatus();
    }
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        sv::Format("expected 'function' or 'task' after 'extern', got '{}'", Peek().text),
        Peek().loc));
  }
  if (t.Is(TokenKind::kKwFunction) || t.Is(TokenKind::kKwTask)) {
    SV_ASSIGN_OR_RETURN(SubprogramDecl sub, ParseSubprogramDecl(false, false, false));
    const SourceLoc loc = sub.loc;
    items.push_back(ModuleItem{.node = std::move(sub), .loc = loc});
    return OkStatus();
  }
  if (t.Is(TokenKind::kKwClass) ||
      ((t.Is(TokenKind::kKwVirtual) || t.Is(TokenKind::kKwInterface)) &&
       Peek(1).Is(TokenKind::kKwClass))) {
    SV_ASSIGN_OR_RETURN(ClassDecl cls, ParseClassDecl());
    const SourceLoc loc = cls.loc;
    items.push_back(ModuleItem{.node = std::move(cls), .loc = loc});
    return OkStatus();
  }
  if (CheckIdentKw("nettype")) {
    return ParseNettypeDecl(items);
  }
  if (CheckIdentKw("let") && Peek(1).Is(TokenKind::kIdent)) {
    return ParseLetDecl(items);
  }
  if (t.Is(TokenKind::kKwConstraint) ||
      (t.Is(TokenKind::kKwStatic) && Peek(1).Is(TokenKind::kKwConstraint))) {
    const bool is_static = Match(TokenKind::kKwStatic);
    SV_ASSIGN_OR_RETURN(ConstraintDecl constr_decl, ParseConstraintDecl(is_static, false));
    const SourceLoc loc = constr_decl.loc;
    items.push_back(ModuleItem{.node = std::move(constr_decl), .loc = loc});
    return OkStatus();
  }
  if (t.Is(TokenKind::kKwCovergroup)) {
    SV_ASSIGN_OR_RETURN(CovergroupDecl cg, ParseCovergroupDecl());
    const SourceLoc loc = cg.loc;
    items.push_back(ModuleItem{.node = std::move(cg), .loc = loc});
    return OkStatus();
  }
  if (t.Is(TokenKind::kKwModport)) {
    return ParseModportDecl(items);
  }
  if (t.Is(TokenKind::kKwClocking) || ((t.Is(TokenKind::kKwDefault) || CheckIdentKw("global")) &&
                                       Peek(1).Is(TokenKind::kKwClocking))) {
    return ParseClockingDecl(items);
  }
  if (t.Is(TokenKind::kKwDefault) && Peek(1).Is(TokenKind::kKwDisable) &&
      Peek(2).Is(TokenKind::kKwIff)) {
    // IEEE 1800-2023 §16.15 `default disable iff expr;` (parentheses are optional).
    Advance();  // 'default'
    Advance();  // 'disable'
    Advance();  // 'iff'
    SV_ASSIGN_OR_RETURN(ExprPtr ignored_dis, ParseExpr());
    (void)ignored_dis;
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return OkStatus();
  }
  if (CheckIdentKw("timeunit") || CheckIdentKw("timeprecision")) {
    // IEEE 1800-2023 §3.14.2.2 `timeunit 1ns [/ 1ps];` / `timeprecision 1ps;`.
    Advance();
    if (!Check(TokenKind::kTimeLiteral)) {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile,
          sv::Format("expected time literal in timeunit/timeprecision, got '{}'", Peek().text),
          Peek().loc));
    }
    Advance();
    if (Match(TokenKind::kSlash)) {
      if (!Check(TokenKind::kTimeLiteral)) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile,
            sv::Format("expected time precision literal after '/', got '{}'", Peek().text),
            Peek().loc));
      }
      Advance();
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return OkStatus();
  }
  if (CheckIdentKw("defparam")) {
    // IEEE 1800-2023 §23.10.1 `defparam hier.path = expr [, ...];`.
    Advance();
    do {
      SV_ASSIGN_OR_RETURN(ExprPtr lhs, ParsePrimaryAndPostfix());
      (void)lhs;
      SV_RETURN_IF_ERROR(Expect(TokenKind::kAssign, "'=' in defparam"));
      SV_ASSIGN_OR_RETURN(ExprPtr rhs, ParseExpr());
      (void)rhs;
    } while (Match(TokenKind::kComma));
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return OkStatus();
  }
  if (CheckIdentKw("specify")) {
    // IEEE 1800-2023 §30–§31 `specify ... endspecify`.
    Advance();
    while (!AtEof() && !CheckIdentKw("endspecify")) {
      Advance();
    }
    if (!CheckIdentKw("endspecify")) {
      return std::unexpected(Error::Make(ErrorCode::kCompile, "expected 'endspecify'", Peek().loc));
    }
    Advance();
    return OkStatus();
  }
  if (CheckIdentKw("specparam")) {
    Advance();
    while (!AtEof() && !Match(TokenKind::kSemicolon)) {
      Advance();
    }
    return OkStatus();
  }
  if (t.Is(TokenKind::kKwModule) || CheckIdentKw("macromodule") || t.Is(TokenKind::kKwProgram) ||
      (t.Is(TokenKind::kKwInterface) && !Peek(1).Is(TokenKind::kKwClass))) {
    // IEEE 1800-2023 §23.4 nested module/program/interface declaration inside a module body.
    SV_ASSIGN_OR_RETURN(ModuleDecl nested, ParseModuleDecl());
    nested.is_nested = true;
    nested_modules_.push_back(std::move(nested));
    return OkStatus();
  }
  if (CheckIdentKw("checker")) {
    SV_ASSIGN_OR_RETURN(ModuleDecl nested, ParseCheckerDecl());
    nested.is_nested = true;
    nested_modules_.push_back(std::move(nested));
    return OkStatus();
  }
  if (t.Is(TokenKind::kSystemIdent) &&
      (t.text == "$fatal" || t.text == "$error" || t.text == "$warning" || t.text == "$info")) {
    // IEEE 1800-2023 §20.11 elaboration-time severity system task in module/generate body.
    Advance();
    if (Match(TokenKind::kLParen)) {
      if (!Check(TokenKind::kRParen)) {
        do {
          SV_ASSIGN_OR_RETURN(ExprPtr ignored_arg, ParseExpr());
          (void)ignored_arg;
        } while (Match(TokenKind::kComma));
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return OkStatus();
  }
  if (t.Is(TokenKind::kKwAssign)) {
    return ParseContinuousAssign(items);
  }
  if (t.Is(TokenKind::kKwInitial) || t.Is(TokenKind::kKwFinal) || t.Is(TokenKind::kKwAlways) ||
      t.Is(TokenKind::kKwAlwaysComb) || t.Is(TokenKind::kKwAlwaysFf) ||
      t.Is(TokenKind::kKwAlwaysLatch)) {
    return ParseProcessDecl(items);
  }
  if (IsGateKindToken(t.kind)) {
    return ParseGateInstDecl(items);
  }
  if (t.Is(TokenKind::kKwGenvar)) {
    return ParseGenvarDecl(items);
  }
  if (t.Is(TokenKind::kKwGenerate)) {
    Advance();
    while (!AtEof() && !Check(TokenKind::kKwEndgenerate)) {
      if (Match(TokenKind::kSemicolon)) {
        continue;
      }
      if (auto gst = ParseModuleItem(items); !gst.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(gst).error());
        }
        RecordError(gst.error());
        Synchronize(SyncScope::kGenerate);
        if (Check(TokenKind::kKwEndmodule) || Check(TokenKind::kKwEndinterface) ||
            Check(TokenKind::kKwEndprogram)) {
          break;
        }
      }
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kKwEndgenerate, "'endgenerate'"));
    return OkStatus();
  }
  if (t.Is(TokenKind::kKwIf)) {
    return ParseGenerateIf(items);
  }
  if (t.Is(TokenKind::kKwFor)) {
    return ParseGenerateFor(items);
  }
  if (t.Is(TokenKind::kKwCase) || t.Is(TokenKind::kKwCasex) || t.Is(TokenKind::kKwCasez)) {
    return ParseGenerateCase(items);
  }

  if (t.Is(TokenKind::kKwProperty) || t.Is(TokenKind::kKwSequence)) {
    return ParseSvaNamedDecl(items);
  }
  if (t.Is(TokenKind::kKwAssert) || t.Is(TokenKind::kKwAssume) || t.Is(TokenKind::kKwCover) ||
      (CheckIdentKw("restrict") && Peek(1).Is(TokenKind::kKwProperty))) {
    return ParseConcurrentAssertDecl(items, "");
  }
  if (t.Is(TokenKind::kIdent) && Peek(1).Is(TokenKind::kColon) &&
      (Peek(2).Is(TokenKind::kKwAssert) || Peek(2).Is(TokenKind::kKwAssume) ||
       Peek(2).Is(TokenKind::kKwCover) ||
       (Peek(2).Is(TokenKind::kIdent) && Peek(2).text == "restrict" &&
        Peek(3).Is(TokenKind::kKwProperty)))) {
    const std::string lbl = Advance().text;
    Advance();  // ':'
    return ParseConcurrentAssertDecl(items, lbl);
  }
  if (IsSwitchOrPullPrimitiveAhead()) {
    return ParseSwitchOrPullInstDecl();
  }

  // Variable / net declaration starting with qualifier or built-in type.
  if (t.Is(TokenKind::kKwConst) || t.Is(TokenKind::kKwStatic) || t.Is(TokenKind::kKwAutomatic) ||
      IsBuiltinTypeStart(t.kind) || CheckIdentKw("wreal") || CheckIdentKw("interconnect")) {
    return ParseVarDeclListInto(items);
  }

  // IEEE 1800-2023 §23.11 `bind target [: inst_list] checker_or_mod #(...) inst (...);`
  if (LooksLikeBindDecl()) {
    return ParseBindDecl(items);
  }

  // Disambiguate module/interface instantiation vs named-type variable declaration.
  if (t.Is(TokenKind::kIdent)) {
    if (LooksLikeModuleInst()) {
      return ParseModuleInstDecl(items);
    }
    return ParseVarDeclListInto(items);
  }

  return std::unexpected(
      Error::Make(ErrorCode::kCompile,
                  sv::Format("unexpected token '{}' in module/package body", t.text), t.loc));
}

}  // namespace detail

Result<CompilationUnit> ParseTokens(const PreprocessOutput& preprocessed, FeatureFlags features,
                                    const SourceManager* sources, DiagnosticBag* diags) {
  detail::Parser parser(preprocessed.tokens, features, sources, diags);
  return parser.ParseCompilationUnit(preprocessed.timescale);
}

Result<CompilationUnit> ParseSourceString(SourceManager& sources, std::string virtual_path,
                                          std::string content, PreprocessOptions pp_opts,
                                          FeatureFlags features, DiagnosticBag* diags) {
  const uint32_t fid = sources.AddBuffer(std::move(virtual_path), std::move(content));
  if (diags != nullptr && pp_opts.diagnostics == nullptr) {
    pp_opts.diagnostics = diags;
  }
  Preprocessor pp(sources, std::move(pp_opts));
  SV_ASSIGN_OR_RETURN(PreprocessOutput out, pp.PreprocessFiles({fid}));
  auto cu = ParseTokens(out, features, &sources, diags);
  if (diags != nullptr && diags->HasErrors()) {
    return std::unexpected(diags->FirstError());
  }
  return cu;
}

}  // namespace sv::syntax
