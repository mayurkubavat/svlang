/// @file
/// @brief Structured `DiagnosticBag`, severity catalog, and diagnostic filter rules.
///
/// Invariant: diagnostic codes map deterministically to IEEE clauses and default severities.

#include "sv/base/diagnostic.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <utility>

#include "sv/base/waiver.hpp"

namespace sv {

namespace {

bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    const auto ca = static_cast<unsigned char>(a[i]);
    const auto cb = static_cast<unsigned char>(b[i]);
    if (std::tolower(ca) != std::tolower(cb)) {
      return false;
    }
  }
  return true;
}

std::string_view ResolveSpanPath(const DiagnosticSpan& span, const SourceLookup& src) {
  if (!span.file_path.empty()) {
    return span.file_path;
  }
  if (span.file_id != 0 && src.file_path) {
    const std::string_view p = src.file_path(span.file_id);
    if (!p.empty()) {
      return p;
    }
  }
  return "<unknown>";
}

std::string_view ResolveSpanLine(const DiagnosticSpan& span, const SourceLookup& src) {
  if (span.file_id != 0 && span.line != 0 && src.line_text) {
    return src.line_text(span.file_id, span.line);
  }
  return {};
}

void AppendSnippet(std::string& out, const DiagnosticSpan& span, const SourceLookup& src,
                   std::string_view caret_color, std::string_view reset_color) {
  const std::string_view line_text = ResolveSpanLine(span, src);
  if (line_text.empty() && span.line == 0) {
    return;
  }
  if (line_text.empty() && !src.line_text) {
    return;
  }
  const std::string line_num = std::to_string(span.line);
  const std::string gutter_pad(line_num.size(), ' ');

  // Expand tabs to single spaces when rendering so caret column matches cleanly.
  std::string display_line;
  display_line.reserve(line_text.size());
  for (char c : line_text) {
    display_line.push_back(c == '\t' ? ' ' : c);
  }

  out.push_back(' ');
  out.append(line_num);
  out.append(" | ");
  out.append(display_line);
  out.push_back('\n');

  const uint32_t col = span.column > 0 ? span.column : 1u;
  const auto indent = static_cast<size_t>(col - 1u);
  const auto len = span.length > 0 ? static_cast<size_t>(span.length) : size_t{1};

  out.push_back(' ');
  out.append(gutter_pad);
  out.append(" | ");
  out.append(indent, ' ');
  out.append(caret_color);
  if (len == 1u) {
    out.push_back('^');
  } else {
    out.append(len - 1u, '~');
    out.push_back('^');
  }
  out.append(reset_color);
  if (!span.label.empty()) {
    out.push_back(' ');
    out.append(span.label);
  }
  out.push_back('\n');
}

constexpr std::array<DiagnosticCode, 57> kAllDiagnosticCodes = {
    DiagnosticCode::kLexUnterminatedString,
    DiagnosticCode::kLexInvalidNumber,
    DiagnosticCode::kLexUnexpectedChar,
    DiagnosticCode::kPpIncludeNotFound,
    DiagnosticCode::kPpIncludeDepth,
    DiagnosticCode::kPpUndefinedMacro,
    DiagnosticCode::kPpMacroDepth,
    DiagnosticCode::kPpMacroArgs,
    DiagnosticCode::kPpDirectiveSyntax,
    DiagnosticCode::kPpConditionalMismatch,
    DiagnosticCode::kPpTimescale,
    DiagnosticCode::kPpRedefinedMacro,
    DiagnosticCode::kParseUnexpectedToken,
    DiagnosticCode::kParseExpectedToken,
    DiagnosticCode::kParseExpectedIdent,
    DiagnosticCode::kParseUnsupportedConstruct,
    DiagnosticCode::kParseInvalidExpr,
    DiagnosticCode::kParseInvalidDecl,
    DiagnosticCode::kElabNoModules,
    DiagnosticCode::kElabUnknownTop,
    DiagnosticCode::kElabUnknownModule,
    DiagnosticCode::kElabUnknownPackage,
    DiagnosticCode::kElabUnknownIdent,
    DiagnosticCode::kElabUnknownSubprogram,
    DiagnosticCode::kElabConstExpr,
    DiagnosticCode::kElabHierarchyDepth,
    DiagnosticCode::kElabGenerateLimit,
    DiagnosticCode::kElabUnsupportedTarget,
    DiagnosticCode::kElabUnknownPort,
    DiagnosticCode::kElabUnknownParam,
    DiagnosticCode::kElabEnumRangeIllegal,
    DiagnosticCode::kElabRefBindingIllegal,
    DiagnosticCode::kElabConfigBinding,
    DiagnosticCode::kElabLrmEditionFeature,
    DiagnosticCode::kElabDisabledEdition,
    DiagnosticCode::kElabDefaultNettypeNone,
    DiagnosticCode::kElabInterfaceClassConformance,
    DiagnosticCode::kElabAccessViolation,
    DiagnosticCode::kElabRestrictedTypeParam,
    DiagnosticCode::kElabSeverityTask,
    DiagnosticCode::kElabBindUnmatchedWildcard,
    DiagnosticCode::kElabGeneral,
    DiagnosticCode::kWarnUnusedSignal,
    DiagnosticCode::kWarnDuplicatePortConn,
    DiagnosticCode::kWarnEmptyModule,
    DiagnosticCode::kWarnWidthTruncation,
    DiagnosticCode::kWarnWidthExtension,
    DiagnosticCode::kWarnSignedUnsignedMix,
    DiagnosticCode::kWarnPortWidthMismatch,
    DiagnosticCode::kWarnShadowedDecl,
    DiagnosticCode::kWarnDefparamDeprecated,
    DiagnosticCode::kIoError,
    DiagnosticCode::kCliUsage,
    DiagnosticCode::kRuntimeError,
    DiagnosticCode::kWatchdogError,
    DiagnosticCode::kInternalError,
    DiagnosticCode::kNote,
};

struct FilterDecision {
  bool suppressed = false;
  bool promoted = false;
};

FilterDecision EvaluateWarningFilter(const DiagnosticFilter& filter, DiagnosticCode code) noexcept {
  FilterDecision out{
      .suppressed = false,
      .promoted = filter.warnings_as_errors,
  };
  for (const std::string& raw : filter.suppressed_warnings) {
    if (DiagnosticMatchesTarget(code, raw)) {
      out.suppressed = true;
      break;
    }
  }
  for (const std::string& raw : filter.promoted_errors) {
    if (DiagnosticMatchesTarget(code, raw)) {
      out.promoted = true;
      break;
    }
  }
  for (const DiagnosticFilter::Rule& rule : filter.rules) {
    if (!DiagnosticMatchesTarget(code, rule.target)) {
      continue;
    }
    switch (rule.action) {
      case DiagnosticFilter::RuleAction::kSuppress:
        out.suppressed = true;
        break;
      case DiagnosticFilter::RuleAction::kEnable:
        out.suppressed = false;
        break;
      case DiagnosticFilter::RuleAction::kPromoteToError:
        out.promoted = true;
        if (!EqualsIgnoreCase(rule.target, "all")) {
          out.suppressed = false;
        }
        break;
      case DiagnosticFilter::RuleAction::kDemoteFromError:
        out.promoted = false;
        break;
      case DiagnosticFilter::RuleAction::kDemoteToWarning:
        break;
    }
  }
  return out;
}

struct RelaxableDecision {
  bool demoted = false;
  bool suppressed = false;
  bool promoted = false;
};

