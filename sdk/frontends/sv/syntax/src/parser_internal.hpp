/// @file
/// @brief Internal `sv::syntax::detail::Parser` class declaration shared across all `parser_*.cpp`
/// TUs.
///
/// Invariant: internal to `sv::syntax`; never installed as a public header.

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "sv/syntax/parser.hpp"

namespace sv::syntax::detail {

bool IsDirectionToken(TokenKind k) noexcept;
PortDir TokenToPortDir(TokenKind k) noexcept;
bool IsNetKindToken(TokenKind k) noexcept;
NetKind TokenToNetKind(TokenKind k) noexcept;
bool IsBuiltinTypeStart(TokenKind k) noexcept;
bool IsGateKindToken(TokenKind k) noexcept;
GateKind TokenToGateKind(TokenKind k) noexcept;
std::optional<BinaryOp> TokenToCompoundOp(TokenKind k) noexcept;

struct InfixInfo {
  int prec = 0;
  BinaryOp op = BinaryOp::kAdd;
};

std::optional<InfixInfo> LookupInfix(TokenKind k) noexcept;

enum class SyncScope : uint8_t {
  kTopLevel,
  kModule,
  kGenerate,
  kPackage,
  kClass,
  kSubprogram,
  kStmtBlock,
  kBraceBlock,
};

struct SpanAnchor {
  SourceLoc loc = SourceLoc::Unknown();
  uint32_t byte_offset = 0;
};

class Parser {
 public:
  explicit Parser(std::span<const Token> tokens, FeatureFlags features = {},
                  const SourceManager* sources = nullptr, DiagnosticBag* diags = nullptr,
                  std::span<const std::pair<size_t, bool>> celldefines = {},
                  std::span<const std::pair<size_t, std::optional<Timescale>>> timescales = {})
      : tokens_(tokens),
        features_(features),
        sources_(sources),
        diags_(diags),
        celldefines_(celldefines),
        timescales_(timescales) {}

  Result<CompilationUnit> ParseCompilationUnit(Timescale timescale);
  RecoveringParseResult ParseCompilationUnitRecovering(Timescale timescale);

 private:
  Result<CompilationUnit> ParseCompilationUnitImpl(Timescale timescale);
  [[nodiscard]] bool Recovering() const noexcept { return diags_ != nullptr; }
  void RecordError(const Error& err);
  void Synchronize(SyncScope scope) noexcept;
  [[nodiscard]] bool IsOuterClosingToken(SyncScope scope, TokenKind k) const noexcept;
  [[nodiscard]] const Token& Peek(size_t offset = 0) const noexcept {
    const size_t idx = pos_ + offset;
    if (idx >= tokens_.size()) {
      return tokens_.back();
    }
    return tokens_[idx];
  }

  [[nodiscard]] bool AtEof() const noexcept { return Peek().IsEof(); }
  [[nodiscard]] bool Check(TokenKind k) const noexcept { return Peek().Is(k); }

  [[nodiscard]] const Token& PreviousToken() const noexcept {
    if (pos_ == 0) {
      return Peek();
    }
    const size_t idx = pos_ - 1;
    if (idx >= tokens_.size()) {
      return tokens_.back();
    }
    return tokens_[idx];
  }

  [[nodiscard]] SpanAnchor MarkSpan() const noexcept {
    const Token& t = Peek();
    return SpanAnchor{.loc = t.loc, .byte_offset = t.byte_offset};
  }

  [[nodiscard]] static SourceSpan CloseSpan(const Token& start_tok, const Token& end_tok) noexcept {
    const uint32_t end_len =
        end_tok.byte_length > 0 ? end_tok.byte_length : static_cast<uint32_t>(end_tok.text.size());
    return SourceSpan{
        .start = start_tok.loc,
        .end = end_tok.loc,
        .start_offset = start_tok.byte_offset,
        .end_offset = end_tok.byte_offset + end_len,
    };
  }

  [[nodiscard]] static SourceSpan CloseSpan(SpanAnchor start, const Token& end_tok) noexcept {
    const uint32_t end_len =
        end_tok.byte_length > 0 ? end_tok.byte_length : static_cast<uint32_t>(end_tok.text.size());
    return SourceSpan{
        .start = start.loc,
        .end = end_tok.loc,
        .start_offset = start.byte_offset,
        .end_offset = end_tok.byte_offset + end_len,
    };
  }

  [[nodiscard]] SourceSpan SpanFrom(SpanAnchor start) const noexcept {
    return CloseSpan(start, PreviousToken());
  }

