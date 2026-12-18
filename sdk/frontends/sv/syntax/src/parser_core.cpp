#include <algorithm>
#include <cstdlib>

#include "parser_internal.hpp"
#include "sv/base/format.hpp"

namespace sv::syntax {

namespace detail {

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
  const size_t errs_before = (diags_ != nullptr) ? diags_->ErrorCount() : 0u;
  SV_ASSIGN_OR_RETURN(CompilationUnit cu, ParseCompilationUnitImpl(timescale));
  if (diags_ != nullptr && diags_->ErrorCount() > errs_before) {
    return std::unexpected(diags_->FirstError());
  }
  return cu;
}

RecoveringParseResult Parser::ParseCompilationUnitRecovering(Timescale timescale) {
  const size_t errs_before = (diags_ != nullptr) ? diags_->ErrorCount() : 0u;
  auto res = ParseCompilationUnitImpl(timescale);
  CompilationUnit cu;
  if (res.has_value()) {
    cu = std::move(*res);
  } else {
    RecordError(res.error());
  }
  const bool had_errors =
      !res.has_value() || (diags_ != nullptr && diags_->ErrorCount() > errs_before);
  return RecoveringParseResult{.unit = std::move(cu), .had_errors = had_errors};
}

Result<CompilationUnit> Parser::ParseCompilationUnitImpl(Timescale timescale) {
  CompilationUnit cu;
  cu.timescale = timescale;
  unit_timeunit_exp_.reset();
  unit_timeprecision_exp_.reset();
  active_timeunit_exp_ = &unit_timeunit_exp_;
  active_timeprecision_exp_ = &unit_timeprecision_exp_;

  while (!AtEof()) {
    const size_t loop_pos = pos_;
    if (auto g = CheckUnsupportedGuard(); !g.has_value()) {
      if (!Recovering()) {
        return std::unexpected(std::move(g).error());
      }
      RecordError(g.error());
      Synchronize(SyncScope::kTopLevel);
      if (pos_ == loop_pos) {
        Advance();
      }
      continue;
    }
    if (Check(TokenKind::kKwExtern) &&
        (Peek(1).Is(TokenKind::kKwModule) || Peek(1).Is(TokenKind::kKwInterface) ||
         Peek(1).Is(TokenKind::kKwProgram) ||
         (Peek(1).Is(TokenKind::kIdent) && Peek(1).text == "macromodule"))) {
      auto ext_mod = ParseExternDesignElem();
      if (!ext_mod.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(ext_mod).error());
        }
        RecordError(ext_mod.error());
        Synchronize(SyncScope::kTopLevel);
        continue;
      }
      cu.modules.push_back(std::move(*ext_mod));
    } else if (Check(TokenKind::kKwModule) || CheckIdentKw("macromodule") ||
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
      if (auto ed = RequireFeature(LrmFeature::kSv2009Checker, "'checker' declaration", Peek().loc);
          !ed.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(ed).error());
        }
        RecordError(ed.error());
        Synchronize(SyncScope::kTopLevel);
        continue;
      }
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
      const SpanAnchor pstart = MarkSpan();
      Advance();
      SV_ASSIGN_OR_RETURN(std::string pname, ExpectIdent("primitive name"));
      ModuleDecl udp;
      udp.is_primitive = true;
      udp.name = std::move(pname);
      udp.loc = pstart.loc;
      UdpData udp_data;
      if (Match(TokenKind::kLParen)) {
        if (!Check(TokenKind::kRParen)) {
          PortDir sticky_dir = PortDir::kInput;
          do {
            if (IsDirectionToken(Peek().kind)) {
              sticky_dir = TokenToPortDir(Advance().kind);
            }
            if (Check(TokenKind::kKwReg)) {
              udp_data.is_sequential = true;
              Advance();
            } else if (Check(TokenKind::kKwLogic) || Check(TokenKind::kKwWire)) {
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
        if (Check(TokenKind::kKwOutput) || Check(TokenKind::kKwInput) || Check(TokenKind::kKwReg)) {
          const bool is_reg_decl = Check(TokenKind::kKwReg);
          const bool is_out_decl = Check(TokenKind::kKwOutput);
          Advance();
          if (Match(TokenKind::kKwReg)) {
            udp_data.is_sequential = true;
          }
          if (is_reg_decl) {
            udp_data.is_sequential = true;
          }
          while (!AtEof() && !Check(TokenKind::kSemicolon)) {
            if (Check(TokenKind::kIdent)) {
              const std::string pnm = Advance().text;
              for (PortDecl& pd : udp.ports) {
                if (pd.name == pnm && is_out_decl) {
                  pd.dir = PortDir::kOutput;
                }
              }
            } else {
              Advance();
            }
          }
          (void)Match(TokenKind::kSemicolon);
        } else if (Match(TokenKind::kKwInitial)) {
          if (Check(TokenKind::kIdent)) {
            Advance();
          }
          (void)Match(TokenKind::kAssign);
          if (!AtEof() && !Check(TokenKind::kSemicolon)) {
            const std::string val_txt = Advance().text;
            if (!val_txt.empty()) {
              const char last_ch =
                  static_cast<char>(std::tolower(static_cast<unsigned char>(val_txt.back())));
              if (last_ch == '0' || last_ch == '1' || last_ch == 'x') {
                udp_data.initial_value = last_ch;
              }
            }
          }
          while (!AtEof() && !Check(TokenKind::kSemicolon) && !CheckIdentKw("endprimitive")) {
            Advance();
          }
          (void)Match(TokenKind::kSemicolon);
        } else if (CheckIdentKw("table")) {
          Advance();  // 'table'
          while (!AtEof() && !CheckIdentKw("endtable") && !CheckIdentKw("endprimitive")) {
            if (Match(TokenKind::kSemicolon)) {
              continue;
            }
            UdpTableRow row;
            row.loc = Peek().loc;
            std::vector<std::vector<std::string>> cols(1u);
            while (!AtEof() && !Check(TokenKind::kSemicolon) && !CheckIdentKw("endtable") &&
                   !CheckIdentKw("endprimitive")) {
              if (Match(TokenKind::kColon)) {
                cols.emplace_back();
                continue;
              }
              if (Match(TokenKind::kLParen)) {
                std::string edge = "(";
                while (!AtEof() && !Check(TokenKind::kRParen) && !Check(TokenKind::kSemicolon) &&
                       !CheckIdentKw("endtable")) {
                  edge += Advance().text;
                }
                if (Match(TokenKind::kRParen)) {
                  edge.push_back(')');
                }
                cols.back().push_back(std::move(edge));
                continue;
              }
              const std::string raw = Advance().text;
              // Split multi-char literal tokens like `01` only when needed; single symbols stay
              // intact.
              if (raw.size() > 1u && std::all_of(raw.begin(), raw.end(), [](char c) {
                    return c == '0' || c == '1' || c == 'x' || c == 'X' || c == '?' || c == 'b' ||
                           c == 'B';
                  })) {
                for (char c : raw) {
                  cols.back().push_back(std::string(1u, c));
                }
              } else {
                cols.back().push_back(raw);
              }
            }
            (void)Match(TokenKind::kSemicolon);
            if (cols.size() == 2u && !cols[1].empty()) {
              row.inputs = std::move(cols[0]);
              row.output = std::move(cols[1].front());
              udp_data.rows.push_back(std::move(row));
            } else if (cols.size() >= 3u && !cols[1].empty() && !cols[2].empty()) {
              udp_data.is_sequential = true;
              row.inputs = std::move(cols[0]);
              row.state = std::move(cols[1].front());
              row.output = std::move(cols[2].front());
              udp_data.rows.push_back(std::move(row));
            }
          }
          if (CheckIdentKw("endtable")) {
            Advance();
          }
        } else {
          Advance();
        }
      }
      if (CheckIdentKw("endprimitive")) {
        Advance();
        ConsumeOptionalEndLabel();
      }
      udp.udp = std::move(udp_data);
      udp.span = SpanFrom(pstart);
      cu.modules.push_back(std::move(udp));
    } else if (CheckIdentKw("config") && Peek(1).Is(TokenKind::kIdent) &&
               Peek(2).Is(TokenKind::kSemicolon)) {
      auto cfg = ParseConfigDecl();
      if (!cfg.has_value()) {
        if (!Recovering()) {
          return std::unexpected(std::move(cfg).error());
        }
        RecordError(cfg.error());
        Synchronize(SyncScope::kTopLevel);
        continue;
      }
      cu.configs.push_back(std::move(*cfg));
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
        if (pos_ == loop_pos) {
          Advance();
        }
        continue;
      }
    }
  }
  for (ModuleDecl& nested : nested_modules_) {
    cu.modules.push_back(std::move(nested));
  }
  nested_modules_.clear();
  cu.unit_timeunit_exp = unit_timeunit_exp_;
  cu.unit_timeprecision_exp = unit_timeprecision_exp_;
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