RelaxableDecision EvaluateRelaxableFilter(const DiagnosticFilter& filter,
                                          DiagnosticCode code) noexcept {
  if (filter.strict_ieee) {
    return RelaxableDecision{};
  }
  RelaxableDecision out{
      .demoted = false,
      .suppressed = false,
      .promoted = filter.warnings_as_errors,
  };
  for (const std::string& raw : filter.promoted_errors) {
    if (DiagnosticMatchesTarget(code, raw)) {
      out.promoted = true;
      break;
    }
  }
  for (const DiagnosticFilter::Rule& rule : filter.rules) {
    if (!DiagnosticMatchesTarget(code, rule.target)) {
      continue;
    }
    switch (rule.action) {
      case DiagnosticFilter::RuleAction::kDemoteToWarning:
        out.demoted = true;
        out.suppressed = false;
        break;
      case DiagnosticFilter::RuleAction::kSuppress:
        if (out.demoted) {
          out.suppressed = true;
        }
        break;
      case DiagnosticFilter::RuleAction::kEnable:
        if (out.demoted) {
          out.suppressed = false;
        }
        break;
      case DiagnosticFilter::RuleAction::kPromoteToError:
        out.promoted = true;
        if (out.demoted && !EqualsIgnoreCase(rule.target, "all")) {
          out.suppressed = false;
        }
        break;
      case DiagnosticFilter::RuleAction::kDemoteFromError:
        out.promoted = false;
        break;
    }
  }
  return out;
}

}  // namespace

std::string_view DiagnosticWaivabilityName(DiagnosticWaivability w) noexcept {
  switch (w) {
    case DiagnosticWaivability::kHardError:
      return "hard-error";
    case DiagnosticWaivability::kRelaxableError:
      return "relaxable-error";
    case DiagnosticWaivability::kStrictIeeeWarning:
      return "strict-ieee-warning";
    case DiagnosticWaivability::kWarning:
      return "warning";
    case DiagnosticWaivability::kNote:
      return "note";
  }
  return "hard-error";
}

DiagnosticWaivability DiagnosticCodeWaivability(DiagnosticCode code) noexcept {
  switch (code) {
    case DiagnosticCode::kElabDefaultNettypeNone:
    case DiagnosticCode::kElabAccessViolation:
    case DiagnosticCode::kElabRestrictedTypeParam:
      return DiagnosticWaivability::kRelaxableError;
    case DiagnosticCode::kElabBindUnmatchedWildcard:
      return DiagnosticWaivability::kStrictIeeeWarning;
    case DiagnosticCode::kPpRedefinedMacro:
    case DiagnosticCode::kWarnUnusedSignal:
    case DiagnosticCode::kWarnDuplicatePortConn:
    case DiagnosticCode::kWarnEmptyModule:
    case DiagnosticCode::kWarnWidthTruncation:
    case DiagnosticCode::kWarnWidthExtension:
    case DiagnosticCode::kWarnSignedUnsignedMix:
    case DiagnosticCode::kWarnPortWidthMismatch:
    case DiagnosticCode::kWarnShadowedDecl:
    case DiagnosticCode::kWarnDefparamDeprecated:
      return DiagnosticWaivability::kWarning;
    case DiagnosticCode::kNote:
      return DiagnosticWaivability::kNote;
    case DiagnosticCode::kLexUnterminatedString:
    case DiagnosticCode::kLexInvalidNumber:
    case DiagnosticCode::kLexUnexpectedChar:
    case DiagnosticCode::kPpIncludeNotFound:
    case DiagnosticCode::kPpIncludeDepth:
    case DiagnosticCode::kPpUndefinedMacro:
    case DiagnosticCode::kPpMacroDepth:
    case DiagnosticCode::kPpMacroArgs:
    case DiagnosticCode::kPpDirectiveSyntax:
    case DiagnosticCode::kPpConditionalMismatch:
    case DiagnosticCode::kPpTimescale:
    case DiagnosticCode::kParseUnexpectedToken:
    case DiagnosticCode::kParseExpectedToken:
    case DiagnosticCode::kParseExpectedIdent:
    case DiagnosticCode::kParseUnsupportedConstruct:
    case DiagnosticCode::kParseInvalidExpr:
    case DiagnosticCode::kParseInvalidDecl:
    case DiagnosticCode::kElabNoModules:
    case DiagnosticCode::kElabUnknownTop:
    case DiagnosticCode::kElabUnknownModule:
    case DiagnosticCode::kElabUnknownPackage:
    case DiagnosticCode::kElabUnknownIdent:
    case DiagnosticCode::kElabUnknownSubprogram:
    case DiagnosticCode::kElabConstExpr:
    case DiagnosticCode::kElabHierarchyDepth:
    case DiagnosticCode::kElabGenerateLimit:
    case DiagnosticCode::kElabUnsupportedTarget:
    case DiagnosticCode::kElabUnknownPort:
    case DiagnosticCode::kElabUnknownParam:
    case DiagnosticCode::kElabEnumRangeIllegal:
    case DiagnosticCode::kElabRefBindingIllegal:
    case DiagnosticCode::kElabConfigBinding:
    case DiagnosticCode::kElabLrmEditionFeature:
    case DiagnosticCode::kElabDisabledEdition:
    case DiagnosticCode::kElabInterfaceClassConformance:
    case DiagnosticCode::kElabSeverityTask:
    case DiagnosticCode::kElabGeneral:
    case DiagnosticCode::kIoError:
    case DiagnosticCode::kCliUsage:
    case DiagnosticCode::kRuntimeError:
    case DiagnosticCode::kWatchdogError:
    case DiagnosticCode::kInternalError:
      return DiagnosticWaivability::kHardError;
  }
  return DiagnosticWaivability::kHardError;
}

std::span<const DiagnosticCode> AllDiagnosticCodes() noexcept {
  return kAllDiagnosticCodes;
}

bool DiagnosticMatchesTarget(DiagnosticCode code, std::string_view target) noexcept {
  if (target.empty()) {
    return false;
  }
  if (EqualsIgnoreCase(target, "all")) {
    return true;
  }
  if (EqualsIgnoreCase(target, DiagnosticCodeId(code))) {
    return true;
  }
  if (EqualsIgnoreCase(target, DiagnosticCodeSlug(code))) {
    return true;
  }
  const std::string_view group = DiagnosticGroup(code);
  return !group.empty() && EqualsIgnoreCase(target, group);
}

bool IsKnownDiagnosticTarget(std::string_view target) noexcept {
  if (target.empty()) {
    return false;
  }
  if (EqualsIgnoreCase(target, "all")) {
    return true;
  }
  for (DiagnosticCode code : kAllDiagnosticCodes) {
    if (DiagnosticMatchesTarget(code, target)) {
      return true;
    }
  }
  return false;
}

bool TargetMatchesAnyRelaxableError(std::string_view target) noexcept {
  if (target.empty()) {
    return false;
  }
  for (DiagnosticCode code : kAllDiagnosticCodes) {
    if (DiagnosticCodeWaivability(code) == DiagnosticWaivability::kRelaxableError &&
        DiagnosticMatchesTarget(code, target)) {
      return true;
    }
  }
  return false;
}

bool TargetMatchesOnlyHardError(std::string_view target) noexcept {
  if (target.empty()) {
    return false;
  }
  bool matched_any = false;
  for (DiagnosticCode code : kAllDiagnosticCodes) {
    if (DiagnosticMatchesTarget(code, target)) {
      matched_any = true;
      if (DiagnosticCodeWaivability(code) != DiagnosticWaivability::kHardError) {
        return false;
      }
    }
  }
  return matched_any;
}

std::string_view DiagnosticSeverityName(DiagnosticSeverity sev) noexcept {
  switch (sev) {
    case DiagnosticSeverity::kError:
      return "error";
    case DiagnosticSeverity::kWarning:
      return "warning";
    case DiagnosticSeverity::kNote:
      return "note";
  }
  return "error";
}

