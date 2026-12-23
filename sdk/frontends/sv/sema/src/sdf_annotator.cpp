/// @file
/// @brief IEEE 1497-2001 SDF delay/timing-check parser and elaborated-design annotator.
///
/// Invariant: validates hierarchical target paths, cell types, ports, and non-negative timing
/// limits.

// =============================================================================
// sv/sema/sdf_annotator.cpp — IEEE 1497-2001 SDF Parser & Hierarchy Matcher
// =============================================================================

#include "sv/sema/sdf_annotator.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "sv/base/format.hpp"

namespace sv::sema {

namespace {

struct SdfNode {
  bool is_list = false;
  bool is_quoted = false;
  std::string atom;
  std::vector<SdfNode> children;
  uint32_t line = 1;
};

std::string ToUpper(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return out;
}

class SdfParser {
 public:
  explicit SdfParser(std::string_view text) : text_(text) {}

  Result<SdfNode> ParseRoot() {
    SkipWsAndComments();
    if (pos_ >= text_.size() || text_[pos_] != '(') {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile, "expected '(' at start of SDF DELAYFILE"));
    }
    return ParseList();
  }

 private:
  void SkipWsAndComments() {
    while (pos_ < text_.size()) {
      const char c = text_[pos_];
      if (c == '\n') {
        ++line_;
        ++pos_;
      } else if (std::isspace(static_cast<unsigned char>(c)) != 0) {
        ++pos_;
      } else if (c == '/' && pos_ + 1 < text_.size() && text_[pos_ + 1] == '/') {
        pos_ += 2;
        while (pos_ < text_.size() && text_[pos_] != '\n') {
          ++pos_;
        }
      } else if (c == '/' && pos_ + 1 < text_.size() && text_[pos_ + 1] == '*') {
        pos_ += 2;
        while (pos_ + 1 < text_.size() && (text_[pos_] != '*' || text_[pos_ + 1] != '/')) {
          if (text_[pos_] == '\n') {
            ++line_;
          }
          ++pos_;
        }
        pos_ = (pos_ + 1 < text_.size()) ? (pos_ + 2) : text_.size();
      } else {
        break;
      }
    }
  }

  Result<SdfNode> ParseList() {
    SdfNode node;
    node.is_list = true;
    node.line = line_;
    ++pos_;  // '('
    while (true) {
      SkipWsAndComments();
      if (pos_ >= text_.size()) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile, "unterminated '(' in SDF expression"));
      }
      if (text_[pos_] == ')') {
        ++pos_;
        return node;
      }
      if (text_[pos_] == '(') {
        SV_ASSIGN_OR_RETURN(SdfNode child, ParseList());
        node.children.push_back(std::move(child));
      } else if (text_[pos_] == '"') {
        SV_ASSIGN_OR_RETURN(SdfNode str_node, ParseQuoted());
        node.children.push_back(std::move(str_node));
      } else {
        node.children.push_back(ParseAtom());
      }
    }
  }

  Result<SdfNode> ParseQuoted() {
    SdfNode node;
    node.is_quoted = true;
    node.line = line_;
    ++pos_;  // '"'
    while (pos_ < text_.size() && text_[pos_] != '"') {
      if (text_[pos_] == '\\' && pos_ + 1 < text_.size()) {
        ++pos_;
      }
      if (text_[pos_] == '\n') {
        ++line_;
      }
      node.atom.push_back(text_[pos_++]);
    }
    if (pos_ >= text_.size()) {
      return std::unexpected(Error::Make(ErrorCode::kCompile, "unterminated SDF string literal"));
    }
    ++pos_;  // '"'
    return node;
  }

  SdfNode ParseAtom() {
    SdfNode node;
    node.line = line_;
    while (pos_ < text_.size()) {
      const char c = text_[pos_];
      if (c == '\\' && pos_ + 1 < text_.size()) {
        // Keep backslash escape intact so `NormalizeSdfInstancePath` can distinguish escaped chars.
        node.atom.push_back(c);
        node.atom.push_back(text_[pos_ + 1]);
        pos_ += 2;
        continue;
      }
      if (std::isspace(static_cast<unsigned char>(c)) != 0 || c == '(' || c == ')' || c == '"') {
        break;
      }
      node.atom.push_back(c);
      ++pos_;
    }
    return node;
  }

  std::string_view text_;
  size_t pos_ = 0;
  uint32_t line_ = 1;
};

