#include "sv/lint/linter.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/format.hpp"
#include "sv/base/logic4.hpp"
#include "sv/syntax/lexer.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"

namespace sv::lint {

namespace {

using namespace sv::syntax;

std::string EscapeJson(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  out.push_back('"');
  for (char c : s) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(c);
    } else if (c == '\n') {
      out.append("\\n");
    } else if (c == '\t') {
      out.append("\\t");
    } else {
      out.push_back(c);
    }
  }
  out.push_back('"');
  return out;
}

std::string_view Trim(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1);
  }
  return s;
}

struct WaiverEntry {
  uint32_t start_line = 0;
  uint32_t end_line = 0;
  std::vector<std::string> selectors;
  bool used = false;
};

std::vector<std::string> ParseSelectors(std::string_view rest) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < rest.size()) {
    while (i < rest.size() &&
           (std::isspace(static_cast<unsigned char>(rest[i])) != 0 || rest[i] == ',')) {
      ++i;
    }
    const size_t start = i;
    while (i < rest.size() && std::isspace(static_cast<unsigned char>(rest[i])) == 0 &&
           rest[i] != ',' && rest[i] != ';') {
      ++i;
    }
    if (i > start) {
      out.emplace_back(rest.substr(start, i - start));
    }
    if (i < rest.size() && rest[i] == ';') {
      break;
    }
  }
  if (out.empty()) {
    out.emplace_back("*");
  }
  return out;
}

// Parses inline (`svlang-lint:waive`, `verissimo_lint: waive_line`) and scoped block
// (`svlang-lint:off`/`on`, `verissimo_lint: waive_start`/`waive_stop`) waivers.
std::vector<WaiverEntry> ParseWaivers(std::string_view content) {
  std::vector<WaiverEntry> waivers;
  std::vector<WaiverEntry> open_blocks;

  uint32_t line_no = 1;
  size_t pos = 0;
  while (pos < content.size()) {
    const size_t nl = content.find('\n', pos);
    const std::string_view raw =
        (nl == std::string_view::npos) ? content.substr(pos) : content.substr(pos, nl - pos);
    pos = (nl == std::string_view::npos) ? content.size() : nl + 1;

    if (const size_t cpos = raw.find("//"); cpos != std::string_view::npos) {
      const std::string_view comment = Trim(raw.substr(cpos + 2));
      const bool line_has_code = !Trim(raw.substr(0, cpos)).empty();
      if (comment.starts_with("svlang-lint:waive")) {
        const std::string_view rest = Trim(comment.substr(17));
        const uint32_t target_line = line_has_code ? line_no : (line_no + 1u);
        waivers.push_back(WaiverEntry{
            .start_line = target_line,
            .end_line = target_line,
            .selectors = ParseSelectors(rest),
        });
      } else if (comment.starts_with("svlang-lint:off")) {
        const std::string_view rest = Trim(comment.substr(15));
        open_blocks.push_back(WaiverEntry{
            .start_line = line_no,
            .end_line = UINT32_MAX,
            .selectors = ParseSelectors(rest),
        });
      } else if (comment.starts_with("svlang-lint:on")) {
        if (!open_blocks.empty()) {
          WaiverEntry w = std::move(open_blocks.back());
          open_blocks.pop_back();
          w.end_line = line_no;
          waivers.push_back(std::move(w));
        }
      } else if (comment.starts_with("verissimo_lint:")) {
        const std::string_view rest = Trim(comment.substr(15));
        if (rest.starts_with("waive_line")) {
          const uint32_t target_line = line_has_code ? line_no : (line_no + 1u);
          waivers.push_back(WaiverEntry{
              .start_line = target_line,
              .end_line = target_line,
              .selectors = ParseSelectors(Trim(rest.substr(10))),
          });
        } else if (rest.starts_with("waive_start")) {
          open_blocks.push_back(WaiverEntry{
              .start_line = line_no,
              .end_line = UINT32_MAX,
              .selectors = ParseSelectors(Trim(rest.substr(11))),
          });
        } else if (rest.starts_with("waive_stop") && !open_blocks.empty()) {
          WaiverEntry w = std::move(open_blocks.back());
          open_blocks.pop_back();
          w.end_line = line_no;
          waivers.push_back(std::move(w));
        }
      }
    }
    ++line_no;
  }

  for (WaiverEntry& open : open_blocks) {
    waivers.push_back(std::move(open));
  }
  return waivers;
}