std::string_view DiagnosticCodeId(DiagnosticCode code) noexcept {
  switch (code) {
    case DiagnosticCode::kLexUnterminatedString:
      return "E1001";
    case DiagnosticCode::kLexInvalidNumber:
      return "E1002";
    case DiagnosticCode::kLexUnexpectedChar:
      return "E1003";
    case DiagnosticCode::kPpIncludeNotFound:
      return "E1501";
    case DiagnosticCode::kPpIncludeDepth:
      return "E1502";
    case DiagnosticCode::kPpUndefinedMacro:
      return "E1503";
    case DiagnosticCode::kPpMacroDepth:
      return "E1504";
    case DiagnosticCode::kPpMacroArgs:
      return "E1505";
    case DiagnosticCode::kPpDirectiveSyntax:
      return "E1506";
    case DiagnosticCode::kPpConditionalMismatch:
      return "E1507";
    case DiagnosticCode::kPpTimescale:
      return "E1508";
    case DiagnosticCode::kPpRedefinedMacro:
      return "W1501";
    case DiagnosticCode::kParseUnexpectedToken:
      return "E2001";
    case DiagnosticCode::kParseExpectedToken:
      return "E2002";
    case DiagnosticCode::kParseExpectedIdent:
      return "E2003";
    case DiagnosticCode::kParseUnsupportedConstruct:
      return "E2004";
    case DiagnosticCode::kParseInvalidExpr:
      return "E2005";
    case DiagnosticCode::kParseInvalidDecl:
      return "E2006";
    case DiagnosticCode::kElabNoModules:
      return "E3001";
    case DiagnosticCode::kElabUnknownTop:
      return "E3002";
    case DiagnosticCode::kElabUnknownModule:
      return "E3003";
    case DiagnosticCode::kElabUnknownPackage:
      return "E3004";
    case DiagnosticCode::kElabUnknownIdent:
      return "E3005";
    case DiagnosticCode::kElabUnknownSubprogram:
      return "E3006";
    case DiagnosticCode::kElabConstExpr:
      return "E3007";
    case DiagnosticCode::kElabHierarchyDepth:
      return "E3008";
    case DiagnosticCode::kElabGenerateLimit:
      return "E3009";
    case DiagnosticCode::kElabUnsupportedTarget:
      return "E3010";
    case DiagnosticCode::kElabUnknownPort:
      return "E3011";
    case DiagnosticCode::kElabUnknownParam:
      return "E3012";
    case DiagnosticCode::kElabEnumRangeIllegal:
      return "E3013";
    case DiagnosticCode::kElabRefBindingIllegal:
      return "E3014";
    case DiagnosticCode::kElabConfigBinding:
      return "E3015";
    case DiagnosticCode::kElabLrmEditionFeature:
      return "E3016";
    case DiagnosticCode::kElabDisabledEdition:
      return "E3017";
    case DiagnosticCode::kElabDefaultNettypeNone:
      return "E3018";
    case DiagnosticCode::kElabInterfaceClassConformance:
      return "E3019";
    case DiagnosticCode::kElabAccessViolation:
      return "E3020";
    case DiagnosticCode::kElabRestrictedTypeParam:
      return "E3021";
    case DiagnosticCode::kElabSeverityTask:
      return "E3022";
    case DiagnosticCode::kElabBindUnmatchedWildcard:
      return "W3023";
    case DiagnosticCode::kElabGeneral:
      return "E3099";
    case DiagnosticCode::kWarnUnusedSignal:
      return "W3001";
    case DiagnosticCode::kWarnDuplicatePortConn:
      return "W3002";
    case DiagnosticCode::kWarnEmptyModule:
      return "W3003";
    case DiagnosticCode::kWarnWidthTruncation:
      return "W3504";
    case DiagnosticCode::kWarnWidthExtension:
      return "W3505";
    case DiagnosticCode::kWarnSignedUnsignedMix:
      return "W3506";
    case DiagnosticCode::kWarnPortWidthMismatch:
      return "W3507";
    case DiagnosticCode::kWarnShadowedDecl:
      return "W3508";
    case DiagnosticCode::kWarnDefparamDeprecated:
      return "W3509";
    case DiagnosticCode::kIoError:
      return "E4001";
    case DiagnosticCode::kCliUsage:
      return "E4002";
    case DiagnosticCode::kRuntimeError:
      return "E5001";
    case DiagnosticCode::kWatchdogError:
      return "E5002";
    case DiagnosticCode::kInternalError:
      return "E9001";
    case DiagnosticCode::kNote:
      return "N0001";
  }
  return "E9001";
}

std::string_view DiagnosticCodeSlug(DiagnosticCode code) noexcept {
  switch (code) {
    case DiagnosticCode::kLexUnterminatedString:
      return "unterminated-string";
    case DiagnosticCode::kLexInvalidNumber:
      return "invalid-number";
    case DiagnosticCode::kLexUnexpectedChar:
      return "unexpected-char";
    case DiagnosticCode::kPpIncludeNotFound:
      return "include-not-found";
    case DiagnosticCode::kPpIncludeDepth:
      return "include-depth";
    case DiagnosticCode::kPpUndefinedMacro:
      return "undefined-macro";
    case DiagnosticCode::kPpMacroDepth:
      return "macro-depth";
    case DiagnosticCode::kPpMacroArgs:
      return "macro-args";
    case DiagnosticCode::kPpDirectiveSyntax:
      return "directive-syntax";
    case DiagnosticCode::kPpConditionalMismatch:
      return "conditional-mismatch";
    case DiagnosticCode::kPpTimescale:
      return "invalid-timescale";
    case DiagnosticCode::kPpRedefinedMacro:
      return "macro-redefined";
    case DiagnosticCode::kParseUnexpectedToken:
      return "unexpected-token";
    case DiagnosticCode::kParseExpectedToken:
      return "expected-token";
    case DiagnosticCode::kParseExpectedIdent:
      return "expected-identifier";
    case DiagnosticCode::kParseUnsupportedConstruct:
      return "unsupported-construct";
    case DiagnosticCode::kParseInvalidExpr:
      return "invalid-expr";
    case DiagnosticCode::kParseInvalidDecl:
      return "invalid-decl";
    case DiagnosticCode::kElabNoModules:
      return "no-modules";
    case DiagnosticCode::kElabUnknownTop:
      return "unknown-top";
    case DiagnosticCode::kElabUnknownModule:
      return "unknown-module";
    case DiagnosticCode::kElabUnknownPackage:
      return "unknown-package";
    case DiagnosticCode::kElabUnknownIdent:
      return "unknown-identifier";
    case DiagnosticCode::kElabUnknownSubprogram:
      return "unknown-subprogram";
    case DiagnosticCode::kElabConstExpr:
      return "const-expr";
    case DiagnosticCode::kElabHierarchyDepth:
      return "hierarchy-depth";
    case DiagnosticCode::kElabGenerateLimit:
      return "generate-limit";
    case DiagnosticCode::kElabUnsupportedTarget:
      return "unsupported-target";
    case DiagnosticCode::kElabUnknownPort:
      return "unknown-port";
    case DiagnosticCode::kElabUnknownParam:
      return "unknown-param";
    case DiagnosticCode::kElabEnumRangeIllegal:
      return "enum-range-illegal";
    case DiagnosticCode::kElabRefBindingIllegal:
      return "ref-binding-illegal";
    case DiagnosticCode::kElabConfigBinding:
      return "config-binding";
    case DiagnosticCode::kElabLrmEditionFeature:
      return "lrm-edition-feature";
    case DiagnosticCode::kElabDisabledEdition:
      return "disabled-edition";
    case DiagnosticCode::kElabDefaultNettypeNone:
      return "default-nettype-none";
    case DiagnosticCode::kElabInterfaceClassConformance:
      return "interface-class-conformance";
    case DiagnosticCode::kElabAccessViolation:
      return "access-violation";
    case DiagnosticCode::kElabRestrictedTypeParam:
      return "restricted-type-param";
    case DiagnosticCode::kElabSeverityTask:
      return "elab-severity-task";
    case DiagnosticCode::kElabBindUnmatchedWildcard:
      return "bind-unmatched-wildcard";
    case DiagnosticCode::kElabGeneral:
      return "elaboration";
    case DiagnosticCode::kWarnUnusedSignal:
      return "unused-signal";
    case DiagnosticCode::kWarnDuplicatePortConn:
      return "duplicate-port-connection";
    case DiagnosticCode::kWarnEmptyModule:
      return "empty-module";
    case DiagnosticCode::kWarnWidthTruncation:
      return "width-truncation";
    case DiagnosticCode::kWarnWidthExtension:
      return "width-extension";
    case DiagnosticCode::kWarnSignedUnsignedMix:
      return "signed-unsigned-mix";
    case DiagnosticCode::kWarnPortWidthMismatch:
      return "port-width-mismatch";
    case DiagnosticCode::kWarnShadowedDecl:
      return "shadowed-decl";
    case DiagnosticCode::kWarnDefparamDeprecated:
      return "defparam-deprecated";
    case DiagnosticCode::kIoError:
      return "io-error";
    case DiagnosticCode::kCliUsage:
      return "cli-usage";
    case DiagnosticCode::kRuntimeError:
      return "runtime-error";
    case DiagnosticCode::kWatchdogError:
      return "watchdog-error";
    case DiagnosticCode::kInternalError:
      return "internal-error";
    case DiagnosticCode::kNote:
      return "note";
  }
  return "internal-error";
}

