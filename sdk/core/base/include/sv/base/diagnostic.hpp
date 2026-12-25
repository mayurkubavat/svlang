/// @file
/// @brief Multi-Diagnostic Engine, Filtering & Renderers
///
///
/// Provides rich, multi-error compiler diagnostics across `svlang/c++` and
/// downstream tools (`sv++`, `svcc`, `systemc-lp`):
///   1. Structured `Diagnostic` entries carry `DiagnosticSeverity`,
///      `DiagnosticCode` (ID + slug), `DiagnosticSpan`, secondary/macro-expansion
///      `DiagnosticNote` stacks, and `DidYouMean` Levenshtein suggestions.
///   2. `DiagnosticBag` collects multiple diagnostics with `-Werror`,
///      `-Werror=<slug|group>`, `-Wno-<slug|group>`, and `-W<slug|group>`
///      warning group/code filtering.
///   3. Zero-dependency renderers emit:
///        - `RenderHuman(...)`: source snippets + `~~~^` carets + notes
///        - `RenderJson(...)` : structured JSON (configurable schema name)
///        - `RenderSarif(...)`: OASIS SARIF v2.1.0 for CI & IDE code scanning

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/error.hpp"

namespace sv {

class WaiverSet;
class InlineWaiverTable;

/// Waivability policy tier for a diagnostic code.
enum class DiagnosticWaivability : uint8_t {
  /// Non-waivable hard error (syntax, unknown symbol, malformed construct, I/O, internal).
  kHardError = 0,
  /// IEEE error that may be demoted or waived unless `--strict-ieee` is active.
  kRelaxableError = 1,
  /// Default warning that becomes a non-waivable error when `--strict-ieee` is active.
  kStrictIeeeWarning = 2,
  /// Advisory warning that may be suppressed, waived, or promoted via `-Werror`.
  kWarning = 3,
  /// Informational note.
  kNote = 4,
};

/// Returns lowercase waivability tier label (`"hard-error"`, `"relaxable-error"`,
/// `"strict-ieee-warning"`, `"warning"`, or `"note"`).
[[nodiscard]] std::string_view DiagnosticWaivabilityName(DiagnosticWaivability w) noexcept;

/// Severity level of an individual compiler or CLI diagnostic.
enum class DiagnosticSeverity : uint8_t {
  kError = 0,
  kWarning = 1,
  kNote = 2,
};

/// Returns lowercase severity label (`"error"`, `"warning"`, or `"note"`).
[[nodiscard]] std::string_view DiagnosticSeverityName(DiagnosticSeverity sev) noexcept;

/// Stable machine-readable diagnostic taxonomy across compiler and CLI stages.
enum class DiagnosticCode : uint16_t {
  // Lexer (E10xx)
  kLexUnterminatedString = 1001,
  kLexInvalidNumber = 1002,
  kLexUnexpectedChar = 1003,

  // Preprocessor (E15xx / W15xx)
  kPpIncludeNotFound = 1501,
  kPpIncludeDepth = 1502,
  kPpUndefinedMacro = 1503,
  kPpMacroDepth = 1504,
  kPpMacroArgs = 1505,
  kPpDirectiveSyntax = 1506,
  kPpConditionalMismatch = 1507,
  kPpTimescale = 1508,
  kPpRedefinedMacro = 1551,

  // Parser (E20xx)
  kParseUnexpectedToken = 2001,
  kParseExpectedToken = 2002,
  kParseExpectedIdent = 2003,
  kParseUnsupportedConstruct = 2004,
  kParseInvalidExpr = 2005,
  kParseInvalidDecl = 2006,