  [[nodiscard]] SourceSpan SpanFrom(const Token& start_tok) const noexcept {
    return CloseSpan(start_tok, PreviousToken());
  }

  class SpanGuard {
   public:
    SpanGuard(const Parser& parser, SourceSpan& out_span) noexcept
        : parser_(parser), start_(parser.MarkSpan()), out_(out_span) {}
    ~SpanGuard() noexcept { out_ = parser_.SpanFrom(start_); }
    SpanGuard(const SpanGuard&) = delete;
    SpanGuard& operator=(const SpanGuard&) = delete;

   private:
    const Parser& parser_;
    SpanAnchor start_;
    SourceSpan& out_;
  };

  class ScopedTimeScaleTarget {
   public:
    ScopedTimeScaleTarget(Parser& parser, std::optional<int32_t>* tu,
                          std::optional<int32_t>* tp) noexcept
        : parser_(parser),
          prev_tu_(parser.active_timeunit_exp_),
          prev_tp_(parser.active_timeprecision_exp_) {
      parser_.active_timeunit_exp_ = tu;
      parser_.active_timeprecision_exp_ = tp;
    }
    ~ScopedTimeScaleTarget() noexcept {
      parser_.active_timeunit_exp_ = prev_tu_;
      parser_.active_timeprecision_exp_ = prev_tp_;
    }
    ScopedTimeScaleTarget(const ScopedTimeScaleTarget&) = delete;
    ScopedTimeScaleTarget& operator=(const ScopedTimeScaleTarget&) = delete;
    ScopedTimeScaleTarget(ScopedTimeScaleTarget&&) = delete;
    ScopedTimeScaleTarget& operator=(ScopedTimeScaleTarget&&) = delete;

   private:
    Parser& parser_;
    std::optional<int32_t>* prev_tu_;
    std::optional<int32_t>* prev_tp_;
  };

  /// RAII guard for speculative parser lookahead: saves `pos_`, `last_error_pos_`, and suppresses
  /// `diags_` until `Commit()` or `Rollback()`/destruction. Nested checkpoints must call
  /// `Commit()`/`Rollback()` in strict LIFO order (inner before outer) to keep `diags_` balanced.
  class SpeculativeCheckpoint {
   public:
    explicit SpeculativeCheckpoint(Parser& parser) noexcept
        : parser_(parser),
          saved_pos_(parser.pos_),
          saved_last_error_pos_(parser.last_error_pos_),
          saved_diags_(parser.diags_) {
      parser_.diags_ = nullptr;
    }
    ~SpeculativeCheckpoint() noexcept { Rollback(); }
    SpeculativeCheckpoint(const SpeculativeCheckpoint&) = delete;
    SpeculativeCheckpoint& operator=(const SpeculativeCheckpoint&) = delete;
    SpeculativeCheckpoint(SpeculativeCheckpoint&&) = delete;
    SpeculativeCheckpoint& operator=(SpeculativeCheckpoint&&) = delete;

    void Commit() noexcept {
      if (active_) {
        parser_.diags_ = saved_diags_;
        active_ = false;
      }
    }

    void Rollback() noexcept {
      if (active_) {
        parser_.pos_ = saved_pos_;
        parser_.last_error_pos_ = saved_last_error_pos_;
        parser_.diags_ = saved_diags_;
        active_ = false;
      }
    }

   private:
    Parser& parser_;
    size_t saved_pos_;
    size_t saved_last_error_pos_;
    DiagnosticBag* saved_diags_;
    bool active_ = true;
  };

  [[nodiscard]] ExprPtr MakeExpr(ExprVariant node, SpanAnchor start) const {
    const SourceSpan sp = SpanFrom(start);
    return std::make_unique<Expr>(Expr{.node = std::move(node), .loc = sp.start, .span = sp});
  }

  [[nodiscard]] ExprPtr MakeExpr(ExprVariant node, const Token& start_tok) const {
    const SourceSpan sp = SpanFrom(start_tok);
    return std::make_unique<Expr>(Expr{.node = std::move(node), .loc = sp.start, .span = sp});
  }

  [[nodiscard]] StmtPtr MakeStmt(StmtVariant node, SpanAnchor start) const {
    const SourceSpan sp = SpanFrom(start);
    return std::make_unique<Stmt>(Stmt{.node = std::move(node), .loc = sp.start, .span = sp});
  }

  [[nodiscard]] StmtPtr MakeStmt(StmtVariant node, const Token& start_tok) const {
    const SourceSpan sp = SpanFrom(start_tok);
    return std::make_unique<Stmt>(Stmt{.node = std::move(node), .loc = sp.start, .span = sp});
  }