bool IsWaived(std::vector<WaiverEntry>& waivers, uint32_t line, std::string_view rule_id) {
  for (WaiverEntry& w : waivers) {
    if (line >= w.start_line && line <= w.end_line) {
      for (const std::string& sel : w.selectors) {
        if (sel == "*" || RuleSelectorMatches(sel, rule_id)) {
          w.used = true;
          return true;
        }
      }
    }
  }
  return false;
}

void WalkStmtForRules(const Stmt* stmt, ProcessKind proc_kind, bool in_uvm_class,
                      const std::string& filename, const LintOptions& opts,
                      std::vector<LintFinding>& out) {
  if (stmt == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockStmt>) {
          for (const StmtPtr& s : node.stmts) {
            WalkStmtForRules(s.get(), proc_kind, in_uvm_class, filename, opts, out);
          }
        } else if constexpr (std::is_same_v<T, ForkStmt>) {
          for (const StmtPtr& s : node.branches) {
            WalkStmtForRules(s.get(), proc_kind, in_uvm_class, filename, opts, out);
          }
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          WalkStmtForRules(node.then_branch.get(), proc_kind, in_uvm_class, filename, opts, out);
          WalkStmtForRules(node.else_branch.get(), proc_kind, in_uvm_class, filename, opts, out);
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          bool has_default = false;
          for (const CaseItem& ci : node.items) {
            if (ci.is_default) {
              has_default = true;
            }
            WalkStmtForRules(ci.body.get(), proc_kind, in_uvm_class, filename, opts, out);
          }
          if (!has_default && proc_kind == ProcessKind::kAlwaysComb &&
              IsRuleEnabled(opts, "RTL-CAS-001")) {
            out.push_back(LintFinding{
                .rule_id = "RTL-CAS-001",
                .severity = LintSeverity::kWarning,
                .file = filename,
                .line = stmt->loc.line,
                .column = stmt->loc.column,
                .length = 4,
                .message = "case statement inside always_comb is missing a default branch",
            });
          }
        } else if constexpr (std::is_same_v<T, ForStmt>) {
          WalkStmtForRules(node.body.get(), proc_kind, in_uvm_class, filename, opts, out);
        } else if constexpr (std::is_same_v<T, WhileStmt>) {
          WalkStmtForRules(node.body.get(), proc_kind, in_uvm_class, filename, opts, out);
        } else if constexpr (std::is_same_v<T, RepeatStmt>) {
          WalkStmtForRules(node.body.get(), proc_kind, in_uvm_class, filename, opts, out);
        } else if constexpr (std::is_same_v<T, ForeverStmt>) {
          WalkStmtForRules(node.body.get(), proc_kind, in_uvm_class, filename, opts, out);
        } else if constexpr (std::is_same_v<T, EventCtrlStmt>) {
          WalkStmtForRules(node.body.get(), proc_kind, in_uvm_class, filename, opts, out);
        } else if constexpr (std::is_same_v<T, TriggerStmt>) {
          if (proc_kind == ProcessKind::kAlwaysComb && IsRuleEnabled(opts, "RTL-SYN-007")) {
            out.push_back(LintFinding{
                .rule_id = "RTL-SYN-007",
                .severity = LintSeverity::kError,
                .file = filename,
                .line = stmt->loc.line,
                .column = stmt->loc.column,
                .length = 2,
                .message = "event trigger ('->') is illegal inside always_comb",
            });
          }
        } else if constexpr (std::is_same_v<T, WaitStmt>) {
          if (node.cond != nullptr && IsRuleEnabled(opts, "SVL-CON-001")) {
            if (const auto* lit = std::get_if<IntLiteralExpr>(&node.cond->node); lit != nullptr) {
              if (auto lv = Logic4::ParseSvLiteral(lit->raw); lv.has_value() && lv->ToU64() == 0u) {
                out.push_back(LintFinding{
                    .rule_id = "SVL-CON-001",
                    .severity = LintSeverity::kError,
                    .file = filename,
                    .line = stmt->loc.line,
                    .column = stmt->loc.column,
                    .length = 4,
                    .message = "wait(0) has a constant-false condition and will deadlock",
                });
              }
            }
          }
          WalkStmtForRules(node.body.get(), proc_kind, in_uvm_class, filename, opts, out);
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
          const bool is_nb = (node.kind == AssignKind::kNonBlocking);
          if (proc_kind == ProcessKind::kAlwaysFf && !is_nb && IsRuleEnabled(opts, "RTL-BLK-001")) {
            out.push_back(LintFinding{
                .rule_id = "RTL-BLK-001",
                .severity = LintSeverity::kWarning,
                .file = filename,
                .line = stmt->loc.line,
                .column = stmt->loc.column,
                .length = 1,
                .message = "blocking assignment ('=') inside always_ff; prefer nonblocking ('<=')",
            });
          } else if (proc_kind == ProcessKind::kAlwaysComb && is_nb &&
                     IsRuleEnabled(opts, "RTL-BLK-002")) {
            out.push_back(LintFinding{
                .rule_id = "RTL-BLK-002",
                .severity = LintSeverity::kWarning,
                .file = filename,
                .line = stmt->loc.line,
                .column = stmt->loc.column,
                .length = 2,
                .message =
                    "nonblocking assignment ('<=') inside always_comb; prefer blocking ('=')",
            });
          }
          // Check `UVM-FAC-001`: `obj = new(...)` inside UVM class.
          if (in_uvm_class && node.rhs != nullptr && IsRuleEnabled(opts, "UVM-FAC-001")) {
            if (std::holds_alternative<NewExpr>(node.rhs->node)) {
              out.push_back(LintFinding{
                  .rule_id = "UVM-FAC-001",
                  .severity = LintSeverity::kWarning,
                  .file = filename,
                  .line = stmt->loc.line,
                  .column = stmt->loc.column,
                  .length = 3,
                  .message = "direct 'new()' instantiation inside UVM class; use "
                             "type_id::create() for factory overrides",
              });
            }
          }
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
          if (node.expr == nullptr) {
            return;
          }
          if (const auto* call = std::get_if<CallExpr>(&node.expr->node);
              call != nullptr && call->callee != nullptr) {
            // `SVL-CON-002`: `sem.get(0)` zero-key deadlock.
            if (const auto* mem = std::get_if<MemberExpr>(&call->callee->node);
                mem != nullptr && mem->member == "get" && call->args.size() == 1 &&
                IsRuleEnabled(opts, "SVL-CON-002")) {
              if (const auto* lit = std::get_if<IntLiteralExpr>(&call->args[0]->node);
                  lit != nullptr) {
                if (auto lv = Logic4::ParseSvLiteral(lit->raw);
                    lv.has_value() && lv->ToU64() == 0u) {
                  out.push_back(LintFinding{
                      .rule_id = "SVL-CON-002",
                      .severity = LintSeverity::kError,
                      .file = filename,
                      .line = stmt->loc.line,
                      .column = stmt->loc.column,
                      .length = 3,
                      .message = "semaphore.get(0) requests zero keys and may deadlock",
                  });
                }
              }
            }
            // `UVM-BAN-001`: `$display`/`$write` inside UVM component/object.
            if (in_uvm_class && IsRuleEnabled(opts, "UVM-BAN-001")) {
              if (const auto* cid = std::get_if<IdentExpr>(&call->callee->node);
                  cid != nullptr && (cid->name == "$display" || cid->name == "$write")) {
                out.push_back(LintFinding{
                    .rule_id = "UVM-BAN-001",
                    .severity = LintSeverity::kWarning,
                    .file = filename,
                    .line = stmt->loc.line,
                    .column = stmt->loc.column,
                    .length = static_cast<uint32_t>(cid->name.size()),
                    .message =
                        sv::Format("banned '{}' call inside UVM class; use `uvm_info", cid->name),
                });
              }
            }
          }
        }
      },
      stmt->node);
}