std::string_view DiagnosticClause(DiagnosticCode code) noexcept {
  switch (code) {
    case DiagnosticCode::kLexUnterminatedString:
      return "IEEE 1800-2023 §5.9";
    case DiagnosticCode::kLexInvalidNumber:
      return "IEEE 1800-2023 §5.7";
    case DiagnosticCode::kLexUnexpectedChar:
      return "IEEE 1800-2023 §5.2";
    case DiagnosticCode::kPpIncludeNotFound:
    case DiagnosticCode::kPpIncludeDepth:
      return "IEEE 1800-2023 §22.4";
    case DiagnosticCode::kPpUndefinedMacro:
    case DiagnosticCode::kPpMacroDepth:
    case DiagnosticCode::kPpMacroArgs:
    case DiagnosticCode::kPpRedefinedMacro:
      return "IEEE 1800-2023 §22.5.1";
    case DiagnosticCode::kPpDirectiveSyntax:
      return "IEEE 1800-2023 §22.1";
    case DiagnosticCode::kPpConditionalMismatch:
      return "IEEE 1800-2023 §22.6";
    case DiagnosticCode::kPpTimescale:
      return "IEEE 1800-2023 §22.7";
    case DiagnosticCode::kParseUnexpectedToken:
    case DiagnosticCode::kParseExpectedToken:
    case DiagnosticCode::kParseUnsupportedConstruct:
      return "IEEE 1800-2023 §A.1";
    case DiagnosticCode::kParseExpectedIdent:
      return "IEEE 1800-2023 §5.6";
    case DiagnosticCode::kParseInvalidExpr:
      return "IEEE 1800-2023 §11.2";
    case DiagnosticCode::kParseInvalidDecl:
      return "IEEE 1800-2023 §6.2";
    case DiagnosticCode::kElabNoModules:
    case DiagnosticCode::kWarnEmptyModule:
      return "IEEE 1800-2023 §23.2";
    case DiagnosticCode::kElabUnknownTop:
      return "IEEE 1800-2023 §23.3.1";
    case DiagnosticCode::kElabUnknownModule:
    case DiagnosticCode::kElabHierarchyDepth:
      return "IEEE 1800-2023 §23.3.2";
    case DiagnosticCode::kElabUnknownPackage:
      return "IEEE 1800-2023 §26.3";
    case DiagnosticCode::kElabUnknownIdent:
    case DiagnosticCode::kWarnShadowedDecl:
      return "IEEE 1800-2023 §23.9";
    case DiagnosticCode::kElabUnknownSubprogram:
      return "IEEE 1800-2023 §13.5";
    case DiagnosticCode::kElabConstExpr:
      return "IEEE 1800-2023 §11.2.1";
    case DiagnosticCode::kElabGenerateLimit:
      return "IEEE 1800-2023 §27.4";
    case DiagnosticCode::kElabUnsupportedTarget:
      return "IEEE 1800-2023 §23.3";
    case DiagnosticCode::kElabUnknownPort:
    case DiagnosticCode::kWarnDuplicatePortConn:
      return "IEEE 1800-2023 §23.3.2.2";
    case DiagnosticCode::kElabUnknownParam:
      return "IEEE 1800-2023 §23.10.2.2";
    case DiagnosticCode::kElabEnumRangeIllegal:
      return "IEEE 1800-2023 §6.19";
    case DiagnosticCode::kElabRefBindingIllegal:
      return "IEEE 1800-2023 §13.5.2";
    case DiagnosticCode::kElabConfigBinding:
      return "IEEE 1800-2023 §33.4";
    case DiagnosticCode::kElabLrmEditionFeature:
      return "IEEE 1800-2023 §1.4";
    case DiagnosticCode::kElabDisabledEdition:
      return "IEEE 1800-2023 §22.14";
    case DiagnosticCode::kElabDefaultNettypeNone:
      return "IEEE 1800-2023 §22.8";
    case DiagnosticCode::kElabInterfaceClassConformance:
      return "IEEE 1800-2023 §8.26";
    case DiagnosticCode::kElabAccessViolation:
      return "IEEE 1800-2023 §8.18";
    case DiagnosticCode::kElabRestrictedTypeParam:
      return "IEEE 1800-2023 §6.20.3";
    case DiagnosticCode::kElabSeverityTask:
      return "IEEE 1800-2023 §20.11";
    case DiagnosticCode::kElabBindUnmatchedWildcard:
      return "IEEE 1800-2023 §23.3.2.4";
    case DiagnosticCode::kElabGeneral:
      return "IEEE 1800-2023 §23.10";
    case DiagnosticCode::kWarnUnusedSignal:
      return "IEEE 1800-2023 §6.5";
    case DiagnosticCode::kWarnWidthTruncation:
    case DiagnosticCode::kWarnWidthExtension:
      return "IEEE 1800-2023 §10.7";
    case DiagnosticCode::kWarnSignedUnsignedMix:
      return "IEEE 1800-2023 §11.8.1";
    case DiagnosticCode::kWarnPortWidthMismatch:
      return "IEEE 1800-2023 §23.3.3.2";
    case DiagnosticCode::kWarnDefparamDeprecated:
      return "IEEE 1800-2023 §23.10.1";
    case DiagnosticCode::kIoError:
    case DiagnosticCode::kCliUsage:
    case DiagnosticCode::kRuntimeError:
    case DiagnosticCode::kWatchdogError:
    case DiagnosticCode::kInternalError:
    case DiagnosticCode::kNote:
      return "";
  }
  return "";
}