/// Parses an SDF rvalue `(min:typ:max)` or scalar number into a representative `double` (using
/// typ if present, else min, else max).
std::optional<double> ParseSdfValueNode(const SdfNode& node) {
  auto parse_triple = [](std::string_view s) -> std::optional<double> {
    std::vector<std::string_view> parts;
    size_t start = 0;
    while (start <= s.size()) {
      const size_t colon = s.find(':', start);
      if (colon == std::string_view::npos) {
        parts.push_back(s.substr(start));
        break;
      }
      parts.push_back(s.substr(start, colon - start));
      start = colon + 1;
    }
    auto to_double = [](std::string_view tok) -> std::optional<double> {
      if (tok.empty()) {
        return std::nullopt;
      }
      std::string tmp(tok);
      char* end = nullptr;
      const double v = std::strtod(tmp.c_str(), &end);
      if (end == tmp.c_str() || *end != '\0' || !std::isfinite(v)) {
        return std::nullopt;
      }
      return v;
    };
    if (parts.size() == 3) {
      if (auto typ = to_double(parts[1]); typ.has_value())
        return typ;
      if (auto mn = to_double(parts[0]); mn.has_value())
        return mn;
      return to_double(parts[2]);
    }
    if (!parts.empty()) {
      return to_double(parts[0]);
    }
    return std::nullopt;
  };

  if (!node.is_list) {
    return parse_triple(node.atom);
  }
  if (node.children.size() == 1) {
    return ParseSdfValueNode(node.children[0]);
  }
  return std::nullopt;
}

/// Extracts a bare port name from an SDF port specification such as `D`, `d[0]`, `(posedge CLK)`,
/// or `(COND en (posedge CLK))`.
std::string ExtractSdfPortName(const SdfNode& node) {
  if (!node.is_list) {
    return node.atom;
  }
  if (node.children.empty()) {
    return {};
  }
  const std::string head = ToUpper(node.children[0].atom);
  if ((head == "POSEDGE" || head == "NEGEDGE") && node.children.size() >= 2) {
    return ExtractSdfPortName(node.children[1]);
  }
  if (head == "COND" && node.children.size() >= 3) {
    return ExtractSdfPortName(node.children.back());
  }
  return ExtractSdfPortName(node.children.back());
}

std::string StripPortSelectAndEscape(std::string_view raw) {
  std::string unescaped;
  unescaped.reserve(raw.size());
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '\\' && i + 1 < raw.size()) {
      unescaped.push_back(raw[++i]);
    } else if (raw[i] != '\\') {
      unescaped.push_back(raw[i]);
    }
  }
  const size_t br = unescaped.find('[');
  if (br != std::string::npos) {
    unescaped.resize(br);
  }
  return unescaped;
}

std::string StripLeadingEscape(std::string_view seg) {
  if (!seg.empty() && seg.front() == '\\') {
    seg.remove_prefix(1);
  }
  while (!seg.empty() && seg.back() == ' ') {
    seg.remove_suffix(1);
  }
  std::string out;
  out.reserve(seg.size());
  for (size_t i = 0; i < seg.size(); ++i) {
    if (seg[i] == '\\' && i + 1 < seg.size()) {
      out.push_back(seg[++i]);
    } else {
      out.push_back(seg[i]);
    }
  }
  return out;
}

void CollectAllInstances(const ElaboratedInstance& inst,
                         std::vector<const ElaboratedInstance*>& out) {
  out.push_back(&inst);
  for (const ElaboratedInstance& ch : inst.children) {
    CollectAllInstances(ch, out);
  }
}

std::vector<std::string> SplitCanonicalDotPath(std::string_view full_path) {
  std::vector<std::string> segs;
  size_t start = 0;
  while (start <= full_path.size()) {
    const size_t dot = full_path.find('.', start);
    const std::string_view part = (dot == std::string_view::npos)
                                      ? full_path.substr(start)
                                      : full_path.substr(start, dot - start);
    if (!part.empty()) {
      segs.push_back(StripLeadingEscape(part));
    }
    if (dot == std::string_view::npos) {
      break;
    }
    start = dot + 1;
  }
  return segs;
}

const ElaboratedInstance* ResolveInstanceSegments(const ElaboratedInstance& root,
                                                  const std::vector<std::string>& segs,
                                                  size_t offset) {
  const ElaboratedInstance* cur = &root;
  for (size_t i = offset; i < segs.size(); ++i) {
    const ElaboratedInstance* next = nullptr;
    for (const ElaboratedInstance& ch : cur->children) {
      if (StripLeadingEscape(ch.inst_name) == segs[i]) {
        next = &ch;
        break;
      }
    }
    if (next == nullptr) {
      return nullptr;
    }
    cur = next;
  }
  return cur;
}