Status Parser::RequireEdition(LrmEdition min_edition, std::string_view construct,
                              SourceLoc loc) const {
  if (!features_.edition_policy.IsEditionEnabled(features_.edition)) {
    return std::unexpected(Error::Make(
        ErrorCode::kUnsupportedConstruct,
        sv::Format("{} is disabled by the active EditionPolicy", LrmEditionName(features_.edition)),
        loc));
  }
  if (static_cast<uint16_t>(features_.edition) < static_cast<uint16_t>(min_edition)) {
    return std::unexpected(
        Error::Make(ErrorCode::kUnsupportedConstruct,
                    sv::Format("{} requires {} or later (active edition: {})", construct,
                               LrmEditionName(min_edition), LrmEditionName(features_.edition)),
                    loc));
  }
  return OkStatus();
}

Status Parser::RequireFeature(LrmFeature feature, std::string_view construct, SourceLoc loc) const {
  if (!features_.edition_policy.IsEditionEnabled(features_.edition)) {
    return std::unexpected(Error::Make(
        ErrorCode::kUnsupportedConstruct,
        sv::Format("{} is disabled by the active EditionPolicy", LrmEditionName(features_.edition)),
        loc));
  }
  if (!features_.edition_policy.Supports(features_.edition, feature)) {
    const LrmEdition min_ed = FeatureMinEdition(feature);
    if ((features_.edition_policy.disabled_features & FeatureBit(feature)) != 0u) {
      return std::unexpected(
          Error::Make(ErrorCode::kUnsupportedConstruct,
                      sv::Format("{} is disabled by the active EditionPolicy", construct), loc));
    }
    return std::unexpected(
        Error::Make(ErrorCode::kUnsupportedConstruct,
                    sv::Format("{} requires {} or later (active edition: {})", construct,
                               LrmEditionName(min_ed), LrmEditionName(features_.edition)),
                    loc));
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
  const SpanAnchor start = MarkSpan();
  const Token kw = Advance();  // 'package'
  // Optional `automatic` / `static` lifetime qualifier on package.
  bool pkg_is_automatic = false;
  if (Match(TokenKind::kKwAutomatic)) {
    pkg_is_automatic = true;
  } else {
    (void)Match(TokenKind::kKwStatic);
  }
  SV_ASSIGN_OR_RETURN(std::string name, ExpectIdent("package name"));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  PackageDecl pkg;
  pkg.is_automatic = pkg_is_automatic;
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
  if (auto est = Expect(TokenKind::kKwEndpackage, "'endpackage'"); !est.has_value()) {
    if (!Recovering()) {
      return std::unexpected(std::move(est).error());
    }
    RecordError(est.error());
    pkg.span = SpanFrom(start);
    return pkg;
  }
  ConsumeOptionalEndLabel();
  pkg.span = SpanFrom(start);
  return pkg;
}

Result<ModuleDecl> Parser::ParseModuleDecl() {
  const size_t start_tok_idx = pos_;
  const SpanAnchor start = MarkSpan();
  const Token kw = Advance();  // 'module' | 'interface' | 'program'
  ModuleDecl mod;
  mod.is_interface = kw.Is(TokenKind::kKwInterface);
  mod.is_program = kw.Is(TokenKind::kKwProgram);
  mod.is_cell = IsInCelldefine(start_tok_idx);
  mod.loc = kw.loc;
  std::optional<int32_t> mod_tu;
  std::optional<int32_t> mod_tp;
  auto* const prev_tu = active_timeunit_exp_;
  auto* const prev_tp = active_timeprecision_exp_;
  active_timeunit_exp_ = &mod_tu;
  active_timeprecision_exp_ = &mod_tp;
  auto finalize_mod_ts = [&]() {
    active_timeunit_exp_ = prev_tu;
    active_timeprecision_exp_ = prev_tp;
    const std::optional<Timescale> pp_ts = ActiveTimescale(start_tok_idx);
    const std::optional<int32_t> eff_u =
        mod_tu.has_value()
            ? mod_tu
            : (unit_timeunit_exp_.has_value()
                   ? unit_timeunit_exp_
                   : (pp_ts.has_value() ? std::optional<int32_t>(pp_ts->unit_exp) : std::nullopt));
    const std::optional<int32_t> eff_p =
        mod_tp.has_value()
            ? mod_tp
            : (unit_timeprecision_exp_.has_value()
                   ? unit_timeprecision_exp_
                   : (pp_ts.has_value() ? std::optional<int32_t>(pp_ts->precision_exp) : eff_u));
    if (eff_u.has_value() && eff_p.has_value()) {
      mod.timescale = Timescale{.unit_exp = *eff_u, .precision_exp = *eff_p};
    } else if (eff_p.has_value()) {
      mod.timescale = Timescale{.unit_exp = std::max(-9, *eff_p), .precision_exp = *eff_p};
    }
  };

  if (Match(TokenKind::kKwAutomatic)) {
    mod.is_automatic = true;
  } else {
    (void)Match(TokenKind::kKwStatic);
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
    finalize_mod_ts();
    if (!Recovering()) {
      return std::unexpected(std::move(est).error());
    }
    RecordError(est.error());
    mod.span = SpanFrom(start);
    return mod;
  }
  ConsumeOptionalEndLabel();
  finalize_mod_ts();
  mod.span = SpanFrom(start);
  return mod;
}

Result<ModuleDecl> Parser::ParseExternDesignElem() {
  SV_RETURN_IF_ERROR(RequireFeature(LrmFeature::kSv2005ExternDesignElem,
                                    "'extern' module/interface/program declaration", Peek().loc));
  const SpanAnchor start = MarkSpan();
  const Token ext_kw = Advance();  // 'extern'
  const Token kw = Advance();      // 'module' | 'macromodule' | 'interface' | 'program'
  ModuleDecl mod;
  mod.is_extern = true;
  mod.is_interface = kw.Is(TokenKind::kKwInterface);
  mod.is_program = kw.Is(TokenKind::kKwProgram);
  mod.loc = ext_kw.loc;

  if (Match(TokenKind::kKwAutomatic)) {
    mod.is_automatic = true;
  } else {
    (void)Match(TokenKind::kKwStatic);
  }
  SV_ASSIGN_OR_RETURN(mod.name, ExpectIdent("extern module/interface/program name"));

  while (Check(TokenKind::kKwImport)) {
    SV_RETURN_IF_ERROR(ParseImportDecl(mod.items));
  }
  if (Match(TokenKind::kHash)) {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    SV_RETURN_IF_ERROR(ParseParamPortList(mod.params));
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  if (Match(TokenKind::kLParen)) {
    if (!Check(TokenKind::kRParen)) {
      if (Match(TokenKind::kDotStar)) {
        // IEEE 1800-2023 §23.2.1 `extern module m (.*);`
      } else {
        SV_RETURN_IF_ERROR(ParsePortList(mod.ports));
      }
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  mod.span = SpanFrom(start);
  return mod;
}

Status Parser::ParseParamPortList(CompactVector<ParamDecl>& out) {
  if (Check(TokenKind::kRParen)) {
    return OkStatus();
  }
  return ParseParamPortList(out.MutableVec());
}

Status Parser::ParseParamPortList(std::vector<ParamDecl>& out) {
  bool last_local = false;
  bool last_is_type = false;
  TypeParamRestriction last_restriction = TypeParamRestriction::kNone;
  DataType last_type;
  while (!AtEof() && !Check(TokenKind::kRParen)) {
    const SourceLoc loc = Peek().loc;
    if (Match(TokenKind::kKwParameter)) {
      last_local = false;
      last_is_type = false;
      last_restriction = TypeParamRestriction::kNone;
      last_type = DataType{};
    } else if (Match(TokenKind::kKwLocalparam)) {
      last_local = true;
      last_is_type = false;
      last_restriction = TypeParamRestriction::kNone;
      last_type = DataType{};
    }

    if (Check(TokenKind::kKwType) && !Peek(1).Is(TokenKind::kLParen)) {
      Advance();  // 'type'
      last_is_type = true;
      last_restriction = TypeParamRestriction::kNone;
      // IEEE 1800-2023 §6.20.3 restricted type parameter (`parameter type
      // enum|struct|union|class`).
      if (Check(TokenKind::kKwInterface) && Peek(1).Is(TokenKind::kKwClass)) {
        SV_RETURN_IF_ERROR(RequireFeature(LrmFeature::kSv2023RestrictedTypeParams,
                                          "restricted type parameter 'type interface class'",
                                          Peek().loc));
        Advance();
        Advance();
        last_restriction = TypeParamRestriction::kInterfaceClass;
      } else if (Check(TokenKind::kKwEnum) || Check(TokenKind::kKwStruct) ||
                 Check(TokenKind::kKwUnion) || Check(TokenKind::kKwClass)) {
        SV_RETURN_IF_ERROR(RequireFeature(LrmFeature::kSv2023RestrictedTypeParams,
                                          "restricted type parameter", Peek().loc));
        const Token rtok = Advance();
        if (rtok.Is(TokenKind::kKwEnum)) {
          last_restriction = TypeParamRestriction::kEnum;
        } else if (rtok.Is(TokenKind::kKwStruct)) {
          last_restriction = TypeParamRestriction::kStruct;
        } else if (rtok.Is(TokenKind::kKwUnion)) {
          last_restriction = TypeParamRestriction::kUnion;
        } else {
          last_restriction = TypeParamRestriction::kClass;
        }
      }
    } else if (last_is_type && (IsBuiltinTypeStart(Peek().kind) || Check(TokenKind::kLBracket))) {
      last_is_type = false;
      last_restriction = TypeParamRestriction::kNone;
    }

    if (last_is_type) {
      SV_ASSIGN_OR_RETURN(std::string pname, ExpectIdent("type parameter name"));
      ParamDecl p;
      p.is_localparam = last_local;
      p.is_type_param = true;
      p.type_restriction = last_restriction;
      p.name = std::move(pname);
      p.loc = loc;
      if (Match(TokenKind::kAssign)) {
        SV_ASSIGN_OR_RETURN(p.type, ParseDataType());
        p.has_default_type = true;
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
    return ParsePackageExportDecl(items);
  }
  if (t.Is(TokenKind::kKwExtern)) {
    // IEEE 1800-2023 §23.2.1 `extern module/interface/program` nested declaration.
    if (Peek(1).Is(TokenKind::kKwModule) || Peek(1).Is(TokenKind::kKwInterface) ||
        Peek(1).Is(TokenKind::kKwProgram) ||
        (Peek(1).Is(TokenKind::kIdent) && Peek(1).text == "macromodule")) {
      SV_ASSIGN_OR_RETURN(ModuleDecl ext_nested, ParseExternDesignElem());
      ext_nested.is_nested = true;
      nested_modules_.push_back(std::move(ext_nested));
      return OkStatus();
    }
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
    SV_RETURN_IF_ERROR(RequireFeature(LrmFeature::kSv2009DefaultDisableIff,
                                      "'default disable iff' declaration", Peek().loc));
    const SourceLoc kw_loc = Advance().loc;  // 'default'
    Advance();                               // 'disable'
    Advance();                               // 'iff'
    SV_ASSIGN_OR_RETURN(ExprPtr cond, ParseExpr());
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    items.push_back(ModuleItem{
        .node = DefaultDisableIffDecl{.cond = std::move(cond), .loc = kw_loc},
        .loc = kw_loc,
    });
    return OkStatus();
  }
  if (CheckIdentKw("timeunit") || CheckIdentKw("timeprecision")) {
    // IEEE 1800-2023 §3.14.2.2 `timeunit 1ns [/ 1ps];` / `timeprecision 1ps;`.
    auto parse_time_exp = [](std::string_view lit) -> std::optional<int32_t> {
      size_t digits = 0;
      while (digits < lit.size() && std::isdigit(static_cast<unsigned char>(lit[digits])) != 0) {
        ++digits;
      }
      int32_t mag = 0;
      const std::string_view m = lit.substr(0, digits);
      if (m == "1") {
        mag = 0;
      } else if (m == "10") {
        mag = 1;
      } else if (m == "100") {
        mag = 2;
      } else {
        return std::nullopt;
      }
      const std::string_view u = lit.substr(digits);
      int32_t base = 0;
      if (u == "s") {
        base = 0;
      } else if (u == "ms") {
        base = -3;
      } else if (u == "us") {
        base = -6;
      } else if (u == "ns") {
        base = -9;
      } else if (u == "ps") {
        base = -12;
      } else if (u == "fs") {
        base = -15;
      } else {
        return std::nullopt;
      }
      return base + mag;
    };
    const bool is_unit = CheckIdentKw("timeunit");
    Advance();
    if (!Check(TokenKind::kTimeLiteral)) {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile,
          sv::Format("expected time literal in timeunit/timeprecision, got '{}'", Peek().text),
          Peek().loc));
    }
    const Token first_lit = Advance();
    const std::optional<int32_t> first_exp = parse_time_exp(first_lit.text);
    if (is_unit) {
      if (active_timeunit_exp_ != nullptr && first_exp.has_value() &&
          !active_timeunit_exp_->has_value()) {
        *active_timeunit_exp_ = *first_exp;
      }
    } else {
      if (active_timeprecision_exp_ != nullptr && first_exp.has_value() &&
          !active_timeprecision_exp_->has_value()) {
        *active_timeprecision_exp_ = *first_exp;
      }
    }
    if (Match(TokenKind::kSlash)) {
      if (!Check(TokenKind::kTimeLiteral)) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile,
            sv::Format("expected time precision literal after '/', got '{}'", Peek().text),
            Peek().loc));
      }
      const Token prec_lit = Advance();
      const std::optional<int32_t> prec_exp = parse_time_exp(prec_lit.text);
      if (active_timeprecision_exp_ != nullptr && prec_exp.has_value() &&
          !active_timeprecision_exp_->has_value()) {
        *active_timeprecision_exp_ = *prec_exp;
      }
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    return OkStatus();
  }
  if (CheckIdentKw("defparam")) {
    return ParseDefparamDecl(items);
  }
  if (CheckIdentKw("specify")) {
    return ParseSpecifyBlock(items);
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
    SV_RETURN_IF_ERROR(
        RequireFeature(LrmFeature::kSv2009Checker, "'checker' declaration", Peek().loc));
    SV_ASSIGN_OR_RETURN(ModuleDecl nested, ParseCheckerDecl());
    nested.is_nested = true;
    nested_modules_.push_back(std::move(nested));
    return OkStatus();
  }
  if (t.Is(TokenKind::kSystemIdent) &&
      (t.text == "$fatal" || t.text == "$error" || t.text == "$warning" || t.text == "$info")) {
    // IEEE 1800-2023 §20.11 elaboration-time severity system task in module/generate body.
    const Token kw = Advance();
    ElabSeverityDecl sev;
    sev.loc = kw.loc;
    if (kw.text == "$fatal") {
      sev.severity = ElabSeverityDecl::Severity::kFatal;
    } else if (kw.text == "$error") {
      sev.severity = ElabSeverityDecl::Severity::kError;
    } else if (kw.text == "$warning") {
      sev.severity = ElabSeverityDecl::Severity::kWarning;
    } else {
      sev.severity = ElabSeverityDecl::Severity::kInfo;
    }
    if (Match(TokenKind::kLParen)) {
      if (!Check(TokenKind::kRParen)) {
        do {
          SV_ASSIGN_OR_RETURN(ExprPtr arg, ParseExpr());
          sev.args.push_back(std::move(arg));
        } while (Match(TokenKind::kComma));
      }
      SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    items.push_back(ModuleItem{.node = std::move(sev), .loc = kw.loc});
    return OkStatus();
  }
  if (CheckIdentKw("alias")) {
    return ParseAliasDecl(items);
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
  if (t.Is(TokenKind::kKwBegin)) {
    return ParseGenerateBlock(items);
  }
  if (t.Is(TokenKind::kIdent) && Peek(1).Is(TokenKind::kColon) && Peek(2).Is(TokenKind::kKwBegin)) {
    std::string lbl = Advance().text;
    Advance();  // ':'
    return ParseGenerateBlock(items, std::move(lbl));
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
    return ParseSwitchOrPullInstDecl(items);
  }

  // IEEE 1800-2023 §17.7 free random checker variables (`rand bit x;`).
  if (t.Is(TokenKind::kKwRand)) {
    Advance();
    const size_t before = items.size();
    SV_RETURN_IF_ERROR(ParseVarDeclListInto(items));
    for (size_t idx = before; idx < items.size(); ++idx) {
      if (auto* vd = std::get_if<VarDecl>(&items[idx].node); vd != nullptr) {
        vd->rand_qual = AstRandQual::kRand;
      }
    }
    return OkStatus();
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

Result<TimingCheckEvent> Parser::ParseTimingCheckEvent() {
  TimingCheckEvent ev;
  ev.loc = Peek().loc;
  if (Match(TokenKind::kKwPosedge)) {
    ev.edge = TimingCheckEvent::Edge::kPosedge;
  } else if (Match(TokenKind::kKwNegedge)) {
    ev.edge = TimingCheckEvent::Edge::kNegedge;
  } else if (CheckIdentKw("edge")) {
    Advance();
    ev.edge = TimingCheckEvent::Edge::kEdge;
    if (Match(TokenKind::kLBracket)) {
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
  }
  if (Check(TokenKind::kIdent)) {
    ev.signal = Advance().text;
    // Optional constant bit/part select on terminal (e.g. `d[0]`).
    if (Match(TokenKind::kLBracket)) {
      ev.signal.push_back('[');
      int depth = 1;
      while (!AtEof() && depth > 0) {
        if (Check(TokenKind::kLBracket)) {
          ++depth;
        } else if (Check(TokenKind::kRBracket)) {
          --depth;
        }
        ev.signal += Advance().text;
      }
    }
  }
  // Optional `&&& timing_check_condition` (lexed as a single `&&&` `kAmpAmp` token or `&&` + `&`).
  const bool is_triple_amp = Check(TokenKind::kAmpAmp) && Peek().text == "&&&";
  const bool is_split_triple_amp =
      !is_triple_amp && Check(TokenKind::kAmpAmp) && Peek(1).Is(TokenKind::kAmp);
  if (is_triple_amp || is_split_triple_amp) {
    Advance();
    if (is_split_triple_amp) {
      Advance();
    }
    int paren_depth = 0;
    while (!AtEof()) {
      if (paren_depth == 0 && (Check(TokenKind::kComma) || Check(TokenKind::kRParen))) {
        break;
      }
      if (Check(TokenKind::kLParen)) {
        ++paren_depth;
      } else if (Check(TokenKind::kRParen) && paren_depth > 0) {
        --paren_depth;
      }
      if (!ev.condition.empty()) {
        ev.condition.push_back(' ');
      }
      ev.condition += Advance().text;
    }
  }
  return ev;
}

Result<TimingCheckDecl> Parser::ParseTimingCheckDecl(TimingCheckKind kind, SourceLoc loc) {
  TimingCheckDecl decl;
  decl.kind = kind;
  decl.loc = loc;
  SV_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));

  auto parse_raw_opt_arg = [&]() -> std::pair<std::string, SourceLoc> {
    std::string raw;
    SourceLoc arg_loc = Peek().loc;
    int depth = 0;
    while (!AtEof()) {
      if (depth == 0 && (Check(TokenKind::kComma) || Check(TokenKind::kRParen))) {
        break;
      }
      if (Check(TokenKind::kLParen) || Check(TokenKind::kLBracket)) {
        ++depth;
      } else if ((Check(TokenKind::kRParen) || Check(TokenKind::kRBracket)) && depth > 0) {
        --depth;
      }
      raw += Advance().text;
    }
    return {std::move(raw), arg_loc};
  };

  auto parse_opt_expr = [&]() -> Result<ExprPtr> {
    if (Check(TokenKind::kComma) || Check(TokenKind::kRParen)) {
      return ExprPtr{};
    }
    return ParseExpr();
  };

  switch (kind) {
    case TimingCheckKind::kSetup: {
      // `$setup(data_event, reference_event, limit [, notifier]);`
      SV_ASSIGN_OR_RETURN(TimingCheckEvent data_ev, ParseTimingCheckEvent());
      decl.data_event = std::move(data_ev);
      SV_RETURN_IF_ERROR(Expect(TokenKind::kComma, "','"));
      SV_ASSIGN_OR_RETURN(decl.reference_event, ParseTimingCheckEvent());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kComma, "','"));
      SV_ASSIGN_OR_RETURN(decl.limit1, parse_opt_expr());
      if (Match(TokenKind::kComma)) {
        auto [notif, nloc] = parse_raw_opt_arg();
        decl.notifier = std::move(notif);
        decl.notifier_loc = nloc;
      }
      break;
    }
    case TimingCheckKind::kHold:
    case TimingCheckKind::kRecovery:
    case TimingCheckKind::kRemoval:
    case TimingCheckKind::kSkew:
    case TimingCheckKind::kTimeskew: {
      // `$(hold|recovery|removal|skew|timeskew)(reference_event, data_event, limit [, notifier
      // ...]);`
      SV_ASSIGN_OR_RETURN(decl.reference_event, ParseTimingCheckEvent());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kComma, "','"));
      SV_ASSIGN_OR_RETURN(TimingCheckEvent data_ev, ParseTimingCheckEvent());
      decl.data_event = std::move(data_ev);
      SV_RETURN_IF_ERROR(Expect(TokenKind::kComma, "','"));
      SV_ASSIGN_OR_RETURN(decl.limit1, parse_opt_expr());
      if (Match(TokenKind::kComma)) {
        auto [notif, nloc] = parse_raw_opt_arg();
        decl.notifier = std::move(notif);
        decl.notifier_loc = nloc;
      }
      break;
    }
    case TimingCheckKind::kSetuphold:
    case TimingCheckKind::kRecrem:
    case TimingCheckKind::kFullskew: {
      // `$(setuphold|recrem)(ref_ev, data_ev, limit1, limit2 [, notifier [, ts_cond [, tc_cond [,
      //                     delayed_ref [, delayed_data]]]]]);`
      SV_ASSIGN_OR_RETURN(decl.reference_event, ParseTimingCheckEvent());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kComma, "','"));
      SV_ASSIGN_OR_RETURN(TimingCheckEvent data_ev, ParseTimingCheckEvent());
      decl.data_event = std::move(data_ev);
      SV_RETURN_IF_ERROR(Expect(TokenKind::kComma, "','"));
      SV_ASSIGN_OR_RETURN(decl.limit1, parse_opt_expr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kComma, "','"));
      SV_ASSIGN_OR_RETURN(decl.limit2, parse_opt_expr());
      if (Match(TokenKind::kComma)) {
        auto [notif, nloc] = parse_raw_opt_arg();
        decl.notifier = std::move(notif);
        decl.notifier_loc = nloc;
      }
      if (Match(TokenKind::kComma)) {
        decl.timestamp_condition = parse_raw_opt_arg().first;
      }
      if (Match(TokenKind::kComma)) {
        decl.timecheck_condition = parse_raw_opt_arg().first;
      }
      if (Match(TokenKind::kComma)) {
        auto [dref, dloc] = parse_raw_opt_arg();
        decl.delayed_reference = std::move(dref);
        decl.delayed_reference_loc = dloc;
      }
      if (Match(TokenKind::kComma)) {
        auto [ddata, dloc] = parse_raw_opt_arg();
        decl.delayed_data = std::move(ddata);
        decl.delayed_data_loc = dloc;
      }
      break;
    }
    case TimingCheckKind::kWidth: {
      // `$width(reference_event, limit [, threshold [, notifier]]);`
      SV_ASSIGN_OR_RETURN(decl.reference_event, ParseTimingCheckEvent());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kComma, "','"));
      SV_ASSIGN_OR_RETURN(decl.limit1, parse_opt_expr());
      if (Match(TokenKind::kComma)) {
        SV_ASSIGN_OR_RETURN(decl.limit2, parse_opt_expr());
      }
      if (Match(TokenKind::kComma)) {
        auto [notif, nloc] = parse_raw_opt_arg();
        decl.notifier = std::move(notif);
        decl.notifier_loc = nloc;
      }
      break;
    }
    case TimingCheckKind::kPeriod: {
      // `$period(reference_event, limit [, notifier]);`
      SV_ASSIGN_OR_RETURN(decl.reference_event, ParseTimingCheckEvent());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kComma, "','"));
      SV_ASSIGN_OR_RETURN(decl.limit1, parse_opt_expr());
      if (Match(TokenKind::kComma)) {
        auto [notif, nloc] = parse_raw_opt_arg();
        decl.notifier = std::move(notif);
        decl.notifier_loc = nloc;
      }
      break;
    }
    case TimingCheckKind::kNochange: {
      // `$nochange(reference_event, data_event, start_offset, end_offset [, notifier]);`
      SV_ASSIGN_OR_RETURN(decl.reference_event, ParseTimingCheckEvent());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kComma, "','"));
      SV_ASSIGN_OR_RETURN(TimingCheckEvent data_ev, ParseTimingCheckEvent());
      decl.data_event = std::move(data_ev);
      SV_RETURN_IF_ERROR(Expect(TokenKind::kComma, "','"));
      SV_ASSIGN_OR_RETURN(decl.limit1, parse_opt_expr());
      SV_RETURN_IF_ERROR(Expect(TokenKind::kComma, "','"));
      SV_ASSIGN_OR_RETURN(decl.limit2, parse_opt_expr());
      if (Match(TokenKind::kComma)) {
        auto [notif, nloc] = parse_raw_opt_arg();
        decl.notifier = std::move(notif);
        decl.notifier_loc = nloc;
      }
      break;
    }
  }

  // Consume any trailing optional arguments gracefully before `)`.
  while (Match(TokenKind::kComma)) {
    (void)parse_raw_opt_arg();
  }
  SV_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  SV_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return decl;
}