std::string_view DiagnosticGroup(DiagnosticCode code) noexcept {
  switch (code) {
    case DiagnosticCode::kPpRedefinedMacro:
      return "preprocessor";
    case DiagnosticCode::kWarnUnusedSignal:
      return "unused";
    case DiagnosticCode::kWarnDuplicatePortConn:
    case DiagnosticCode::kElabBindUnmatchedWildcard:
      return "ports";
    case DiagnosticCode::kWarnEmptyModule:
      return "module";
    case DiagnosticCode::kWarnWidthTruncation:
    case DiagnosticCode::kWarnWidthExtension:
    case DiagnosticCode::kWarnPortWidthMismatch:
      return "width";
    case DiagnosticCode::kWarnSignedUnsignedMix:
      return "signedness";
    case DiagnosticCode::kWarnShadowedDecl:
      return "shadow";
    case DiagnosticCode::kWarnDefparamDeprecated:
      return "deprecated";
    case DiagnosticCode::kLexUnterminatedString:
    case DiagnosticCode::kLexInvalidNumber:
    case DiagnosticCode::kLexUnexpectedChar:
    case DiagnosticCode::kPpIncludeNotFound:
    case DiagnosticCode::kPpIncludeDepth:
    case DiagnosticCode::kPpUndefinedMacro:
    case DiagnosticCode::kPpMacroDepth:
    case DiagnosticCode::kPpMacroArgs:
    case DiagnosticCode::kPpDirectiveSyntax:
    case DiagnosticCode::kPpConditionalMismatch:
    case DiagnosticCode::kPpTimescale:
    case DiagnosticCode::kParseUnexpectedToken:
    case DiagnosticCode::kParseExpectedToken:
    case DiagnosticCode::kParseExpectedIdent:
    case DiagnosticCode::kParseUnsupportedConstruct:
    case DiagnosticCode::kParseInvalidExpr:
    case DiagnosticCode::kParseInvalidDecl:
    case DiagnosticCode::kElabNoModules:
    case DiagnosticCode::kElabUnknownTop:
    case DiagnosticCode::kElabUnknownModule:
    case DiagnosticCode::kElabUnknownPackage:
    case DiagnosticCode::kElabUnknownIdent:
    case DiagnosticCode::kElabUnknownSubprogram:
    case DiagnosticCode::kElabConstExpr:
    case DiagnosticCode::kElabHierarchyDepth:
    case DiagnosticCode::kElabGenerateLimit:
    case DiagnosticCode::kElabUnsupportedTarget:
    case DiagnosticCode::kElabUnknownPort:
    case DiagnosticCode::kElabUnknownParam:
    case DiagnosticCode::kElabEnumRangeIllegal:
    case DiagnosticCode::kElabRefBindingIllegal:
    case DiagnosticCode::kElabConfigBinding:
    case DiagnosticCode::kElabLrmEditionFeature:
    case DiagnosticCode::kElabDisabledEdition:
    case DiagnosticCode::kElabDefaultNettypeNone:
    case DiagnosticCode::kElabInterfaceClassConformance:
    case DiagnosticCode::kElabAccessViolation:
    case DiagnosticCode::kElabRestrictedTypeParam:
    case DiagnosticCode::kElabSeverityTask:
    case DiagnosticCode::kElabGeneral:
    case DiagnosticCode::kIoError:
    case DiagnosticCode::kCliUsage:
    case DiagnosticCode::kRuntimeError:
    case DiagnosticCode::kWatchdogError:
    case DiagnosticCode::kInternalError:
    case DiagnosticCode::kNote:
      return "";
  }
  return "";
}

ErrorCode DiagnosticCodeToErrorCode(DiagnosticCode code) noexcept {
  switch (code) {
    case DiagnosticCode::kLexUnterminatedString:
    case DiagnosticCode::kLexInvalidNumber:
    case DiagnosticCode::kLexUnexpectedChar:
    case DiagnosticCode::kPpIncludeNotFound:
    case DiagnosticCode::kPpIncludeDepth:
    case DiagnosticCode::kPpUndefinedMacro:
    case DiagnosticCode::kPpMacroDepth:
    case DiagnosticCode::kPpMacroArgs:
    case DiagnosticCode::kPpDirectiveSyntax:
    case DiagnosticCode::kPpConditionalMismatch:
    case DiagnosticCode::kPpTimescale:
    case DiagnosticCode::kPpRedefinedMacro:
    case DiagnosticCode::kParseUnexpectedToken:
    case DiagnosticCode::kParseExpectedToken:
    case DiagnosticCode::kParseExpectedIdent:
    case DiagnosticCode::kParseInvalidExpr:
    case DiagnosticCode::kParseInvalidDecl:
      return ErrorCode::kCompile;
    case DiagnosticCode::kParseUnsupportedConstruct:
      return ErrorCode::kUnsupportedConstruct;
    case DiagnosticCode::kElabNoModules:
    case DiagnosticCode::kElabUnknownTop:
    case DiagnosticCode::kElabUnknownModule:
    case DiagnosticCode::kElabUnknownPackage:
    case DiagnosticCode::kElabUnknownIdent:
    case DiagnosticCode::kElabUnknownSubprogram:
    case DiagnosticCode::kElabConstExpr:
    case DiagnosticCode::kElabHierarchyDepth:
    case DiagnosticCode::kElabGenerateLimit:
    case DiagnosticCode::kElabUnsupportedTarget:
    case DiagnosticCode::kElabUnknownPort:
    case DiagnosticCode::kElabUnknownParam:
    case DiagnosticCode::kElabEnumRangeIllegal:
    case DiagnosticCode::kElabRefBindingIllegal:
    case DiagnosticCode::kElabConfigBinding:
    case DiagnosticCode::kElabLrmEditionFeature:
    case DiagnosticCode::kElabDisabledEdition:
    case DiagnosticCode::kElabDefaultNettypeNone:
    case DiagnosticCode::kElabInterfaceClassConformance:
    case DiagnosticCode::kElabAccessViolation:
    case DiagnosticCode::kElabRestrictedTypeParam:
    case DiagnosticCode::kElabSeverityTask:
    case DiagnosticCode::kElabBindUnmatchedWildcard:
    case DiagnosticCode::kElabGeneral:
    case DiagnosticCode::kWarnUnusedSignal:
    case DiagnosticCode::kWarnDuplicatePortConn:
    case DiagnosticCode::kWarnEmptyModule:
    case DiagnosticCode::kWarnWidthTruncation:
    case DiagnosticCode::kWarnWidthExtension:
    case DiagnosticCode::kWarnSignedUnsignedMix:
    case DiagnosticCode::kWarnPortWidthMismatch:
    case DiagnosticCode::kWarnShadowedDecl:
    case DiagnosticCode::kWarnDefparamDeprecated:
      return ErrorCode::kElaboration;
    case DiagnosticCode::kIoError:
      return ErrorCode::kIo;
    case DiagnosticCode::kCliUsage:
      return ErrorCode::kInvalidOption;
    case DiagnosticCode::kRuntimeError:
      return ErrorCode::kRuntime;
    case DiagnosticCode::kWatchdogError:
      return ErrorCode::kTimeLimit;
    case DiagnosticCode::kInternalError:
    case DiagnosticCode::kNote:
      return ErrorCode::kInternal;
  }
  return ErrorCode::kInternal;
}