  // Elaboration & Lowering (E30xx / W30xx)
  kElabNoModules = 3001,
  kElabUnknownTop = 3002,
  kElabUnknownModule = 3003,
  kElabUnknownPackage = 3004,
  kElabUnknownIdent = 3005,
  kElabUnknownSubprogram = 3006,
  kElabConstExpr = 3007,
  kElabHierarchyDepth = 3008,
  kElabGenerateLimit = 3009,
  kElabUnsupportedTarget = 3010,
  kElabUnknownPort = 3011,
  kElabUnknownParam = 3012,
  kElabEnumRangeIllegal = 3013,
  kElabRefBindingIllegal = 3014,
  kElabConfigBinding = 3015,
  kElabLrmEditionFeature = 3016,
  kElabDisabledEdition = 3017,
  kElabDefaultNettypeNone = 3018,
  kElabInterfaceClassConformance = 3019,
  kElabAccessViolation = 3020,
  kElabRestrictedTypeParam = 3021,
  kElabSeverityTask = 3022,
  kElabBindUnmatchedWildcard = 3023,
  kElabGeneral = 3099,
  kWarnUnusedSignal = 3501,
  kWarnDuplicatePortConn = 3502,
  kWarnEmptyModule = 3503,
  kWarnWidthTruncation = 3504,
  kWarnWidthExtension = 3505,
  kWarnSignedUnsignedMix = 3506,
  kWarnPortWidthMismatch = 3507,
  kWarnShadowedDecl = 3508,
  kWarnDefparamDeprecated = 3509,

  // CLI / I/O / Runtime / Watchdog / Internal
  kIoError = 4001,
  kCliUsage = 4002,
  kRuntimeError = 5001,
  kWatchdogError = 5002,
  kInternalError = 9001,
  kNote = 1,
};

/// Returns stable short code string (e.g. `"E2002"`, `"W1501"`, `"N0001"`).
[[nodiscard]] std::string_view DiagnosticCodeId(DiagnosticCode code) noexcept;

/// Returns stable kebab-case slug used with `-Wno-<id>` (e.g. `"macro-redefined"`).
[[nodiscard]] std::string_view DiagnosticCodeSlug(DiagnosticCode code) noexcept;

/// Returns the IEEE 1800-2023 clause citation for lexer/preprocessor/parser/semantic codes,
/// or an empty string for generic I/O, CLI, runtime, watchdog, internal, and note codes.
[[nodiscard]] std::string_view DiagnosticClause(DiagnosticCode code) noexcept;

/// Returns the warning group slug (e.g. `"width"`, `"signedness"`, `"shadow"`, `"deprecated"`,
/// `"unused"`, `"ports"`) for warning codes, or an empty string for non-warning codes.
[[nodiscard]] std::string_view DiagnosticGroup(DiagnosticCode code) noexcept;

/// Returns the policy waivability tier for a `DiagnosticCode`.
[[nodiscard]] DiagnosticWaivability DiagnosticCodeWaivability(DiagnosticCode code) noexcept;

/// Returns a read-only span covering every registered `DiagnosticCode` in catalog order.
[[nodiscard]] std::span<const DiagnosticCode> AllDiagnosticCodes() noexcept;

/// Returns `true` when `code` matches `target` (`"all"`, code ID, kebab-case slug, or group).
[[nodiscard]] bool DiagnosticMatchesTarget(DiagnosticCode code, std::string_view target) noexcept;

/// Returns `true` when `target` is `"all"` or matches any registered code ID, slug, or group.
[[nodiscard]] bool IsKnownDiagnosticTarget(std::string_view target) noexcept;

/// Returns `true` when `target` matches at least one `kRelaxableError` diagnostic code.
[[nodiscard]] bool TargetMatchesAnyRelaxableError(std::string_view target) noexcept;

/// Returns `true` when `target` is known and matches exclusively `kHardError` diagnostic codes.
[[nodiscard]] bool TargetMatchesOnlyHardError(std::string_view target) noexcept;

/// Maps a `DiagnosticCode` to its `sv::ErrorCode`.
[[nodiscard]] ErrorCode DiagnosticCodeToErrorCode(DiagnosticCode code) noexcept;

/// Maps an `sv::ErrorCode` to a default `DiagnosticCode`.
[[nodiscard]] DiagnosticCode ErrorCodeToDiagnosticCode(ErrorCode code) noexcept;

/// Half-open byte/location span anchored to `SourceLoc` start/end positions.
struct SourceSpan {
  /// Inclusive start offset or line.
  SourceLoc start = SourceLoc::Unknown();
  /// Exclusive or inclusive end offset or line.
  SourceLoc end = SourceLoc::Unknown();
  /// Start offset.
  uint32_t start_offset = 0;
  /// End offset.
  uint32_t end_offset = 0;

  /// Returns `true` when is known.
  [[nodiscard]] constexpr bool IsKnown() const noexcept { return start.IsKnown(); }
  /// Byte length.
  [[nodiscard]] constexpr uint32_t ByteLength() const noexcept {
    return end_offset >= start_offset ? (end_offset - start_offset) : 0u;
  }