  const Token& Advance() noexcept {
    const Token& t = Peek();
    if (!t.IsEof()) {
      ++pos_;
    }
    return t;
  }

  bool Match(TokenKind k) noexcept {
    if (Check(k)) {
      Advance();
      return true;
    }
    return false;
  }

  Result<ExprPtr> ParseExpr() { return ParseExprPrec(0); }

  Result<Token> Expect(TokenKind k, std::string_view what);
  Result<std::string> ExpectIdent(std::string_view context);
  Status CheckUnsupportedGuard() const;
  [[nodiscard]] Status RequireFeature(LrmFeature feature, std::string_view construct,
                                      SourceLoc loc) const;
  void ConsumeOptionalEndLabel();
  Result<PackageDecl> ParsePackageDecl();
  Result<ModuleDecl> ParseModuleDecl();
  Result<ModuleDecl> ParseExternDesignElem();
  Result<ModuleDecl> ParseCheckerDecl();
  Status ParseCheckerPortList(std::vector<PortDecl>& out);
  Status ParseParamPortList(std::vector<ParamDecl>& out);
  Status ParseParamPortList(CompactVector<ParamDecl>& out);
  Status ParsePortList(std::vector<PortDecl>& out);
  Status ParseNonAnsiPortDecl(ModuleDecl& mod);
  Status ParseModuleItem(std::vector<ModuleItem>& items);
  Status ParseSvaDelayRange(uint32_t& d_min, uint32_t& d_max, ExprPtr& min_expr, ExprPtr& max_expr);
  Status ParseSvaRangeBounds(uint32_t& r_min, uint32_t& r_max, ExprPtr& min_expr,
                             ExprPtr& max_expr);
  Result<SvaSeqExprPtr> ParseSvaSeqExpr();
  Result<SvaSeqExprPtr> ParseSvaSeqOr();
  Result<SvaSeqExprPtr> ParseSvaSeqAnd();
  Result<SvaSeqExprPtr> ParseSvaSeqIntersect();
  Result<SvaSeqExprPtr> ParseSvaSeqWithin();
  Result<SvaSeqExprPtr> ParseSvaSeqThroughout();
  Result<SvaSeqExprPtr> ParseSvaSeqConcat();
  Result<SvaSeqExprPtr> ParseSvaSeqRepeat();
  Result<SvaSeqExprPtr> ParseSvaSeqAtom();
  Result<SvaPropExprPtr> ParseSvaPropExpr();
  Result<SvaPropExprPtr> ParseSvaLowPrecPrefixProp();
  Result<SvaPropExprPtr> ParseSvaPropImpl();
  Result<SvaPropExprPtr> ParseSvaPropUntilImplies();
  Result<SvaPropExprPtr> ParseSvaPropIff();
  Result<SvaPropExprPtr> ParseSvaPropOr();
  Result<SvaPropExprPtr> ParseSvaPropAnd();
  Result<SvaPropExprPtr> ParseSvaPropUnary();
  Result<SvaPropExprPtr> ParseSvaPropPrimary();
  Result<SvaSeqExprPtr> FinishSvaSeqRepeat(SvaSeqExprPtr atom);
  Result<SvaSeqExprPtr> FinishSvaSeqFromAtom(SvaSeqExprPtr atom);
  Result<SvaPropExprPtr> FinishSvaPropImpl(SvaSeqExprPtr seq, SourceLoc loc);
  Result<SvaPropExprPtr> FinishSvaPropFromSeq(SvaSeqExprPtr seq, SourceLoc loc);
  [[nodiscard]] bool IsSvaLowPrecPrefixStart() const noexcept;
  [[nodiscard]] bool IsSvaFollowedBy() const noexcept;
  [[nodiscard]] bool CheckIdentKw(std::string_view kw) const noexcept;
  [[nodiscard]] bool IsDriveStrengthAhead() const noexcept;
  Status TryParseStrength(DriveStrengthSpec& drive_out, ChargeStrength& charge_out);
  [[nodiscard]] bool IsSwitchOrPullPrimitiveAhead() const noexcept;
  Status ParseSwitchOrPullInstDecl(std::vector<ModuleItem>& items);
  Status ParseGenerateCase(std::vector<ModuleItem>& items);
  Status ParseDefparamDecl(std::vector<ModuleItem>& items);
  Result<ConfigDecl> ParseConfigDecl();
  Status ParseOptionalOverrideSpecifiers(OverrideSpecifiers& out);
  Status ParseAliasDecl(std::vector<ModuleItem>& items);
  Status ParsePackageExportDecl(std::vector<ModuleItem>& items);
  Result<std::pair<std::string, ExprPtr>> ParseSolveVarRef();
  Result<SvaPropertyExpr> ParseSvaPropertyExpr();
  Status ParseSvaNamedDecl(std::vector<ModuleItem>& items);
  Status ParseConcurrentAssertDecl(std::vector<ModuleItem>& items, std::string label);
  Status ParseSpecifyBlock(std::vector<ModuleItem>& items);
  Result<TimingCheckEvent> ParseTimingCheckEvent();
  Result<TimingCheckDecl> ParseTimingCheckDecl(TimingCheckKind kind, SourceLoc loc);
  Status ParseParamStmt(std::vector<ModuleItem>& items);
  Status ParseTypedefDecl(std::vector<ModuleItem>& items);
  Status ParseImportDecl(std::vector<ModuleItem>& items);
  Status ParseDpiDecl(std::vector<ModuleItem>& items, bool is_export);
  Result<SubprogramDecl> ParseSubprogramDecl(bool is_virtual, bool is_static, bool is_extern);
  Status ParseSubprogramArgs(CompactVector<SubprogramArg>& args);
  Result<ClassDecl> ParseClassDecl();
  Result<ConstraintDecl> ParseConstraintDecl(bool is_static, bool is_extern);
  Status ParseConstraintBlockItems(std::vector<AstConstraintItem>& out);
  Result<AstDistConstraint> ParseDistConstraintBody(ExprPtr target, bool is_soft);
  Result<std::optional<AstDistConstraint>> TryParseParenDist(bool is_soft);
  Result<AstConstraintItem> ParseConstraintItem();
  Result<CovergroupDecl> ParseCovergroupDecl();
  Result<AstCovOptionAssign> ParseCovOptionAssign();
  Status ParseBinRangeList(std::vector<AstBinRange>& out);
  Result<AstTransStep> ParseTransStep();
  Result<AstBinDecl> ParseBinDecl();
  Result<AstCoverpointDecl> ParseCoverpointDecl(std::string label, uint32_t& anon_counter);
  Result<AstCrossSelectExprPtr> ParseCrossSelectOr();
  Result<AstCrossSelectExprPtr> ParseCrossSelectAnd();
  Result<AstCrossSelectExprPtr> ParseCrossSelectAtom();
  Result<AstCrossDecl> ParseCrossDecl(std::string label, uint32_t& anon_counter);
  Status ParseModportDecl(std::vector<ModuleItem>& items);
  Status ParseClockingDecl(std::vector<ModuleItem>& items);
  [[nodiscard]] bool LooksLikeBindDecl() const noexcept;
  Status ParseBindDecl(std::vector<ModuleItem>& items);
  Status ParseContinuousAssign(std::vector<ModuleItem>& items);
  Status ParseProcessDecl(std::vector<ModuleItem>& items);
  Status ParseGateInstDecl(std::vector<ModuleItem>& items);
  Status ParseGenvarDecl(std::vector<ModuleItem>& items);
  Status ParseGenerateBlockItems(std::vector<ModuleItem>& out, std::string& label);
  Status ParseGenerateBlock(std::vector<ModuleItem>& items, std::string prefix_label = {});
  Status ParseGenerateIf(std::vector<ModuleItem>& items);
  Status ParseGenerateFor(std::vector<ModuleItem>& items);
  Status ParseModuleInstDecl(std::vector<ModuleItem>& items);
  Status ParseConnList(std::vector<NamedConn>& out);
  Status ParseVarDeclListInto(std::vector<ModuleItem>& items);
  Status ParseLocalVarDeclList(std::vector<VarDecl>& out);
  Status ParseLocalVarDeclList(CompactVector<VarDecl>& out);
  Result<DataType> ParseDataType();
  void ParseOptionalSigning(DataType& dt) noexcept;
  Status ParsePackedDims(CompactVector<RangeDim>& dims);
  Status ParseUnpackedDims(CompactVector<RangeDim>& dims);
  Status ParseUnpackedDims(std::vector<RangeDim>& dims);
  Result<RangeDim> ParseSingleDim(bool allow_assoc = true);
  Status ParseForeachHeader(ExprPtr& array_expr, std::vector<std::string>& loop_vars);
  Result<AssignPatternExpr> ParseAssignPatternBody();
  Result<StmtPtr> ParseStmt();
  Result<StmtPtr> ParseForStmt(SpanAnchor start);
  Result<StmtPtr> ParseAssignOrExprStmt(SpanAnchor start, bool expect_semi);
  Result<EventControl> ParseEventControl();
  Result<ExprPtr> ParseDelayExpr();
  Result<ExprPtr> ParseExprPrec(int min_prec);
  Result<ExprPtr> ParseUnary();
  Result<ExprPtr> ParsePrimaryAndPostfix();
  Result<ExprPtr> ParsePrimary();
  // IEEE 1800 §7.3/§7.12/§11.4.14/§11.9 & UVM 1.2 extensions (`parser_types_ext.cpp`).
  Result<DataType> ParseUnionType();
  Result<ExprPtr> ParseTaggedExpr(SpanAnchor start);
  Result<ExprPtr> ParseMatchesExpr(ExprPtr lhs, SpanAnchor start);
  Result<ExprPtr> ParseStreamExpr(SpanAnchor start);
  Status ParseCallArgList(CompactVector<ExprPtr>& args, CompactVector<std::string>& arg_names,
                          bool allow_type_arg);
  Status ParseArrayWithClause(CallExpr& call);
  // IEEE 1800 §6.6.7/§6.23/§11.12/§18.16/§18.17 clause extensions (`parser_clauses.cpp`).
  Status ParseNettypeDecl(std::vector<ModuleItem>& items);
  Status ParseLetDecl(std::vector<ModuleItem>& items);
  Result<DataType> ParseTypeOpDataType();
  Result<ExprPtr> ParseTypeOpExpr(SpanAnchor start);
  Result<StmtPtr> ParseRandcaseStmt(SpanAnchor start);
  Result<StmtPtr> ParseRandsequenceStmt(SpanAnchor start);
  Result<std::string> ExpectMemberName();
  Result<TypedefDecl> ParseSingleTypedef();
  [[nodiscard]] bool CanStartTaggedOperand() const noexcept;
  [[nodiscard]] bool IsNamedTypeBeforeIdent() const noexcept;
  [[nodiscard]] bool IsDataTypeAheadForParam() const noexcept;
  [[nodiscard]] bool LooksLikeLocalVarDecl() const noexcept;
  [[nodiscard]] bool LooksLikeModuleInst(bool allow_unnamed = false) const noexcept;
  Status ParseClassParamArgs(CompactVector<ClassParamArg>& out);
  Status ParseClassParamArgs(std::vector<ClassParamArg>& out);
  Status SkipBalancedParens();
  static ExprPtr CloneExprSimple(const Expr* e);
  static RangeDim CloneRangeDim(const RangeDim& d);
  static DataType CloneDataType(const DataType& dt);