DiagnosticCode ErrorCodeToDiagnosticCode(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::kIo:
      return DiagnosticCode::kIoError;
    case ErrorCode::kInvalidOption:
    case ErrorCode::kSignalNotFound:
    case ErrorCode::kScopeNotFound:
    case ErrorCode::kInvalidWidth:
      return DiagnosticCode::kCliUsage;
    case ErrorCode::kCompile:
      return DiagnosticCode::kParseUnexpectedToken;
    case ErrorCode::kElaboration:
      return DiagnosticCode::kElabGeneral;
    case ErrorCode::kUnsupportedConstruct:
      return DiagnosticCode::kParseUnsupportedConstruct;
    case ErrorCode::kRuntime:
      return DiagnosticCode::kRuntimeError;
    case ErrorCode::kTimeLimit:
    case ErrorCode::kMemoryBudgetExceeded:
    case ErrorCode::kWatchdogTimeout:
    case ErrorCode::kResourceLimit:
    case ErrorCode::kCancelled:
      return DiagnosticCode::kWatchdogError;
    case ErrorCode::kInternal:
      return DiagnosticCode::kInternalError;
  }
  return DiagnosticCode::kInternalError;
}

Diagnostic Diagnostic::MakeError(DiagnosticCode code, std::string message, DiagnosticSpan span) {
  return Diagnostic{
      .severity = DiagnosticSeverity::kError,
      .code = code,
      .message = std::move(message),
      .span = std::move(span),
      .notes = {},
      .suggestions = {},
      .promoted_from_warning = false,
      .demoted_from_error = false,
  };
}

Diagnostic Diagnostic::MakeWarning(DiagnosticCode code, std::string message, DiagnosticSpan span) {
  return Diagnostic{
      .severity = DiagnosticSeverity::kWarning,
      .code = code,
      .message = std::move(message),
      .span = std::move(span),
      .notes = {},
      .suggestions = {},
      .promoted_from_warning = false,
      .demoted_from_error = false,
  };
}

Diagnostic Diagnostic::FromError(const Error& err, uint32_t span_len) {
  Diagnostic d = MakeError(ErrorCodeToDiagnosticCode(err.code), err.message,
                           DiagnosticSpan::FromSourceLoc(err.loc, span_len));
  d.suggestions = err.suggestions;
  return d;
}

Diagnostic Diagnostic::WithNote(std::string note_msg, DiagnosticSpan note_span) && {
  notes.push_back(DiagnosticNote{.message = std::move(note_msg), .span = std::move(note_span)});
  return std::move(*this);
}

Diagnostic Diagnostic::WithSuggestions(std::vector<std::string> hints) && {
  suggestions = std::move(hints);
  return std::move(*this);
}

void Diagnostic::AttachMacroStack(std::span<const MacroExpansionFrame> frames) {
  for (const MacroExpansionFrame& f : frames) {
    notes.push_back(DiagnosticNote{
        .message = "in expansion of macro '" + f.macro_name + "'",
        .span = f.call_site,
    });
    if (f.def_site.IsKnown()) {
      notes.push_back(DiagnosticNote{
          .message = "macro '" + f.macro_name + "' defined here",
          .span = f.def_site,
      });
    }
  }
}

void DiagnosticFilter::AddSuppress(std::string id) {
  if (!id.empty()) {
    suppressed_warnings.push_back(id);
    rules.push_back(Rule{.target = std::move(id), .action = RuleAction::kSuppress});
  }
}

void DiagnosticFilter::AddEnable(std::string id) {
  if (!id.empty()) {
    rules.push_back(Rule{.target = std::move(id), .action = RuleAction::kEnable});
  }
}

void DiagnosticFilter::AddPromoteToError(std::string id) {
  if (!id.empty()) {
    promoted_errors.push_back(id);
    rules.push_back(Rule{.target = std::move(id), .action = RuleAction::kPromoteToError});
  }
}

void DiagnosticFilter::AddDemoteFromError(std::string id) {
  if (!id.empty()) {
    rules.push_back(Rule{.target = std::move(id), .action = RuleAction::kDemoteFromError});
  }
}

void DiagnosticFilter::AddDemoteToWarning(std::string target) {
  if (!target.empty()) {
    rules.push_back(Rule{.target = std::move(target), .action = RuleAction::kDemoteToWarning});
  }
}

bool DiagnosticFilter::IsSuppressed(DiagnosticCode code) const noexcept {
  const DiagnosticWaivability waiv = DiagnosticCodeWaivability(code);
  if (waiv == DiagnosticWaivability::kHardError || waiv == DiagnosticWaivability::kNote) {
    return false;
  }
  if (waiv == DiagnosticWaivability::kRelaxableError) {
    return EvaluateRelaxableFilter(*this, code).suppressed;
  }
  if (waiv == DiagnosticWaivability::kStrictIeeeWarning && strict_ieee) {
    return false;
  }
  return EvaluateWarningFilter(*this, code).suppressed;
}

bool DiagnosticFilter::IsPromotedToError(DiagnosticCode code) const noexcept {
  const DiagnosticWaivability waiv = DiagnosticCodeWaivability(code);
  if (waiv == DiagnosticWaivability::kHardError || waiv == DiagnosticWaivability::kNote) {
    return false;
  }
  if (waiv == DiagnosticWaivability::kRelaxableError) {
    const RelaxableDecision d = EvaluateRelaxableFilter(*this, code);
    return d.demoted && !d.suppressed && d.promoted;
  }
  if (waiv == DiagnosticWaivability::kStrictIeeeWarning && strict_ieee) {
    return true;
  }
  const FilterDecision decision = EvaluateWarningFilter(*this, code);
  return !decision.suppressed && decision.promoted;
}

bool DiagnosticFilter::IsDemotedToWarning(DiagnosticCode code) const noexcept {
  if (DiagnosticCodeWaivability(code) != DiagnosticWaivability::kRelaxableError) {
    return false;
  }
  const RelaxableDecision d = EvaluateRelaxableFilter(*this, code);
  return d.demoted && !d.suppressed && !d.promoted;
}

std::optional<DiagnosticFormat> ParseDiagnosticFormat(std::string_view text) noexcept {
  if (EqualsIgnoreCase(text, "human")) {
    return DiagnosticFormat::kHuman;
  }
  if (EqualsIgnoreCase(text, "json")) {
    return DiagnosticFormat::kJson;
  }
  if (EqualsIgnoreCase(text, "sarif")) {
    return DiagnosticFormat::kSarif;
  }
  return std::nullopt;
}

void DiagnosticBag::SuppressGroup(std::string_view group) {
  if (!group.empty()) {
    filter_.AddSuppress(std::string(group));
  }
}

void DiagnosticBag::PromoteGroupToError(std::string_view group) {
  if (!group.empty()) {
    filter_.AddPromoteToError(std::string(group));
  }
}

void DiagnosticBag::PromoteCodeToError(std::string_view code_or_slug) {
  if (!code_or_slug.empty()) {
    filter_.AddPromoteToError(std::string(code_or_slug));
  }
}

void DiagnosticBag::SetWaiverSet(std::shared_ptr<const WaiverSet> waivers) {
  waiver_set_ = std::move(waivers);
  waiver_hit_counts_.assign(waiver_set_ ? waiver_set_->Size() : 0u, 0u);
}

void DiagnosticBag::SetInlineWaivers(std::shared_ptr<const InlineWaiverTable> inline_waivers) {
  inline_waivers_ = std::move(inline_waivers);
}