  /// Equality comparison operator.
  constexpr bool operator==(const SourceSpan&) const noexcept = default;
};

/// Source span anchored to a file, 1-based line/column, and highlight length.
struct DiagnosticSpan {
  uint32_t file_id = 0;   ///< 1-based `SourceManager` file ID (`0` = unknown).
  std::string file_path;  ///< Optional resolved path (takes precedence if non-empty).
  uint32_t line = 0;      ///< 1-based start line (`0` = unknown).
  uint32_t column = 0;    ///< 1-based start column (`0` = unknown).
  uint32_t length = 1;    ///< Highlight span length in characters (>= 1).
  uint32_t end_line = 0;  ///< Optional 1-based end line (`0` = same as `line`).
  /// End column.
  uint32_t end_column = 0;
  std::string label;  ///< Optional inline note printed beside the caret.

  /// Returns `true` when is known.
  [[nodiscard]] bool IsKnown() const noexcept {
    return (file_id != 0 || !file_path.empty()) && line != 0;
  }

  /// From source loc.
  [[nodiscard]] static DiagnosticSpan FromSourceLoc(SourceLoc loc, uint32_t len = 1,
                                                    std::string lbl = {}) {
    return DiagnosticSpan{
        .file_id = loc.file,
        .file_path = {},
        .line = loc.line,
        .column = loc.column > 0 ? loc.column : 1u,
        .length = len > 0 ? len : 1u,
        .end_line = 0,
        .end_column = 0,
        .label = std::move(lbl),
    };
  }
};

/// Secondary note or macro-expansion backtrace frame attached to a `Diagnostic`.
struct DiagnosticNote {
  /// Human-readable diagnostic or status message.
  std::string message;
  /// Source byte and line/column span.
  DiagnosticSpan span;
};

/// Single macro expansion frame used to construct a macro-expansion note stack.
struct MacroExpansionFrame {
  /// Macro name.
  std::string macro_name;
  /// Call site.
  DiagnosticSpan call_site;
  /// Def site.
  DiagnosticSpan def_site;
};

/// Full structured compiler/CLI diagnostic.
struct Diagnostic {
  /// Diagnostic severity level.
  DiagnosticSeverity severity = DiagnosticSeverity::kError;
  /// Structured machine-readable status or diagnostic code.
  DiagnosticCode code = DiagnosticCode::kParseUnexpectedToken;
  /// Human-readable diagnostic or status message.
  std::string message;
  /// Source byte and line/column span.
  DiagnosticSpan span;
  /// Notes.
  std::vector<DiagnosticNote> notes;
  /// Suggestions.
  std::vector<std::string> suggestions;
  /// Promoted from warning.
  bool promoted_from_warning = false;
  /// Demoted from a relaxable error to a warning.
  bool demoted_from_error = false;

  /// Make error.
  [[nodiscard]] static Diagnostic MakeError(DiagnosticCode code, std::string message,
                                            DiagnosticSpan span = {});
  /// Make warning.
  [[nodiscard]] static Diagnostic MakeWarning(DiagnosticCode code, std::string message,
                                              DiagnosticSpan span = {});
  /// From error.
  [[nodiscard]] static Diagnostic FromError(const Error& err, uint32_t span_len = 1);

  /// With note.
  [[nodiscard]] Diagnostic WithNote(std::string note_msg, DiagnosticSpan note_span = {}) &&;
  /// With suggestions.
  [[nodiscard]] Diagnostic WithSuggestions(std::vector<std::string> hints) &&;
  /// Attach macro stack.
  void AttachMacroStack(std::span<const MacroExpansionFrame> frames);
};

/// Filter configuration implementing `-Werror`, `-Werror=<target>`, `-Wwarn=<target>`,
/// `-Wno-<target>`, `-W<target>`, and `--strict-ieee` diagnostic policies.
struct DiagnosticFilter {
  /// Enumeration `RuleAction`.
  enum class RuleAction : uint8_t {
    kSuppress = 0,
    kEnable = 1,
    kPromoteToError = 2,
    kDemoteFromError = 3,
    kDemoteToWarning = 4,
  };

