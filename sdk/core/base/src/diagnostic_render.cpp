/// @file
/// @brief Human-readable terminal, JSON, and SARIF renderers for `DiagnosticBag`.
///
/// Invariant: delegates all JSON string escaping to `sv::base::AppendEscapedJson`.

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>

#include "sv/base/diagnostic.hpp"
#include "sv/base/json.hpp"

namespace sv {

namespace {

void AppendJsonString(std::string& out, std::string_view text) {
  sv::base::AppendEscapedJson(out, text);
}

void AppendJsonKey(std::string& out, std::string_view key, bool& first) {
  if (!first) {
    out.push_back(',');
  }
  first = false;
  AppendJsonString(out, key);
  out.push_back(':');
}

void AppendJsonStrField(std::string& out, std::string_view key, std::string_view val, bool& first) {
  AppendJsonKey(out, key, first);
  AppendJsonString(out, val);
}

void AppendJsonUintField(std::string& out, std::string_view key, uint64_t val, bool& first) {
  AppendJsonKey(out, key, first);
  out.append(std::to_string(val));
}

void AppendJsonBoolField(std::string& out, std::string_view key, bool val, bool& first) {
  AppendJsonKey(out, key, first);
  out.append(val ? "true" : "false");
}

std::string_view ResolvePath(const DiagnosticSpan& span, const SourceLookup& src) {
  if (!span.file_path.empty()) {
    return span.file_path;
  }
  if (span.file_id != 0 && src.file_path) {
    const std::string_view p = src.file_path(span.file_id);
    if (!p.empty()) {
      return p;
    }
  }
  return "";
}

std::string_view ResolveLine(const DiagnosticSpan& span, const SourceLookup& src) {
  if (span.file_id != 0 && span.line != 0 && src.line_text) {
    return src.line_text(span.file_id, span.line);
  }
  return "";
}

void AppendSpanJsonField(std::string& out, std::string_view key, const DiagnosticSpan& span,
                         const SourceLookup& src, bool& first) {
  if (!span.IsKnown()) {
    return;
  }
  AppendJsonKey(out, key, first);
  out.push_back('{');
  bool loc_first = true;
  AppendJsonStrField(out, "file", ResolvePath(span, src), loc_first);
  AppendJsonUintField(out, "line", span.line, loc_first);
  AppendJsonUintField(out, "column", span.column > 0 ? span.column : 1u, loc_first);
  AppendJsonUintField(out, "length", span.length > 0 ? span.length : 1u, loc_first);
  if (!span.label.empty()) {
    AppendJsonStrField(out, "label", span.label, loc_first);
  }
  out.push_back('}');
}

void AppendSarifPhysicalLocation(std::string& out, const DiagnosticSpan& span,
                                 const SourceLookup& src) {
  out.push_back('{');
  bool phys_first = true;

  AppendJsonKey(out, "artifactLocation", phys_first);
  out.push_back('{');
  bool art_first = true;
  const std::string_view path = ResolvePath(span, src);
  const std::string_view uri = path.empty() ? std::string_view("<unknown>") : path;
  AppendJsonStrField(out, "uri", uri, art_first);
  out.push_back('}');

  AppendJsonKey(out, "region", phys_first);
  out.push_back('{');
  bool reg_first = true;
  const uint32_t start_line = span.line > 0 ? span.line : 1u;
  const uint32_t start_col = span.column > 0 ? span.column : 1u;
  const uint32_t span_len = span.length > 0 ? span.length : 1u;
  AppendJsonUintField(out, "startLine", start_line, reg_first);
  AppendJsonUintField(out, "startColumn", start_col, reg_first);
  AppendJsonUintField(out, "endLine", span.end_line > 0 ? span.end_line : start_line, reg_first);
  AppendJsonUintField(out, "endColumn",
                      span.end_column > 0 ? span.end_column : (start_col + span_len), reg_first);

  const std::string_view snippet_text = ResolveLine(span, src);
  if (!snippet_text.empty()) {
    AppendJsonKey(out, "snippet", reg_first);
    out.push_back('{');
    bool snip_first = true;
    AppendJsonStrField(out, "text", snippet_text, snip_first);
    out.push_back('}');
  }
  out.push_back('}');

  out.push_back('}');
}

}  // namespace

std::string RenderJson(const DiagnosticBag& bag, const SourceLookup& src,
                       std::string_view schema_name) {
  std::string out;
  out.reserve(256 + bag.Size() * 192);
  out.push_back('{');
  bool root_first = true;

  AppendJsonStrField(out, "schema", schema_name, root_first);
  AppendJsonUintField(out, "error_count", bag.ErrorCount(), root_first);
  AppendJsonUintField(out, "warning_count", bag.WarningCount(), root_first);
  AppendJsonUintField(out, "suppressed_count", bag.SuppressedCount(), root_first);
  AppendJsonUintField(out, "waived_count", bag.WaivedCount(), root_first);
  AppendJsonBoolField(out, "truncated", bag.Truncated(), root_first);

  AppendJsonKey(out, "diagnostics", root_first);
  out.push_back('[');
  bool arr_first = true;
  for (const Diagnostic& d : bag.Diagnostics()) {
    if (!arr_first) {
      out.push_back(',');
    }
    arr_first = false;
    out.push_back('{');
    bool item_first = true;
    AppendJsonStrField(out, "severity", DiagnosticSeverityName(d.severity), item_first);
    AppendJsonStrField(out, "code", DiagnosticCodeId(d.code), item_first);
    AppendJsonStrField(out, "slug", DiagnosticCodeSlug(d.code), item_first);
    AppendJsonStrField(out, "waivability",
                       DiagnosticWaivabilityName(DiagnosticCodeWaivability(d.code)), item_first);
    if (const std::string_view clause = DiagnosticClause(d.code); !clause.empty()) {
      AppendJsonStrField(out, "clause", clause, item_first);
    }
    if (const std::string_view group = DiagnosticGroup(d.code); !group.empty()) {
      AppendJsonStrField(out, "group", group, item_first);
    }
    AppendJsonStrField(out, "message", d.message, item_first);
    if (d.promoted_from_warning) {
      AppendJsonBoolField(out, "promoted_from_warning", true, item_first);
    }
    if (d.demoted_from_error) {
      AppendJsonBoolField(out, "demoted_from_error", true, item_first);
    }

    AppendSpanJsonField(out, "location", d.span, src, item_first);

    const std::string_view snippet = ResolveLine(d.span, src);
    if (!snippet.empty()) {
      AppendJsonStrField(out, "snippet", snippet, item_first);
    }

    if (!d.suggestions.empty()) {
      AppendJsonKey(out, "suggestions", item_first);
      out.push_back('[');
      for (size_t i = 0; i < d.suggestions.size(); ++i) {
        if (i > 0) {
          out.push_back(',');
        }
        AppendJsonString(out, d.suggestions[i]);
      }
      out.push_back(']');
    }

    if (!d.notes.empty()) {
      AppendJsonKey(out, "notes", item_first);
      out.push_back('[');
      for (size_t i = 0; i < d.notes.size(); ++i) {
        if (i > 0) {
          out.push_back(',');
        }
        out.push_back('{');
        bool n_first = true;
        AppendJsonStrField(out, "message", d.notes[i].message, n_first);
        AppendSpanJsonField(out, "location", d.notes[i].span, src, n_first);
        out.push_back('}');
      }
      out.push_back(']');
    }

    out.push_back('}');
  }
  out.push_back(']');
  out.push_back('}');
  return out;
}

std::string RenderSarif(const DiagnosticBag& bag, const SourceLookup& src,
                        std::string_view tool_version, std::string_view tool_name,
                        std::string_view info_uri) {
  std::string out;
  out.reserve(512 + bag.Size() * 256);
  out.push_back('{');
  bool root_first = true;

  AppendJsonStrField(out, "$schema", "https://json.schemastore.org/sarif-2.1.0.json", root_first);
  AppendJsonStrField(out, "version", "2.1.0", root_first);

  AppendJsonKey(out, "runs", root_first);
  out.append("[{");
  bool run_first = true;

  // tool.driver
  AppendJsonKey(out, "tool", run_first);
  out.append("{\"driver\":{");
  bool drv_first = true;
  AppendJsonStrField(out, "name", tool_name, drv_first);
  AppendJsonStrField(out, "version", tool_version, drv_first);
  AppendJsonStrField(out, "informationUri", info_uri, drv_first);

  AppendJsonKey(out, "rules", drv_first);
  out.push_back('[');
  std::unordered_set<uint16_t> seen_rules;
  bool rules_first = true;
  for (const Diagnostic& d : bag.Diagnostics()) {
    const auto key = static_cast<uint16_t>(d.code);
    if (!seen_rules.insert(key).second) {
      continue;
    }
    if (!rules_first) {
      out.push_back(',');
    }
    rules_first = false;
    out.push_back('{');
    bool r_first = true;
    const std::string_view cid = DiagnosticCodeId(d.code);
    const std::string_view slug = DiagnosticCodeSlug(d.code);
    AppendJsonStrField(out, "id", cid, r_first);
    AppendJsonStrField(out, "name", slug, r_first);
    AppendJsonKey(out, "shortDescription", r_first);
    out.push_back('{');
    bool desc_first = true;
    AppendJsonStrField(out, "text", slug, desc_first);
    out.push_back('}');

    AppendJsonKey(out, "properties", r_first);
    out.push_back('{');
    bool prop_first = true;
    AppendJsonStrField(out, "waivability",
                       DiagnosticWaivabilityName(DiagnosticCodeWaivability(d.code)), prop_first);
    if (const std::string_view clause = DiagnosticClause(d.code); !clause.empty()) {
      AppendJsonStrField(out, "clause", clause, prop_first);
    }
    if (const std::string_view group = DiagnosticGroup(d.code); !group.empty()) {
      AppendJsonStrField(out, "group", group, prop_first);
    }
    out.push_back('}');
    out.push_back('}');
  }
  out.append("]}}");

  // results
  AppendJsonKey(out, "results", run_first);
  out.push_back('[');
  bool res_first = true;
  for (const Diagnostic& d : bag.Diagnostics()) {
    if (!res_first) {
      out.push_back(',');
    }
    res_first = false;
    out.push_back('{');
    bool item_first = true;
    AppendJsonStrField(out, "ruleId", DiagnosticCodeId(d.code), item_first);
    AppendJsonStrField(out, "level", DiagnosticSeverityName(d.severity), item_first);

    std::string full_msg = d.message;
    if (!d.suggestions.empty()) {
      full_msg.append(" (did you mean: ");
      for (size_t i = 0; i < d.suggestions.size(); ++i) {
        if (i > 0) {
          full_msg.append(", ");
        }
        full_msg.append(d.suggestions[i]);
      }
      full_msg.append("?)");
    }
    AppendJsonKey(out, "message", item_first);
    out.push_back('{');
    bool msg_first = true;
    AppendJsonStrField(out, "text", full_msg, msg_first);
    out.push_back('}');

    if (d.span.IsKnown()) {
      AppendJsonKey(out, "locations", item_first);
      out.append("[{\"physicalLocation\":");
      AppendSarifPhysicalLocation(out, d.span, src);
      out.append("}]");
    }

    if (!d.notes.empty()) {
      AppendJsonKey(out, "relatedLocations", item_first);
      out.push_back('[');
      uint32_t rel_id = 1;
      for (size_t i = 0; i < d.notes.size(); ++i) {
        if (i > 0) {
          out.push_back(',');
        }
        out.push_back('{');
        bool rel_first = true;
        AppendJsonUintField(out, "id", rel_id++, rel_first);
        AppendJsonKey(out, "message", rel_first);
        out.push_back('{');
        bool rmsg_first = true;
        AppendJsonStrField(out, "text", d.notes[i].message, rmsg_first);
        out.push_back('}');
        if (d.notes[i].span.IsKnown()) {
          AppendJsonKey(out, "physicalLocation", rel_first);
          AppendSarifPhysicalLocation(out, d.notes[i].span, src);
        }
        out.push_back('}');
      }
      out.push_back(']');
    }

    out.push_back('}');
  }
  out.append("]}]}");
  return out;
}

namespace {

[[nodiscard]] std::string_view DefaultSeverityNameForCode(DiagnosticCode code) noexcept {
  switch (DiagnosticCodeWaivability(code)) {
    case DiagnosticWaivability::kHardError:
    case DiagnosticWaivability::kRelaxableError:
      return "error";
    case DiagnosticWaivability::kStrictIeeeWarning:
    case DiagnosticWaivability::kWarning:
      return "warning";
    case DiagnosticWaivability::kNote:
      return "note";
  }
  return "error";
}

void AppendPadded(std::string& out, std::string_view text, size_t width) {
  out.append(text);
  if (text.size() < width) {
    out.append(width - text.size(), ' ');
  }
  out.push_back(' ');
}

}  // namespace

std::string FormatDiagnosticCatalogHuman() {
  std::string out;
  const auto codes = AllDiagnosticCodes();
  out.reserve(codes.size() * 96u + 128u);

  AppendPadded(out, "CODE", 6u);
  AppendPadded(out, "SEVERITY", 8u);
  AppendPadded(out, "WAIVABILITY", 20u);
  AppendPadded(out, "GROUP", 13u);
  AppendPadded(out, "SLUG", 30u);
  out.append("CLAUSE\n");

  for (DiagnosticCode code : codes) {
    const std::string_view id = DiagnosticCodeId(code);
    const std::string_view sev = DefaultSeverityNameForCode(code);
    const std::string_view waiv = DiagnosticWaivabilityName(DiagnosticCodeWaivability(code));
    const std::string_view grp = DiagnosticGroup(code);
    const std::string_view slug = DiagnosticCodeSlug(code);
    const std::string_view clause = DiagnosticClause(code);

    AppendPadded(out, id, 6u);
    AppendPadded(out, sev, 8u);
    AppendPadded(out, waiv, 20u);
    AppendPadded(out, grp.empty() ? "-" : grp, 13u);
    AppendPadded(out, slug, 30u);
    out.append(clause.empty() ? "-" : clause);
    out.push_back('\n');
  }
  return out;
}

std::string FormatDiagnosticCatalogJson() {
  const auto codes = AllDiagnosticCodes();
  std::string out;
  out.reserve(codes.size() * 160u + 128u);
  out.push_back('{');
  bool root_first = true;
  AppendJsonStrField(out, "schema", "sv.diagnostic_catalog/1", root_first);
  AppendJsonUintField(out, "count", codes.size(), root_first);
  AppendJsonKey(out, "diagnostics", root_first);
  out.push_back('[');
  bool arr_first = true;
  for (DiagnosticCode code : codes) {
    if (!arr_first) {
      out.push_back(',');
    }
    arr_first = false;
    out.push_back('{');
    bool item_first = true;
    AppendJsonStrField(out, "code", DiagnosticCodeId(code), item_first);
    AppendJsonStrField(out, "slug", DiagnosticCodeSlug(code), item_first);
    AppendJsonStrField(out, "default_severity", DefaultSeverityNameForCode(code), item_first);
    AppendJsonStrField(out, "waivability",
                       DiagnosticWaivabilityName(DiagnosticCodeWaivability(code)), item_first);
    AppendJsonStrField(out, "group", DiagnosticGroup(code), item_first);
    AppendJsonStrField(out, "clause", DiagnosticClause(code), item_first);
    out.push_back('}');
  }
  out.append("]}");
  return out;
}

}  // namespace sv