bool DiagnosticBag::ApplyWarningFlag(std::string_view flag) {
  if (flag == "--strict-ieee") {
    filter_.SetStrictIeee(true);
    return true;
  }
  if (!flag.starts_with("-W") || flag.size() <= 2u) {
    return false;
  }
  const std::string_view body = flag.substr(2u);
  if (body == "error") {
    filter_.warnings_as_errors = true;
    filter_.AddPromoteToError("all");
    return true;
  }
  if (body == "no-error") {
    filter_.warnings_as_errors = false;
    filter_.AddDemoteFromError("all");
    return true;
  }
  if (body.starts_with("warn=")) {
    const std::string_view target = body.substr(5u);
    if (!IsKnownDiagnosticTarget(target) || !TargetMatchesAnyRelaxableError(target)) {
      return false;
    }
    filter_.AddDemoteToWarning(std::string(target));
    return true;
  }
  if (body.starts_with("error=")) {
    const std::string_view target = body.substr(6u);
    if (!IsKnownDiagnosticTarget(target)) {
      return false;
    }
    if (EqualsIgnoreCase(target, "all")) {
      filter_.warnings_as_errors = true;
    }
    filter_.AddPromoteToError(std::string(target));
    return true;
  }
  if (body.starts_with("no-error=")) {
    const std::string_view target = body.substr(9u);
    if (!IsKnownDiagnosticTarget(target)) {
      return false;
    }
    if (EqualsIgnoreCase(target, "all")) {
      filter_.warnings_as_errors = false;
    }
    filter_.AddDemoteFromError(std::string(target));
    return true;
  }
  if (body.starts_with("no-")) {
    const std::string_view target = body.substr(3u);
    if (!IsKnownDiagnosticTarget(target) || TargetMatchesOnlyHardError(target)) {
      return false;
    }
    filter_.AddSuppress(std::string(target));
    return true;
  }
  if (!IsKnownDiagnosticTarget(body)) {
    return false;
  }
  filter_.AddEnable(std::string(body));
  return true;
}

void DiagnosticBag::Emit(Diagnostic diag) {
  EmitImpl(std::move(diag), /*record_waiver_hits=*/true);
}

void DiagnosticBag::EmitImpl(Diagnostic diag, bool record_waiver_hits) {
  const DiagnosticWaivability waiv = DiagnosticCodeWaivability(diag.code);
  // Normalize diagnostics that were previously demoted or promoted (e.g. via MergeFrom) so
  // re-evaluation under this bag's policy cannot bypass `--strict-ieee` or corrupt metadata flags.
  if (waiv == DiagnosticWaivability::kRelaxableError) {
    if (diag.demoted_from_error) {
      diag.severity = DiagnosticSeverity::kError;
      diag.demoted_from_error = false;
    }
    if (diag.promoted_from_warning) {
      diag.promoted_from_warning = false;
    }
  } else if (waiv == DiagnosticWaivability::kStrictIeeeWarning &&
             diag.severity != DiagnosticSeverity::kNote) {
    diag.severity = filter_.strict_ieee ? DiagnosticSeverity::kError : DiagnosticSeverity::kWarning;
    diag.promoted_from_warning = false;
    diag.demoted_from_error = false;
  } else if (waiv == DiagnosticWaivability::kWarning && diag.promoted_from_warning) {
    diag.severity = DiagnosticSeverity::kWarning;
    diag.promoted_from_warning = false;
  }

  const DiagnosticSeverity orig_severity = diag.severity;
  const bool is_hard_error =
      (orig_severity == DiagnosticSeverity::kError &&
       (waiv == DiagnosticWaivability::kHardError ||
        (waiv == DiagnosticWaivability::kStrictIeeeWarning && filter_.strict_ieee)));
  const bool is_relaxable_error = (orig_severity == DiagnosticSeverity::kError &&
                                   waiv == DiagnosticWaivability::kRelaxableError);

  if (orig_severity != DiagnosticSeverity::kNote && !is_hard_error) {
    // Layer 1: CLI DiagnosticFilter rules.
    if (orig_severity == DiagnosticSeverity::kWarning) {
      const FilterDecision decision = EvaluateWarningFilter(filter_, diag.code);
      if (decision.suppressed) {
        ++suppressed_count_;
        return;
      }
      if (decision.promoted) {
        diag.severity = DiagnosticSeverity::kError;
        diag.promoted_from_warning = true;
      }
    } else if (is_relaxable_error && !filter_.strict_ieee) {
      const RelaxableDecision decision = EvaluateRelaxableFilter(filter_, diag.code);
      if (decision.suppressed) {
        ++suppressed_count_;
        return;
      }
      if (decision.demoted) {
        if (decision.promoted) {
          diag.severity = DiagnosticSeverity::kError;
          diag.promoted_from_warning = true;
          diag.demoted_from_error = false;
        } else {
          diag.severity = DiagnosticSeverity::kWarning;
          diag.demoted_from_error = true;
          diag.promoted_from_warning = false;
        }
      }
    }

    // Resolve file path for Layer 2 & Layer 3 matching when only file_id is populated.
    std::string_view resolved_path = diag.span.file_path;
    if (resolved_path.empty() && diag.span.file_id != 0 && source_lookup_.file_path) {
      resolved_path = source_lookup_.file_path(diag.span.file_id);
    }

    // Layer 2: Scoped TOML waiver set.
    if (waiver_set_ != nullptr && (!is_relaxable_error || !filter_.strict_ieee)) {
      size_t matched_idx = 0;
      if (const auto action =
              waiver_set_->Match(diag, resolved_path, filter_.strict_ieee, &matched_idx);
          action.has_value()) {
        if (record_waiver_hits && matched_idx < waiver_hit_counts_.size()) {
          ++waiver_hit_counts_[matched_idx];
        }
        switch (*action) {
          case WaiverAction::kWaive:
            ++waived_count_;
            return;
          case WaiverAction::kWarn:
            diag.severity = DiagnosticSeverity::kWarning;
            diag.promoted_from_warning = false;
            diag.demoted_from_error = is_relaxable_error;
            break;
          case WaiverAction::kError:
            diag.severity = DiagnosticSeverity::kError;
            diag.demoted_from_error = false;
            diag.promoted_from_warning = (orig_severity == DiagnosticSeverity::kWarning);
            break;
        }
      }
    }

    // Layer 3: Inline source pragma waiver table.
    if (inline_waivers_ != nullptr && (!is_relaxable_error || !filter_.strict_ieee)) {
      if (inline_waivers_->IsWaived(diag, resolved_path, filter_.strict_ieee)) {
        ++waived_count_;
        return;
      }
    }
  }

  if (diag.severity == DiagnosticSeverity::kError) {
    if (max_errors_ > 0 && error_count_ >= max_errors_) {
      if (!truncated_) {
        truncated_ = true;
        diagnostics_.push_back(Diagnostic{
            .severity = DiagnosticSeverity::kNote,
            .code = DiagnosticCode::kNote,
            .message = "too many errors emitted (limit " + std::to_string(max_errors_) +
                       "); stopping diagnostics",
            .span = {},
            .notes = {},
            .suggestions = {},
            .promoted_from_warning = false,
            .demoted_from_error = false,
        });
      }
      return;
    }
    ++error_count_;
  } else if (diag.severity == DiagnosticSeverity::kWarning) {
    ++warning_count_;
  }

  diagnostics_.push_back(std::move(diag));
}

void DiagnosticBag::EmitError(DiagnosticCode code, std::string message, DiagnosticSpan span,
                              std::vector<std::string> suggestions) {
  Diagnostic d = Diagnostic::MakeError(code, std::move(message), std::move(span));
  d.suggestions = std::move(suggestions);
  Emit(std::move(d));
}

void DiagnosticBag::EmitWarning(DiagnosticCode code, std::string message, DiagnosticSpan span,
                                std::vector<std::string> suggestions) {
  Diagnostic d = Diagnostic::MakeWarning(code, std::move(message), std::move(span));
  d.suggestions = std::move(suggestions);
  Emit(std::move(d));
}