  /// Represents `Rule` (rule).
  struct Rule {
    /// Target.
    std::string target;
    /// Action.
    RuleAction action = RuleAction::kSuppress;
  };

  /// Warnings as errors.
  bool warnings_as_errors = false;
  /// When `true`, relaxable IEEE errors and strict-IEEE warnings are enforced as non-waivable
  /// errors.
  bool strict_ieee = false;
  /// Suppressed warnings.
  std::vector<std::string> suppressed_warnings;
  /// Promoted errors.
  std::vector<std::string> promoted_errors;
  /// Rules.
  std::vector<Rule> rules;

  /// Add suppress.
  void AddSuppress(std::string id);
  /// Add enable.
  void AddEnable(std::string id);
  /// Add promote to error.
  void AddPromoteToError(std::string id);
  /// Add demote from error.
  void AddDemoteFromError(std::string id);
  /// Add demote-to-warning rule for relaxable errors matching `target`.
  void AddDemoteToWarning(std::string target);
  /// Enables or disables `--strict-ieee` enforcement for relaxable errors and strict-IEEE warnings.
  void SetStrictIeee(bool strict) noexcept { strict_ieee = strict; }
  /// Returns `true` when is suppressed.
  [[nodiscard]] bool IsSuppressed(DiagnosticCode code) const noexcept;
  /// Returns `true` when is promoted to error.
  [[nodiscard]] bool IsPromotedToError(DiagnosticCode code) const noexcept;
  /// Returns `true` when a relaxable error is demoted to a warning (and not suppressed/promoted).
  [[nodiscard]] bool IsDemotedToWarning(DiagnosticCode code) const noexcept;
};

/// Output serialization format selected by `--diag-format=human|json|sarif`.
enum class DiagnosticFormat : uint8_t {
  kHuman = 0,
  kJson = 1,
  kSarif = 2,
};

/// Parses `"human"`, `"json"`, or `"sarif"` (case-insensitive).
[[nodiscard]] std::optional<DiagnosticFormat> ParseDiagnosticFormat(std::string_view text) noexcept;

/// Callback adapter supplying file paths and 1-based source lines without coupling
/// `sv::base` to any higher-layer `SourceManager`.
struct SourceLookup {
  /// File path.
  std::function<std::string_view(uint32_t file_id)> file_path;
  /// Line text.
  std::function<std::string_view(uint32_t file_id, uint32_t line)> line_text;
};

/// Collects multiple diagnostics across compilation stages with `-Werror`/`-Wno-<id>` filtering.
class DiagnosticBag {
 public:
  DiagnosticBag() = default;
  /// Constructs a `DiagnosticBag` instance.
  explicit DiagnosticBag(DiagnosticFilter filter) : filter_(std::move(filter)) {}

  /// Set filter.
  void SetFilter(DiagnosticFilter filter) { filter_ = std::move(filter); }
  /// Filter.
  [[nodiscard]] const DiagnosticFilter& Filter() const noexcept { return filter_; }

  /// Attaches an optional `SourceLookup` used to resolve `file_id` paths during waiver matching.
  void SetSourceLookup(SourceLookup lookup) { source_lookup_ = std::move(lookup); }

  /// Attaches a Layer 2 TOML waiver set and resets per-rule hit counters.
  void SetWaiverSet(std::shared_ptr<const WaiverSet> waivers);
  /// Returns the currently attached Layer 2 waiver set (may be null).
  [[nodiscard]] const std::shared_ptr<const WaiverSet>& GetWaiverSet() const noexcept {
    return waiver_set_;
  }
  /// Returns per-rule match counts parallel to `GetWaiverSet()->Rules()`.
  [[nodiscard]] std::span<const size_t> WaiverHitCounts() const noexcept {
    return waiver_hit_counts_;
  }

  /// Attaches a Layer 3 inline pragma waiver table.
  void SetInlineWaivers(std::shared_ptr<const InlineWaiverTable> inline_waivers);
  /// Returns the currently attached Layer 3 inline waiver table (may be null).
  [[nodiscard]] const std::shared_ptr<const InlineWaiverTable>& GetInlineWaivers() const noexcept {
    return inline_waivers_;
  }

  /// Suppress group.
  void SuppressGroup(std::string_view group);
  /// Promote group to error.
  void PromoteGroupToError(std::string_view group);
  /// Promote code to error.
  void PromoteCodeToError(std::string_view code_or_slug);
  /// Apply warning flag.
  bool ApplyWarningFlag(std::string_view flag);