void CheckClassDecl(const ClassDecl& cls, const std::string& filename, const LintOptions& opts,
                    std::vector<LintFinding>& out) {
  const bool is_uvm = cls.base_name.starts_with("uvm_");
  for (const SubprogramDecl& sub : cls.methods) {
    for (const StmtPtr& s : sub.body) {
      WalkStmtForRules(s.get(), ProcessKind::kInitial, is_uvm, filename, opts, out);
    }
  }
}

void CheckModuleItems(const std::vector<ModuleItem>& items, const std::string& filename,
                      const LintOptions& opts, std::vector<LintFinding>& out) {
  for (const ModuleItem& item : items) {
    if (const auto* proc = std::get_if<ProcessDecl>(&item.node); proc != nullptr) {
      WalkStmtForRules(proc->body.get(), proc->kind, false, filename, opts, out);
    } else if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
      CheckClassDecl(*cls, filename, opts, out);
    } else if (const auto* sub = std::get_if<SubprogramDecl>(&item.node); sub != nullptr) {
      for (const StmtPtr& s : sub->body) {
        WalkStmtForRules(s.get(), ProcessKind::kInitial, false, filename, opts, out);
      }
    } else if (const auto* ca = std::get_if<ConcurrentAssertDecl>(&item.node); ca != nullptr) {
      if (ca->kind == ConcurrentAssertDecl::Kind::kAssert && ca->prop.disable_iff == nullptr &&
          IsRuleEnabled(opts, "SVA-RST-001")) {
        out.push_back(LintFinding{
            .rule_id = "SVA-RST-001",
            .severity = LintSeverity::kWarning,
            .file = filename,
            .line = ca->loc.line,
            .column = ca->loc.column,
            .length = 6,
            .message = "concurrent assert property has no 'disable iff' reset guard",
        });
      }
    }
  }
}