const ElaboratedInstance* ResolveSdfInstance(const ElaboratedDesign& design,
                                             const std::vector<std::string>& scope_segs,
                                             const std::vector<std::string>& sdf_segs) {
  std::vector<std::string> combined = scope_segs;
  combined.insert(combined.end(), sdf_segs.begin(), sdf_segs.end());

  for (const ElaboratedInstance& root : design.roots) {
    const std::string root_name = StripLeadingEscape(root.inst_name);
    if (combined.empty()) {
      return &root;
    }
    // Case 1: path begins with the root instance name (`top.u_sub.u_ff`).
    if (combined[0] == root_name) {
      if (const auto* found = ResolveInstanceSegments(root, combined, 1); found != nullptr) {
        return found;
      }
    }
    // Case 2: path is relative to the top root (`u_sub.u_ff`).
    if (const auto* found = ResolveInstanceSegments(root, combined, 0); found != nullptr) {
      return found;
    }
  }
  return nullptr;
}

bool TimingCheckKindMatchesSdf(TimingCheckKind kind, std::string_view sdf_type) noexcept {
  switch (kind) {
    case TimingCheckKind::kSetup:
      return sdf_type == "SETUP";
    case TimingCheckKind::kHold:
      return sdf_type == "HOLD";
    case TimingCheckKind::kSetuphold:
      return sdf_type == "SETUPHOLD";
    case TimingCheckKind::kRecovery:
      return sdf_type == "RECOVERY";
    case TimingCheckKind::kRemoval:
      return sdf_type == "REMOVAL";
    case TimingCheckKind::kRecrem:
      return sdf_type == "RECREM";
    case TimingCheckKind::kWidth:
      return sdf_type == "WIDTH";
    case TimingCheckKind::kPeriod:
      return sdf_type == "PERIOD";
    case TimingCheckKind::kSkew:
      return sdf_type == "SKEW";
    case TimingCheckKind::kTimeskew:
      return sdf_type == "TIMESKEW";
    case TimingCheckKind::kFullskew:
      return sdf_type == "FULLSKEW";
    case TimingCheckKind::kNochange:
      return sdf_type == "NOCHANGE";
  }
  return false;
}

}  // namespace

std::vector<std::string> NormalizeSdfInstancePath(std::string_view raw_path, char divider) {
  std::vector<std::string> segments;
  std::string cur;
  bool in_sv_escape = false;
  for (size_t i = 0; i < raw_path.size(); ++i) {
    const char c = raw_path[i];
    if (in_sv_escape) {
      if (c == divider || c == '/' || c == '.') {
        if (!cur.empty()) {
          segments.push_back(std::move(cur));
          cur.clear();
        }
        in_sv_escape = false;
      } else {
        cur.push_back(c);
      }
      continue;
    }
    if (c == '\\' && i + 1 < raw_path.size()) {
      const char nxt = raw_path[i + 1];
      if (nxt == '[' || nxt == ']' || nxt == '.' || nxt == '/' || nxt == '\\') {
        cur.push_back(nxt);
        ++i;
      } else {
        // SystemVerilog escaped identifier prefix (`\u_bus[0]`).
        in_sv_escape = true;
      }
      continue;
    }
    if (c == divider || c == '/' || c == '.') {
      if (!cur.empty()) {
        segments.push_back(std::move(cur));
        cur.clear();
      }
      continue;
    }
    cur.push_back(c);
  }
  if (!cur.empty()) {
    segments.push_back(std::move(cur));
  }
  return segments;
}