void DiagnosticBag::MergeFrom(const DiagnosticBag& other) {
  if (this == &other) {
    return;
  }
  suppressed_count_ += other.suppressed_count_;
  waived_count_ += other.waived_count_;
  const bool shared_waivers = (waiver_set_ != nullptr && other.waiver_set_ != nullptr &&
                               waiver_set_.get() == other.waiver_set_.get());
  if (shared_waivers) {
    const size_t n = std::min(waiver_hit_counts_.size(), other.waiver_hit_counts_.size());
    for (size_t i = 0; i < n; ++i) {
      waiver_hit_counts_[i] += other.waiver_hit_counts_[i];
    }
  }
  for (const Diagnostic& d : other.diagnostics_) {
    EmitImpl(d, /*record_waiver_hits=*/!shared_waivers);
  }
}

void DiagnosticBag::Clear() noexcept {
  diagnostics_.clear();
  error_count_ = 0;
  warning_count_ = 0;
  suppressed_count_ = 0;
  waived_count_ = 0;
  std::ranges::fill(waiver_hit_counts_, 0u);
  truncated_ = false;
}

ExitCode DiagnosticBag::DetermineExitCode() const noexcept {
  if (!HasErrors()) {
    return ExitCode::kOk;
  }
  bool saw_unsupported = false;
  bool saw_usage_io = false;
  bool saw_watchdog = false;
  bool saw_runtime = false;
  for (const Diagnostic& d : diagnostics_) {
    if (d.severity != DiagnosticSeverity::kError) {
      continue;
    }
    if (d.code == DiagnosticCode::kParseUnsupportedConstruct) {
      saw_unsupported = true;
    } else if (d.code == DiagnosticCode::kIoError || d.code == DiagnosticCode::kCliUsage) {
      saw_usage_io = true;
    } else if (d.code == DiagnosticCode::kWatchdogError ||
               d.code == DiagnosticCode::kInternalError) {
      saw_watchdog = true;
    } else if (d.code == DiagnosticCode::kRuntimeError) {
      saw_runtime = true;
    }
  }
  if (saw_unsupported) {
    return ExitCode::kUnsupported;
  }
  if (saw_usage_io) {
    return ExitCode::kUsage;
  }
  if (saw_watchdog) {
    return ExitCode::kWatchdog;
  }
  if (saw_runtime) {
    return ExitCode::kRuntime;
  }
  return ExitCode::kCompile;
}

Error DiagnosticBag::FirstError() const {
  const Diagnostic* chosen = nullptr;
  for (const Diagnostic& d : diagnostics_) {
    if (d.severity != DiagnosticSeverity::kError) {
      continue;
    }
    if (chosen == nullptr || d.code == DiagnosticCode::kParseUnsupportedConstruct) {
      chosen = &d;
      if (d.code == DiagnosticCode::kParseUnsupportedConstruct) {
        break;
      }
    }
  }
  if (chosen == nullptr) {
    return Error::Make(ErrorCode::kInternal, "no error in diagnostic bag");
  }
  Error e = Error::Make(DiagnosticCodeToErrorCode(chosen->code), chosen->message,
                        SourceLoc{
                            .file = chosen->span.file_id,
                            .line = chosen->span.line,
                            .column = chosen->span.column,
                            .expansion_file = 0,
                            .expansion_line = 0,
                        });
  e.suggestions = chosen->suggestions;
  return e;
}

std::string RenderHuman(const DiagnosticBag& bag, const SourceLookup& src, bool use_color) {
  const std::string_view bold = use_color ? "\033[1m" : "";
  const std::string_view red = use_color ? "\033[1;31m" : "";
  const std::string_view yellow = use_color ? "\033[1;33m" : "";
  const std::string_view cyan = use_color ? "\033[1;36m" : "";
  const std::string_view green = use_color ? "\033[1;32m" : "";
  const std::string_view reset = use_color ? "\033[0m" : "";

  std::string out;
  for (const Diagnostic& d : bag.Diagnostics()) {
    const std::string_view sev_color =
        (d.severity == DiagnosticSeverity::kError)
            ? red
            : ((d.severity == DiagnosticSeverity::kWarning) ? yellow : cyan);

    if (d.span.IsKnown()) {
      out.append(bold);
      out.append(ResolveSpanPath(d.span, src));
      out.push_back(':');
      out.append(std::to_string(d.span.line));
      out.push_back(':');
      out.append(std::to_string(d.span.column > 0 ? d.span.column : 1u));
      out.push_back(':');
      out.append(reset);
      out.push_back(' ');
    }

    const std::string_view cid = DiagnosticCodeId(d.code);
    const std::string_view slug = DiagnosticCodeSlug(d.code);
    if (d.severity == DiagnosticSeverity::kNote) {
      out.append(sev_color);
      out.append("note:");
      out.append(reset);
      out.push_back(' ');
      out.append(d.message);
      out.push_back('\n');
    } else if (d.promoted_from_warning) {
      out.append(sev_color);
      out.append("error[");
      out.append(cid);
      out.append("]:");
      out.append(reset);
      out.push_back(' ');
      out.append(d.message);
      out.append(" [-Werror=");
      out.append(slug);
      out.append("]\n");
    } else if (d.severity == DiagnosticSeverity::kWarning) {
      out.append(sev_color);
      out.append("warning[");
      out.append(cid);
      out.append("]:");
      out.append(reset);
      out.push_back(' ');
      out.append(d.message);
      out.append(" [-W");
      out.append(slug);
      out.append("]\n");
    } else {
      out.append(sev_color);
      out.append("error[");
      out.append(cid);
      out.append("]:");
      out.append(reset);
      out.push_back(' ');
      out.append(d.message);
      out.push_back('\n');
    }

    if (d.span.IsKnown()) {
      AppendSnippet(out, d.span, src, sev_color, reset);
    }

    if (!d.suggestions.empty()) {
      out.append(green);
      out.append("help:");
      out.append(reset);
      out.append(" did you mean ");
      for (size_t i = 0; i < d.suggestions.size(); ++i) {
        if (i > 0) {
          out.append((i + 1 == d.suggestions.size()) ? " or " : ", ");
        }
        out.push_back('\'');
        out.append(d.suggestions[i]);
        out.push_back('\'');
      }
      out.append("?\n");
    }

    for (const DiagnosticNote& n : d.notes) {
      if (n.span.IsKnown()) {
        out.append(bold);
        out.append(ResolveSpanPath(n.span, src));
        out.push_back(':');
        out.append(std::to_string(n.span.line));
        out.push_back(':');
        out.append(std::to_string(n.span.column > 0 ? n.span.column : 1u));
        out.push_back(':');
        out.append(reset);
        out.push_back(' ');
        out.append(cyan);
        out.append("note:");
        out.append(reset);
        out.push_back(' ');
        out.append(n.message);
        out.push_back('\n');
        AppendSnippet(out, n.span, src, cyan, reset);
      } else {
        out.append(cyan);
        out.append("note:");
        out.append(reset);
        out.push_back(' ');
        out.append(n.message);
        out.push_back('\n');
      }
    }
  }

  if (bag.ErrorCount() > 0 || bag.WarningCount() > 0) {
    if (bag.ErrorCount() > 0 && bag.WarningCount() > 0) {
      out.append(std::to_string(bag.ErrorCount()));
      out.append(bag.ErrorCount() == 1 ? " error and " : " errors and ");
      out.append(std::to_string(bag.WarningCount()));
      out.append(bag.WarningCount() == 1 ? " warning generated.\n" : " warnings generated.\n");
    } else if (bag.ErrorCount() > 0) {
      out.append(std::to_string(bag.ErrorCount()));
      out.append(bag.ErrorCount() == 1 ? " error generated.\n" : " errors generated.\n");
    } else {
      out.append(std::to_string(bag.WarningCount()));
      out.append(bag.WarningCount() == 1 ? " warning generated.\n" : " warnings generated.\n");
    }
  }
  return out;
}

}  // namespace sv