Status Parser::ParseSpecifyBlock(std::vector<ModuleItem>& items) {
  const SourceLoc loc = Advance().loc;  // 'specify'
  SpecifyBlockDecl blk;
  blk.loc = loc;

  auto classify_tchk = [](std::string_view name) -> std::optional<TimingCheckKind> {
    if (name == "$setup")
      return TimingCheckKind::kSetup;
    if (name == "$hold")
      return TimingCheckKind::kHold;
    if (name == "$setuphold")
      return TimingCheckKind::kSetuphold;
    if (name == "$recovery")
      return TimingCheckKind::kRecovery;
    if (name == "$removal")
      return TimingCheckKind::kRemoval;
    if (name == "$recrem")
      return TimingCheckKind::kRecrem;
    if (name == "$width")
      return TimingCheckKind::kWidth;
    if (name == "$period")
      return TimingCheckKind::kPeriod;
    if (name == "$skew")
      return TimingCheckKind::kSkew;
    if (name == "$timeskew")
      return TimingCheckKind::kTimeskew;
    if (name == "$fullskew")
      return TimingCheckKind::kFullskew;
    if (name == "$nochange")
      return TimingCheckKind::kNochange;
    return std::nullopt;
  };

  auto parse_specify_path = [&](SourceLoc ploc, bool is_ifnone, std::string cond) -> Status {
    SpecifyPathDecl path;
    path.loc = ploc;
    path.is_ifnone = is_ifnone;
    path.condition = std::move(cond);
    if (!Match(TokenKind::kLParen)) {
      while (!AtEof() && !Check(TokenKind::kSemicolon) && !CheckIdentKw("endspecify")) {
        Advance();
      }
      (void)Match(TokenKind::kSemicolon);
      return OkStatus();
    }
    if (Match(TokenKind::kKwPosedge)) {
      path.edge = TimingCheckEvent::Edge::kPosedge;
    } else if (Match(TokenKind::kKwNegedge)) {
      path.edge = TimingCheckEvent::Edge::kNegedge;
    } else if (CheckIdentKw("edge")) {
      Advance();
      path.edge = TimingCheckEvent::Edge::kEdge;
    }
    bool seen_arrow = false;
    int depth = 1;
    while (!AtEof() && depth > 0) {
      if (Check(TokenKind::kLParen)) {
        ++depth;
        Advance();
        if (seen_arrow && depth == 2) {
          // Edge-sensitive destination `(q +: d)` / `(q -: d)` / `(q : d)`.
          std::string dst_tok;
          while (!AtEof() && depth > 1) {
            if (Check(TokenKind::kLParen)) {
              ++depth;
            } else if (Check(TokenKind::kRParen)) {
              --depth;
              Advance();
              if (depth == 1) {
                break;
              }
              continue;
            }
            if (Check(TokenKind::kPlusColon) || Check(TokenKind::kMinusColon) ||
                Check(TokenKind::kColon)) {
              path.polarity = Advance().text;
              while (!AtEof() && !Check(TokenKind::kRParen)) {
                if (!path.polarity.empty()) {
                  path.polarity.push_back(' ');
                }
                path.polarity += Advance().text;
              }
              continue;
            }
            if (!Check(TokenKind::kComma)) {
              path.dests.push_back(Advance().text);
            } else {
              Advance();
            }
          }
          continue;
        }
        continue;
      }
      if (Check(TokenKind::kRParen)) {
        --depth;
        Advance();
        continue;
      }
      if (Check(TokenKind::kStar) && Peek(1).Is(TokenKind::kGt)) {
        Advance();
        Advance();
        path.is_full = true;
        seen_arrow = true;
        continue;
      }
      if (Check(TokenKind::kEqArrow)) {
        Advance();
        path.is_full = false;
        seen_arrow = true;
        continue;
      }
      if ((Check(TokenKind::kPlus) || Check(TokenKind::kMinus)) &&
          (Peek(1).Is(TokenKind::kEqArrow) ||
           (Peek(1).Is(TokenKind::kStar) && Peek(2).Is(TokenKind::kGt)))) {
        path.polarity = Advance().text;
        continue;
      }
      if (Match(TokenKind::kComma)) {
        continue;
      }
      std::string term = Advance().text;
      if (Check(TokenKind::kLBracket)) {
        term += Advance().text;
        while (!AtEof() && !Check(TokenKind::kRBracket)) {
          term += Advance().text;
        }
        if (Check(TokenKind::kRBracket)) {
          term += Advance().text;
        }
      }
      if (!seen_arrow) {
        path.sources.push_back(std::move(term));
      } else {
        path.dests.push_back(std::move(term));
      }
    }
    if (Match(TokenKind::kAssign)) {
      while (!AtEof() && !Check(TokenKind::kSemicolon) && !CheckIdentKw("endspecify")) {
        if (!path.delays_text.empty()) {
          path.delays_text.push_back(' ');
        }
        path.delays_text += Advance().text;
      }
    }
    (void)Match(TokenKind::kSemicolon);
    blk.paths.push_back(std::move(path));
    return OkStatus();
  };

  while (!AtEof() && !CheckIdentKw("endspecify")) {
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    if (Check(TokenKind::kSystemIdent)) {
      if (const auto kind = classify_tchk(Peek().text); kind.has_value()) {
        const SourceLoc tloc = Advance().loc;
        SV_ASSIGN_OR_RETURN(TimingCheckDecl tc, ParseTimingCheckDecl(*kind, tloc));
        blk.timing_checks.push_back(std::move(tc));
        continue;
      }
    }
    if (CheckIdentKw("specparam")) {
      const SourceLoc sloc = Advance().loc;
      if (Check(TokenKind::kLBracket)) {
        while (!AtEof() && !Check(TokenKind::kRBracket)) {
          Advance();
        }
        (void)Match(TokenKind::kRBracket);
      }
      do {
        SpecparamDecl sp;
        sp.loc = Peek().loc;
        if (!Check(TokenKind::kIdent)) {
          break;
        }
        sp.name = Advance().text;
        sp.is_pathpulse = sp.name.starts_with("PATHPULSE$");
        if (Match(TokenKind::kAssign)) {
          int pdepth = 0;
          const size_t val_start = pos_;
          while (!AtEof() && !CheckIdentKw("endspecify")) {
            if (pdepth == 0 && (Check(TokenKind::kComma) || Check(TokenKind::kSemicolon))) {
              break;
            }
            if (Check(TokenKind::kLParen)) {
              ++pdepth;
            } else if (Check(TokenKind::kRParen) && pdepth > 0) {
              --pdepth;
            }
            if (!sp.value_text.empty()) {
              sp.value_text.push_back(' ');
            }
            sp.value_text += Advance().text;
          }
          const size_t val_end = pos_;
          if (!sp.is_pathpulse && val_end > val_start &&
              sp.value_text.find(':') == std::string::npos) {
            pos_ = val_start;
            if (auto ev = ParseExpr(); ev.has_value() && pos_ == val_end) {
              sp.value_expr = std::move(*ev);
            }
            pos_ = val_end;
          }
        }
        blk.specparams.push_back(std::move(sp));
      } while (Match(TokenKind::kComma));
      (void)Match(TokenKind::kSemicolon);
      (void)sloc;
      continue;
    }
    if (CheckIdentKw("pulsestyle_onevent") || CheckIdentKw("pulsestyle_ondetect") ||
        CheckIdentKw("showcancelled") || CheckIdentKw("noshowcancelled")) {
      const Token ptok = Advance();
      PulseStyleDecl ps;
      ps.loc = ptok.loc;
      if (ptok.text == "pulsestyle_onevent") {
        ps.kind = PulseStyleDecl::Kind::kOnevent;
      } else if (ptok.text == "pulsestyle_ondetect") {
        ps.kind = PulseStyleDecl::Kind::kOndetect;
      } else if (ptok.text == "showcancelled") {
        ps.kind = PulseStyleDecl::Kind::kShowcancelled;
      } else {
        ps.kind = PulseStyleDecl::Kind::kNoshowcancelled;
      }
      while (!AtEof() && !Check(TokenKind::kSemicolon) && !CheckIdentKw("endspecify")) {
        if (!Match(TokenKind::kComma)) {
          ps.outputs.push_back(Advance().text);
        }
      }
      (void)Match(TokenKind::kSemicolon);
      blk.pulse_styles.push_back(std::move(ps));
      continue;
    }
    if (Check(TokenKind::kKwIf)) {
      const SourceLoc ploc = Advance().loc;
      std::string cond;
      if (Match(TokenKind::kLParen)) {
        int cdepth = 1;
        while (!AtEof() && cdepth > 0) {
          if (Check(TokenKind::kLParen)) {
            ++cdepth;
          } else if (Check(TokenKind::kRParen)) {
            --cdepth;
            if (cdepth == 0) {
              Advance();
              break;
            }
          }
          if (!cond.empty()) {
            cond.push_back(' ');
          }
          cond += Advance().text;
        }
      }
      SV_RETURN_IF_ERROR(parse_specify_path(ploc, false, std::move(cond)));
      continue;
    }
    if (CheckIdentKw("ifnone")) {
      const SourceLoc ploc = Advance().loc;
      SV_RETURN_IF_ERROR(parse_specify_path(ploc, true, {}));
      continue;
    }
    if (Check(TokenKind::kLParen)) {
      SV_RETURN_IF_ERROR(parse_specify_path(Peek().loc, false, {}));
      continue;
    }
    while (!AtEof() && !Check(TokenKind::kSemicolon) && !CheckIdentKw("endspecify")) {
      Advance();
    }
    (void)Match(TokenKind::kSemicolon);
  }
  if (!CheckIdentKw("endspecify")) {
    return std::unexpected(Error::Make(ErrorCode::kCompile, "expected 'endspecify'", Peek().loc));
  }
  Advance();
  items.push_back(ModuleItem{.node = std::move(blk), .loc = loc});
  return OkStatus();
}

}  // namespace detail