Result<SdfFile> ParseSdfText(std::string_view sdf_text) {
  SdfParser parser(sdf_text);
  SV_ASSIGN_OR_RETURN(SdfNode root, parser.ParseRoot());
  if (!root.is_list || root.children.empty() || ToUpper(root.children[0].atom) != "DELAYFILE") {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile, "SDF root list must begin with DELAYFILE"));
  }

  SdfFile file;
  for (size_t i = 1; i < root.children.size(); ++i) {
    const SdfNode& item = root.children[i];
    if (!item.is_list || item.children.empty()) {
      continue;
    }
    const std::string tag = ToUpper(item.children[0].atom);
    if (tag == "DIVIDER" && item.children.size() >= 2 && !item.children[1].atom.empty()) {
      file.divider = item.children[1].atom[0];
    } else if (tag == "CELL") {
      SdfCellEntry cell;
      cell.line = item.line;
      std::unordered_set<std::string> seen_ports;
      auto add_port = [&](const std::string& p) {
        const std::string clean = StripPortSelectAndEscape(p);
        if (!clean.empty() && seen_ports.insert(clean).second) {
          cell.ports.push_back(clean);
        }
      };

      for (size_t j = 1; j < item.children.size(); ++j) {
        const SdfNode& sub = item.children[j];
        if (!sub.is_list || sub.children.empty()) {
          continue;
        }
        const std::string sub_tag = ToUpper(sub.children[0].atom);
        if (sub_tag == "CELLTYPE" && sub.children.size() >= 2) {
          cell.celltype = sub.children[1].atom;
        } else if (sub_tag == "INSTANCE") {
          if (sub.children.size() >= 2) {
            cell.instance_path = sub.children[1].atom;
          }
        } else if (sub_tag == "DELAY") {
          for (size_t k = 1; k < sub.children.size(); ++k) {
            const SdfNode& dblk = sub.children[k];
            if (!dblk.is_list || dblk.children.empty()) {
              continue;
            }
            for (size_t m = 1; m < dblk.children.size(); ++m) {
              const SdfNode& entry = dblk.children[m];
              if (!entry.is_list || entry.children.empty()) {
                continue;
              }
              const std::string etag = ToUpper(entry.children[0].atom);
              if (etag == "IOPATH" && entry.children.size() >= 3) {
                add_port(ExtractSdfPortName(entry.children[1]));
                add_port(ExtractSdfPortName(entry.children[2]));
              } else if (etag == "PORT" && entry.children.size() >= 2) {
                add_port(ExtractSdfPortName(entry.children[1]));
              }
            }
          }
        } else if (sub_tag == "TIMINGCHECK") {
          for (size_t k = 1; k < sub.children.size(); ++k) {
            const SdfNode& tc = sub.children[k];
            if (!tc.is_list || tc.children.empty()) {
              continue;
            }
            const std::string ttag = ToUpper(tc.children[0].atom);
            SdfTimingCheckEntry entry;
            entry.check_type = ttag;
            entry.line = tc.line;
            if ((ttag == "SETUPHOLD" || ttag == "RECREM") && tc.children.size() >= 5) {
              entry.data_port = StripPortSelectAndEscape(ExtractSdfPortName(tc.children[1]));
              entry.ref_port = StripPortSelectAndEscape(ExtractSdfPortName(tc.children[2]));
              entry.limit1 = ParseSdfValueNode(tc.children[3]);
              entry.limit2 = ParseSdfValueNode(tc.children[4]);
              add_port(entry.data_port);
              add_port(entry.ref_port);
              cell.timing_checks.push_back(std::move(entry));
            } else if ((ttag == "SETUP" || ttag == "HOLD" || ttag == "RECOVERY" ||
                        ttag == "REMOVAL" || ttag == "SKEW") &&
                       tc.children.size() >= 4) {
              entry.data_port = StripPortSelectAndEscape(ExtractSdfPortName(tc.children[1]));
              entry.ref_port = StripPortSelectAndEscape(ExtractSdfPortName(tc.children[2]));
              entry.limit1 = ParseSdfValueNode(tc.children[3]);
              add_port(entry.data_port);
              add_port(entry.ref_port);
              cell.timing_checks.push_back(std::move(entry));
            } else if ((ttag == "WIDTH" || ttag == "PERIOD") && tc.children.size() >= 3) {
              entry.ref_port = StripPortSelectAndEscape(ExtractSdfPortName(tc.children[1]));
              entry.limit1 = ParseSdfValueNode(tc.children[2]);
              add_port(entry.ref_port);
              cell.timing_checks.push_back(std::move(entry));
            }
          }
        }
      }
      file.cells.push_back(std::move(cell));
    }
  }
  return file;
}