// Raw-token rules utilizing lossless trivia offsets (`SVL-STY-001`, `SVL-BAN-001`) with safe
// `--fix`.
void CheckRawTokenRules(std::string_view content, const std::string& filename,
                        const LintOptions& opts, std::vector<LintFinding>& out) {
  SourceManager sm;
  const uint32_t fid = sm.AddBuffer(filename, std::string(content));
  auto toks = LexBuffer(sm, fid, 0, 0, nullptr, LexOptions{.capture_trivia = true});
  if (!toks.has_value()) {
    return;
  }

  // `SVL-BAN-001`: legacy `reg` keyword (safe `--fix`: replace with `logic`).
  if (IsRuleEnabled(opts, "SVL-BAN-001")) {
    for (const Token& tok : *toks) {
      if (tok.kind == TokenKind::kKwReg && tok.byte_length == 3u) {
        out.push_back(LintFinding{
            .rule_id = "SVL-BAN-001",
            .severity = LintSeverity::kWarning,
            .file = filename,
            .line = tok.loc.line,
            .column = tok.loc.column,
            .length = 3u,
            .message = "legacy 'reg' data type; prefer SystemVerilog 'logic'",
            .fix =
                LintFix{
                    .title = "Replace 'reg' with 'logic'",
                    .safe = true,
                    .edits = {TextEdit{
                        .byte_offset = tok.byte_offset,
                        .byte_length = tok.byte_length,
                        .replacement = "logic",
                    }},
                },
        });
      }
    }
  }

  // `SVL-STY-001`: trailing semicolon after known UVM macro invocation (`uvm_* (...);).
  if (IsRuleEnabled(opts, "SVL-STY-001")) {
    uint32_t line = 1;
    size_t pos = 0;
    while (pos < content.size()) {
      const size_t nl = content.find('\n', pos);
      const size_t end = (nl == std::string_view::npos) ? content.size() : nl;
      const std::string_view raw_line = content.substr(pos, end - pos);
      // Strip trailing comment.
      const size_t cpos = raw_line.find("//");
      const std::string_view code =
          Trim(cpos == std::string_view::npos ? raw_line : raw_line.substr(0, cpos));
      if (code.starts_with("`uvm_") && code.ends_with(");")) {
        const size_t semi_in_line = raw_line.rfind(';', cpos);
        if (semi_in_line != std::string_view::npos) {
          out.push_back(LintFinding{
              .rule_id = "SVL-STY-001",
              .severity = LintSeverity::kWarning,
              .file = filename,
              .line = line,
              .column = static_cast<uint32_t>(semi_in_line + 1u),
              .length = 1u,
              .message = "redundant trailing semicolon after UVM macro invocation",
              .fix =
                  LintFix{
                      .title = "Remove trailing semicolon after macro call",
                      .safe = true,
                      .edits = {TextEdit{
                          .byte_offset = static_cast<uint32_t>(pos + semi_in_line),
                          .byte_length = 1u,
                          .replacement = "",
                      }},
                  },
          });
        }
      }
      pos = (nl == std::string_view::npos) ? content.size() : nl + 1;
      ++line;
    }
  }
}

}  // namespace