Result<CompilationUnit> ParseTokens(const PreprocessOutput& preprocessed, FeatureFlags features,
                                    const SourceManager* sources, DiagnosticBag* diags) {
  if (!features.edition_policy.IsEditionEnabled(features.edition)) {
    const std::string msg = sv::Format(
        "{} is disabled by the active EditionPolicy (compile-time floor: {})",
        LrmEditionName(features.edition), LrmEditionName(EditionPolicy::CompileTimeMinEdition()));
    if (diags != nullptr) {
      diags->EmitError(DiagnosticCode::kElabDisabledEdition, msg, DiagnosticSpan{});
    }
    return std::unexpected(Error::Make(ErrorCode::kUnsupportedConstruct, msg));
  }
  detail::Parser parser(preprocessed.tokens, features, sources, diags, preprocessed.celldefines,
                        preprocessed.timescales);
  auto cu = parser.ParseCompilationUnit(preprocessed.timescale);
  if (diags != nullptr && !preprocessed.protected_regions.empty()) {
    RedactProtectedDiagnostics(*diags, preprocessed.protected_regions);
  }
  if (!cu.has_value()) {
    return std::unexpected(RedactProtectedError(cu.error(), preprocessed.protected_regions));
  }
  cu->default_nettype = preprocessed.default_nettype;
  return cu;
}