SdfMatchResult MatchSdfToDesign(const SdfFile& sdf, const ElaboratedDesign& design,
                                std::string_view scope_prefix, DiagnosticBag* diag_bag) {
  SdfMatchResult result;
  const std::vector<std::string> scope_segs = SplitCanonicalDotPath(scope_prefix);

  std::vector<const ElaboratedInstance*> all_instances;
  for (const ElaboratedInstance& root : design.roots) {
    CollectAllInstances(root, all_instances);
  }

  auto emit_diag = [&](SdfDiagKind kind, const SdfCellEntry& cell, std::string detail,
                       uint32_t line) {
    if (diag_bag != nullptr) {
      DiagnosticSpan span{};
      span.line = line;
      span.column = 1;
      diag_bag->EmitError(DiagnosticCode::kElabGeneral, detail, std::move(span));
    }
    result.diagnostics.push_back(SdfAnnotationDiag{
        .kind = kind,
        .sdf_instance = cell.instance_path,
        .celltype = cell.celltype,
        .detail = std::move(detail),
        .sdf_line = line,
    });
  };

  for (const SdfCellEntry& cell : sdf.cells) {
    std::vector<const ElaboratedInstance*> targets;
    if (cell.instance_path == "*") {
      for (const ElaboratedInstance* inst : all_instances) {
        if (inst->module_name == cell.celltype) {
          targets.push_back(inst);
        }
      }
      if (targets.empty()) {
        emit_diag(
            SdfDiagKind::kUnannotatedCell, cell,
            sv::Format("SDF wildcard cell '{}' matched no elaborated instances", cell.celltype),
            cell.line);
        continue;
      }
    } else {
      const std::vector<std::string> sdf_segs =
          NormalizeSdfInstancePath(cell.instance_path, sdf.divider);
      const ElaboratedInstance* inst = ResolveSdfInstance(design, scope_segs, sdf_segs);
      if (inst == nullptr) {
        emit_diag(SdfDiagKind::kUnannotatedCell, cell,
                  sv::Format("SDF instance '{}' (CELLTYPE '{}') did not match any elaborated "
                             "instance in design",
                             cell.instance_path, cell.celltype),
                  cell.line);
        continue;
      }
      targets.push_back(inst);
    }

    for (const ElaboratedInstance* inst : targets) {
      if (!cell.celltype.empty() && inst->module_name != cell.celltype) {
        emit_diag(SdfDiagKind::kCellTypeMismatch, cell,
                  sv::Format("SDF CELLTYPE '{}' does not match elaborated module '{}' at '{}'",
                             cell.celltype, inst->module_name, inst->full_path),
                  cell.line);
        continue;
      }
      result.matched_cells.emplace_back(&cell, inst);

      // Validate all ports referenced by SDF IOPATH / TIMINGCHECK exist on the instance.
      std::unordered_set<std::string> inst_ports;
      for (const ElaboratedSignal& p : inst->Ports()) {
        inst_ports.insert(StripLeadingEscape(p.name));
      }
      for (const std::string& pname : cell.ports) {
        if (!inst_ports.contains(pname)) {
          emit_diag(SdfDiagKind::kMissingPort, cell,
                    sv::Format("SDF references missing port '{}' on instance '{}' (module '{}')",
                               pname, inst->full_path, inst->module_name),
                    cell.line);
        }
      }

      // Validate negative timing-check limits against IEEE 1800-2023 §31.9 requirements.
      for (const SdfTimingCheckEntry& tc : cell.timing_checks) {
        const bool has_neg = (tc.limit1.has_value() && *tc.limit1 < 0.0) ||
                             (tc.limit2.has_value() && *tc.limit2 < 0.0);
        if (!has_neg) {
          continue;
        }
        const bool supports_neg = (tc.check_type == "SETUPHOLD" || tc.check_type == "RECREM");
        if (!supports_neg) {
          emit_diag(SdfDiagKind::kNegativeLimitConflict, cell,
                    sv::Format("SDF negative timing limit on {} at '{}' is illegal (requires "
                               "SETUPHOLD or RECREM)",
                               tc.check_type, inst->full_path),
                    tc.line);
          continue;
        }
        if (tc.limit1.has_value() && tc.limit2.has_value() && (*tc.limit1 + *tc.limit2) <= 0.0) {
          emit_diag(SdfDiagKind::kNegativeLimitConflict, cell,
                    sv::Format("SDF negative timing window conflict on {} at '{}': limit1 ({}) + "
                               "limit2 ({}) <= 0 (IEEE 1800-2023 §31.9)",
                               tc.check_type, inst->full_path, *tc.limit1, *tc.limit2),
                    tc.line);
          continue;
        }
        const bool has_matching_delayed = std::any_of(
            inst->TimingChecks().begin(), inst->TimingChecks().end(),
            [&](const ElaboratedTimingCheck& etc) {
              return TimingCheckKindMatchesSdf(etc.kind, tc.check_type) && etc.has_delayed_signals;
            });
        if (!has_matching_delayed) {
          emit_diag(SdfDiagKind::kNegativeLimitConflict, cell,
                    sv::Format("SDF negative limit on {} at '{}' conflicts with module '{}' "
                               "specify block: missing IEEE 1800-2023 §31.9 delayed_reference / "
                               "delayed_data signals",
                               tc.check_type, inst->full_path, inst->module_name),
                    tc.line);
        }
      }
    }
  }

  return result;
}

}  // namespace sv::sema