bool RuleSelectorMatches(std::string_view selector, std::string_view rule_id) noexcept {
  if (selector == "*") {
    return true;
  }
  if (!selector.empty() && selector.back() == '*') {
    return rule_id.starts_with(selector.substr(0, selector.size() - 1));
  }
  return selector == rule_id;
}

bool IsRuleEnabled(const LintOptions& options, std::string_view rule_id) noexcept {
  if (!options.select.empty()) {
    bool matched = false;
    for (const std::string& sel : options.select) {
      if (RuleSelectorMatches(sel, rule_id)) {
        matched = true;
        break;
      }
    }
    if (!matched) {
      return false;
    }
  }
  for (const std::string& ign : options.ignore) {
    if (RuleSelectorMatches(ign, rule_id)) {
      return false;
    }
  }
  return true;
}

LintResult LintBuffer(std::string_view filename, std::string_view content,
                      const LintOptions& options) {
  std::vector<LintFinding> raw_findings;
  const std::string fname(filename);

  // 1. Raw-token / lossless-trivia rules (`SVL-BAN-001`, `SVL-STY-001`).
  CheckRawTokenRules(content, fname, options, raw_findings);

  // 2. Preprocess + Parse (collecting compiler diagnostics as `CMP-ERR-001`/`CMP-ERR-002`).
  SourceManager sm;
  for (const auto& inc : options.include_dirs) {
    sm.AddIncludeDir(inc);
  }
  const uint32_t fid = sm.AddBuffer(fname, std::string(content));
  DiagnosticBag diags;
  PreprocessOptions pp_opts;
  pp_opts.diagnostics = &diags;
  Preprocessor pp(sm, pp_opts);
  auto pp_toks = pp.PreprocessFiles({fid});
  if (pp_toks.has_value()) {
    FeatureFlags flags{.enable_crv = true, .enable_coverage = true};
    auto parsed = ParseTokens(*pp_toks, flags, &sm, &diags);
    if (parsed.has_value()) {
      CheckModuleItems(parsed->unit_items, fname, options, raw_findings);
      for (const PackageDecl& pkg : parsed->packages) {
        CheckModuleItems(pkg.items, fname, options, raw_findings);
      }
      for (const ModuleDecl& mod : parsed->modules) {
        CheckModuleItems(mod.items, fname, options, raw_findings);
      }
    }
  }

  for (const Diagnostic& d : diags.Diagnostics()) {
    const bool is_err = (d.severity == DiagnosticSeverity::kError);
    const std::string_view rid = is_err ? "CMP-ERR-001" : "CMP-ERR-002";
    if (IsRuleEnabled(options, rid)) {
      raw_findings.push_back(LintFinding{
          .rule_id = std::string(rid),
          .severity = is_err ? LintSeverity::kError : LintSeverity::kWarning,
          .file = fname,
          .line = d.span.line,
          .column = d.span.column,
          .length = d.span.length == 0 ? 1u : d.span.length,
          .message = d.message,
      });
    }
  }

  // 3. Apply inline & scoped block waivers.
  std::vector<WaiverEntry> waivers =
      options.respect_waivers ? ParseWaivers(content) : std::vector<WaiverEntry>{};

  LintResult res;
  for (LintFinding& f : raw_findings) {
    if (options.respect_waivers && IsWaived(waivers, f.line, f.rule_id)) {
      ++res.waived_count;
      continue;
    }
    if (f.severity == LintSeverity::kError) {
      ++res.error_count;
    } else if (f.severity == LintSeverity::kWarning) {
      ++res.warning_count;
    }
    res.findings.push_back(std::move(f));
  }

  if (options.respect_waivers && options.report_unused_waivers &&
      IsRuleEnabled(options, "SVL-WVR-002")) {
    for (const WaiverEntry& w : waivers) {
      if (!w.used) {
        ++res.warning_count;
        res.findings.push_back(LintFinding{
            .rule_id = "SVL-WVR-002",
            .severity = LintSeverity::kWarning,
            .file = fname,
            .line = w.start_line,
            .column = 1,
            .length = 1,
            .message = "unused lint waiver directive",
        });
      }
    }
  }

  // Deterministic ordering by (line, column, rule_id).
  std::ranges::sort(res.findings, [](const LintFinding& a, const LintFinding& b) {
    if (a.line != b.line) {
      return a.line < b.line;
    }
    if (a.column != b.column) {
      return a.column < b.column;
    }
    return a.rule_id < b.rule_id;
  });

  return res;
}