  [[nodiscard]] bool IsInCelldefine(size_t tok_idx) const noexcept {
    // `celldefines_` is appended in monotonically non-decreasing token-index order.
    const auto it = std::upper_bound(celldefines_.begin(), celldefines_.end(), tok_idx,
                                     [](size_t idx, const std::pair<size_t, bool>& entry) noexcept {
                                       return idx < entry.first;
                                     });
    if (it == celldefines_.begin()) {
      return false;
    }
    return std::prev(it)->second;
  }

  [[nodiscard]] std::optional<Timescale> ActiveTimescale(size_t tok_idx) const noexcept {
    // `timescales_` is appended in monotonically non-decreasing token-index order.
    const auto it = std::upper_bound(
        timescales_.begin(), timescales_.end(), tok_idx,
        [](size_t idx, const std::pair<size_t, std::optional<Timescale>>& entry) noexcept {
          return idx < entry.first;
        });
    if (it == timescales_.begin()) {
      return std::nullopt;
    }
    return std::prev(it)->second;
  }

  std::span<const Token> tokens_;
  size_t pos_ = 0;
  FeatureFlags features_{};
  const SourceManager* sources_ = nullptr;
  DiagnosticBag* diags_ = nullptr;
  std::span<const std::pair<size_t, bool>> celldefines_;
  std::span<const std::pair<size_t, std::optional<Timescale>>> timescales_;
  std::optional<int32_t>* active_timeunit_exp_ = nullptr;
  std::optional<int32_t>* active_timeprecision_exp_ = nullptr;
  std::optional<int32_t> unit_timeunit_exp_;
  std::optional<int32_t> unit_timeprecision_exp_;
  size_t last_error_pos_ = static_cast<size_t>(-1);
  std::vector<ModuleDecl> nested_modules_;
};

}  // namespace sv::syntax::detail