RecoveringParseResult ParseTokensRecovering(const PreprocessOutput& preprocessed,
                                            FeatureFlags features, const SourceManager* sources,
                                            DiagnosticBag& diags) {
  if (!features.edition_policy.IsEditionEnabled(features.edition)) {
    diags.EmitError(
        DiagnosticCode::kElabDisabledEdition,
        sv::Format("{} is disabled by the active EditionPolicy (compile-time floor: {})",
                   LrmEditionName(features.edition),
                   LrmEditionName(EditionPolicy::CompileTimeMinEdition())),
        DiagnosticSpan{});
    return RecoveringParseResult{.unit = CompilationUnit{}, .had_errors = true};
  }
  detail::Parser parser(preprocessed.tokens, features, sources, &diags, preprocessed.celldefines,
                        preprocessed.timescales);
  auto res = parser.ParseCompilationUnitRecovering(preprocessed.timescale);
  if (!preprocessed.protected_regions.empty()) {
    RedactProtectedDiagnostics(diags, preprocessed.protected_regions);
  }
  res.unit.default_nettype = preprocessed.default_nettype;
  return res;
}

Result<CompilationUnit> ParseSourceString(SourceManager& sources, std::string virtual_path,
                                          std::string content, PreprocessOptions pp_opts,
                                          FeatureFlags features, DiagnosticBag* diags) {
  const uint32_t fid = sources.AddBuffer(std::move(virtual_path), std::move(content));
  if (diags != nullptr && pp_opts.diagnostics == nullptr) {
    pp_opts.diagnostics = diags;
  }
  // Intersect caller's preprocess policy with parser's policy so disabling an edition in
  // `FeatureFlags::edition_policy` is automatically enforced on `` `begin_keywords `` too.
  pp_opts.edition_policy.enabled_editions = static_cast<EditionMask>(
      pp_opts.edition_policy.enabled_editions & features.edition_policy.enabled_editions);
  pp_opts.edition_policy.disabled_features |= features.edition_policy.disabled_features;
  if (pp_opts.edition_policy.default_edition == LrmEdition::kSv2023 &&
      features.edition != LrmEdition::kSv2023) {
    pp_opts.edition_policy.default_edition = features.edition;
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