Result<LintResult> LintFile(const std::filesystem::path& path, const LintOptions& options) {
  std::ifstream ifs(path);
  if (!ifs.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("failed to open '{}'", path.string())));
  }
  std::ostringstream ss;
  ss << ifs.rdbuf();
  LintOptions eff = options;
  eff.include_dirs.push_back(path.parent_path());
  return LintBuffer(path.string(), ss.str(), eff);
}

std::string ApplySafeFixes(std::string_view source, const std::vector<LintFinding>& findings) {
  std::vector<TextEdit> edits;
  for (const LintFinding& f : findings) {
    if (f.fix.has_value() && f.fix->safe) {
      for (const TextEdit& e : f.fix->edits) {
        if (e.byte_offset <= source.size() && e.byte_offset + e.byte_length <= source.size()) {
          edits.push_back(e);
        }
      }
    }
  }
  // Sort ascending, drop overlapping edits, then apply back-to-front.
  std::ranges::sort(
      edits, [](const TextEdit& a, const TextEdit& b) { return a.byte_offset < b.byte_offset; });
  std::vector<TextEdit> clean;
  uint32_t last_end = 0;
  for (const TextEdit& e : edits) {
    if (e.byte_offset >= last_end) {
      clean.push_back(e);
      last_end = e.byte_offset + e.byte_length;
    }
  }

  std::string out(source);
  for (size_t i = clean.size(); i > 0; --i) {
    const TextEdit& e = clean[i - 1];
    out.replace(e.byte_offset, e.byte_length, e.replacement);
  }
  return out;
}

std::string RenderLintJson(const LintResult& result) {
  std::string out;
  out.reserve(256 + result.findings.size() * 128);
  out += "{\n";
  out += sv::Format("  \"errors\": {}, \"warnings\": {}, \"waived\": {},\n", result.error_count,
                    result.warning_count, result.waived_count);
  out += "  \"findings\": [\n";
  for (size_t i = 0; i < result.findings.size(); ++i) {
    const LintFinding& f = result.findings[i];
    const std::string_view sev =
        (f.severity == LintSeverity::kError)
            ? "error"
            : ((f.severity == LintSeverity::kWarning) ? "warning" : "info");
    out += sv::Format(
        "    {\"rule\": {}, \"severity\": {}, \"file\": {}, \"line\": {}, "
        "\"column\": {}, \"message\": {}, \"fixable\": {}}",
        EscapeJson(f.rule_id), EscapeJson(sev), EscapeJson(f.file), f.line, f.column,
        EscapeJson(f.message), f.fix.has_value() ? "true" : "false");
    if (i + 1 < result.findings.size()) {
      out.push_back(',');
    }
    out.push_back('\n');
  }
  out += "  ]\n}\n";
  return out;
}

std::vector<std::string> RegisteredRuleIds() {
  return {
      "CMP-ERR-001", "CMP-ERR-002", "RTL-BLK-001", "RTL-BLK-002", "RTL-CAS-001",
      "RTL-SYN-007", "SVA-RST-001", "SVL-BAN-001", "SVL-CON-001", "SVL-CON-002",
      "SVL-STY-001", "SVL-WVR-002", "UVM-BAN-001", "UVM-FAC-001",
  };
}

}  // namespace sv::lint