  /// Set max errors.
  void SetMaxErrors(size_t max_errors) noexcept { max_errors_ = max_errors; }
  /// Max errors.
  [[nodiscard]] size_t MaxErrors() const noexcept { return max_errors_; }

  /// Emit.
  void Emit(Diagnostic diag);
  /// Emit error.
  void EmitError(DiagnosticCode code, std::string message, DiagnosticSpan span = {},
                 std::vector<std::string> suggestions = {});
  /// Emit warning.
  void EmitWarning(DiagnosticCode code, std::string message, DiagnosticSpan span = {},
                   std::vector<std::string> suggestions = {});
  /// Merge from.
  void MergeFrom(const DiagnosticBag& other);

  /// Returns `true` when has errors.
  [[nodiscard]] bool HasErrors() const noexcept { return error_count_ > 0; }
  /// Error count.
  [[nodiscard]] size_t ErrorCount() const noexcept { return error_count_; }
  /// Warning count.
  [[nodiscard]] size_t WarningCount() const noexcept { return warning_count_; }
  /// Suppressed count.
  [[nodiscard]] size_t SuppressedCount() const noexcept { return suppressed_count_; }
  /// Number of diagnostics suppressed by Layer 2 TOML waivers or Layer 3 inline pragmas.
  [[nodiscard]] size_t WaivedCount() const noexcept { return waived_count_; }
  /// Size.
  [[nodiscard]] size_t Size() const noexcept { return diagnostics_.size(); }
  /// Returns `true` when empty.
  [[nodiscard]] bool Empty() const noexcept { return diagnostics_.empty(); }
  /// Truncated.
  [[nodiscard]] bool Truncated() const noexcept { return truncated_; }

  /// Diagnostics.
  [[nodiscard]] const std::vector<Diagnostic>& Diagnostics() const noexcept { return diagnostics_; }
  /// Mutable diagnostics.
  [[nodiscard]] std::vector<Diagnostic>& MutableDiagnostics() noexcept { return diagnostics_; }
  /// Clear.
  void Clear() noexcept;

  /// Resolves the semantic CLI exit code (`0..5`) for all collected diagnostics.
  [[nodiscard]] ExitCode DetermineExitCode() const noexcept;

  /// Converts the first collected error into an `sv::Error`.
  [[nodiscard]] Error FirstError() const;

 private:
  void EmitImpl(Diagnostic diag, bool record_waiver_hits);

  std::vector<Diagnostic> diagnostics_;
  DiagnosticFilter filter_;
  SourceLookup source_lookup_;
  std::shared_ptr<const WaiverSet> waiver_set_;
  std::vector<size_t> waiver_hit_counts_;
  std::shared_ptr<const InlineWaiverTable> inline_waivers_;
  size_t max_errors_ = 100;
  size_t error_count_ = 0;
  size_t warning_count_ = 0;
  size_t suppressed_count_ = 0;
  size_t waived_count_ = 0;
  bool truncated_ = false;
};

/// Formats the complete diagnostic taxonomy catalog as an aligned human-readable table.
[[nodiscard]] std::string FormatDiagnosticCatalogHuman();

/// Formats the complete diagnostic taxonomy catalog as structured JSON.
[[nodiscard]] std::string FormatDiagnosticCatalogJson();

/// Renders diagnostics in human-readable compiler format with source snippets and `~~~^` carets.
[[nodiscard]] std::string RenderHuman(const DiagnosticBag& bag, const SourceLookup& src = {},
                                      bool use_color = false);

/// Renders diagnostics as structured JSON with configurable `schema_name`.
[[nodiscard]] std::string RenderJson(const DiagnosticBag& bag, const SourceLookup& src = {},
                                     std::string_view schema_name = "sv.diagnostics/1");

/// Renders diagnostics as OASIS SARIF v2.1.0 JSON for CI / IDE code scanning.
[[nodiscard]] std::string RenderSarif(
    const DiagnosticBag& bag, const SourceLookup& src = {}, std::string_view tool_version = "0.6.2",
    std::string_view tool_name = "svlang",
    std::string_view info_uri = "https://github.com/mayurkubavat/svlang");

}  // namespace sv
