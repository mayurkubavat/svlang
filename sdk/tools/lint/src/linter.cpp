/// @file
/// @brief Top-level `sv::lint` driver (`LintBuffer`, `LintFile`, AST rule walker, waiver engine,
/// `--fix` applier).
///
/// Invariant: forwards `include_dirs`, `defines`, and VFS snapshots to preprocessing; guards
/// nullable AST arguments.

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
#include <unordered_set>
#include <utility>
#include <vector>

#include "lint_internal.hpp"
#include "sv/base/diagnostic.hpp"
#include "sv/base/format.hpp"
#include "sv/base/json.hpp"
#include "sv/base/logic4.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/lexer.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"

namespace sv::lint {

namespace {

using namespace sv::syntax;

using sv::base::EscapeJson;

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
        } else if constexpr (std::is_same_v<T, ForeachStmt>) {
          WalkStmtForRules(node.body.get(), proc_kind, in_uvm_class, filename, opts, out);
        } else if constexpr (std::is_same_v<T, DelayStmt>) {
          WalkStmtForRules(node.body.get(), proc_kind, in_uvm_class, filename, opts, out);
        } else if constexpr (std::is_same_v<T, CycleDelayStmt>) {
          WalkStmtForRules(node.body.get(), proc_kind, in_uvm_class, filename, opts, out);
        } else if constexpr (std::is_same_v<T, ImmediateAssertStmt>) {
          WalkStmtForRules(node.pass_stmt.get(), proc_kind, in_uvm_class, filename, opts, out);
          WalkStmtForRules(node.fail_stmt.get(), proc_kind, in_uvm_class, filename, opts, out);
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
        } else if constexpr (std::is_same_v<T, WaitOrderStmt> || std::is_same_v<T, ExpectStmt>) {
          WalkStmtForRules(node.pass_stmt.get(), proc_kind, in_uvm_class, filename, opts, out);
          WalkStmtForRules(node.fail_stmt.get(), proc_kind, in_uvm_class, filename, opts, out);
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
          // Check `UVM-FAC-001`: `obj = new(...)` inside UVM class (exempt non-factory TLM
          // FIFOs/ports/exports/imps).
          if (in_uvm_class && node.rhs != nullptr && IsRuleEnabled(opts, "UVM-FAC-001")) {
            if (std::holds_alternative<NewExpr>(node.rhs->node)) {
              bool is_tlm_non_factory = false;
              if (node.lhs != nullptr) {
                if (const auto* lid = std::get_if<IdentExpr>(&node.lhs->node); lid != nullptr) {
                  const std::string& nm = lid->name;
                  if (nm.find("fifo") != std::string::npos ||
                      nm.find("port") != std::string::npos ||
                      nm.find("export") != std::string::npos ||
                      nm.find("imp") != std::string::npos) {
                    is_tlm_non_factory = true;
                  }
                }
              }
              if (!is_tlm_non_factory) {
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
                call->args[0] != nullptr && IsRuleEnabled(opts, "SVL-CON-002")) {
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

void CheckModuleItems(const std::vector<ModuleItem>& items, uint32_t primary_fid,
                      const std::string& filename, const LintOptions& opts,
                      std::vector<LintFinding>& out) {
  for (const ModuleItem& item : items) {
    if (item.loc.file != 0 && item.loc.file != primary_fid) {
      continue;
    }
    if (const auto* proc = std::get_if<ProcessDecl>(&item.node); proc != nullptr) {
      WalkStmtForRules(proc->body.get(), proc->kind, false, filename, opts, out);
    } else if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
      if (cls->loc.file != 0 && cls->loc.file != primary_fid) {
        continue;
      }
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

// Raw-token rules (`SVL-STY-001`, `SVL-BAN-001`) with safe `--fix` byte offsets.
void CheckRawTokenRules(std::string_view content, const std::string& filename,
                        const std::vector<Token>& toks, const LintOptions& opts,
                        std::vector<LintFinding>& out) {
  // `SVL-BAN-001`: legacy `reg` keyword (safe `--fix`: replace with `logic`).
  if (IsRuleEnabled(opts, "SVL-BAN-001")) {
    for (const Token& tok : toks) {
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

  // 1. Lex raw tokens once (byte offsets preserved without unused trivia payload).
  SourceManager raw_sm;
  const uint32_t raw_fid = raw_sm.AddBuffer(fname, std::string(content));
  std::vector<Token> raw_toks;
  if (auto lexed = LexBuffer(raw_sm, raw_fid, 0, 0, nullptr, LexOptions{.capture_trivia = false});
      lexed.has_value()) {
    raw_toks = std::move(*lexed);
  }
  CheckRawTokenRules(content, fname, raw_toks, options, raw_findings);

  // 2. Preprocess + Parse (collecting compiler diagnostics as `CMP-ERR-001`/`CMP-ERR-002`).
  // Scope `pp_toks` tightly so the preprocessed token vector releases before rule passes run.
  SourceManager sm;
  for (const auto& inc : options.include_dirs) {
    sm.AddIncludeDir(inc);
  }
  const uint32_t fid = sm.AddBuffer(fname, std::string(content));
  DiagnosticBag diags;
  std::optional<CompilationUnit> parsed_unit;
  {
    PreprocessOptions pp_opts;
    pp_opts.diagnostics = &diags;
    pp_opts.vfs = options.vfs;
    for (const auto& [k, v] : options.defines) {
      pp_opts.initial_defines[k] = v;
    }
    Preprocessor pp(sm, pp_opts);
    auto pp_toks = pp.PreprocessFiles({fid});
    if (pp_toks.has_value()) {
      FeatureFlags flags{.enable_crv = true, .enable_coverage = true};
      auto parsed = ParseTokens(*pp_toks, flags, &sm, &diags);
      if (parsed.has_value()) {
        parsed_unit = std::move(*parsed);
      }
    }
  }
  if (parsed_unit.has_value()) {
    CheckModuleItems(parsed_unit->unit_items, fid, fname, options, raw_findings);
    for (const PackageDecl& pkg : parsed_unit->packages) {
      CheckModuleItems(pkg.items, fid, fname, options, raw_findings);
    }
    for (const ModuleDecl& mod : parsed_unit->modules) {
      CheckModuleItems(mod.items, fid, fname, options, raw_findings);
    }
  }

  // 2b. Modular canonical C++23 rule families (RTL, SVA/FPV, Style/Deprecated/Security/DPI/Safety).
  detail::LintContext ctx{
      .filename = fname,
      .content = content,
      .primary_file_id = fid,
      .raw_tokens = raw_toks,
      .unit = parsed_unit.has_value() ? &(*parsed_unit) : nullptr,
      .options = options,
      .findings = raw_findings,
  };
  detail::RunRtlRules(ctx);
  detail::RunSvaRules(ctx);
  detail::RunStyleSecurityRules(ctx);
  detail::RunTypesReadabilityRules(ctx);
  detail::RunPerfDesignRules(ctx);
  detail::RunCorrectnessConcurrencyRules(ctx);
  detail::RunCoverageOopRules(ctx);
  detail::RunRandomizationRules(ctx);
  detail::RunMethodologyRules(ctx);
  detail::RunUvmComponentsRules(ctx);
  detail::RunUvmSeqRalTlmRules(ctx);

  // 2c. Basic semantic undeclared-identifier / constant-OOB compiler check for `CMP-ERR-001`.
  if (parsed_unit.has_value() && IsRuleEnabled(options, "CMP-ERR-001")) {
    auto check_cls_sem = [&](const ClassDecl& cls) {
      if (cls.loc.file != 0 && cls.loc.file != fid) {
        return;
      }
      std::unordered_set<std::string> known = {"this",    "super",      "null",     "UVM_NONE",
                                               "UVM_LOW", "UVM_MEDIUM", "UVM_HIGH", "UVM_FULL"};
      for (const auto& p : cls.params) {
        known.insert(p.name);
      }
      for (const auto& lp : cls.local_params) {
        known.insert(lp.name);
      }
      for (const auto& f : cls.fields) {
        known.insert(f.name);
      }
      for (const auto& m : cls.methods) {
        known.insert(m.name);
      }
      for (const auto& m : cls.methods) {
        std::unordered_set<std::string> mknown = known;
        for (const auto& a : m.args) {
          mknown.insert(a.name);
        }
        auto scan_e = [&](const Expr* e, auto& self) -> void {
          if (e == nullptr) {
            return;
          }
          if (const auto* id = std::get_if<IdentExpr>(&e->node); id != nullptr) {
            if (id->package_scope.empty() && !id->name.empty() && id->name[0] != '$' &&
                !mknown.contains(id->name)) {
              raw_findings.push_back(LintFinding{
                  .rule_id = "CMP-ERR-001",
                  .severity = LintSeverity::kError,
                  .file = fname,
                  .line = e->loc.line,
                  .column = e->loc.column,
                  .length = static_cast<uint32_t>(id->name.size()),
                  .message = sv::Format("undeclared identifier '{}'", id->name),
              });
            }
          } else if (const auto* bin = std::get_if<BinaryExpr>(&e->node); bin != nullptr) {
            self(bin->lhs.get(), self);
            self(bin->rhs.get(), self);
          } else if (const auto* u = std::get_if<UnaryExpr>(&e->node); u != nullptr) {
            self(u->operand.get(), self);
          }
        };
        for (const auto& st : m.body) {
          if (st == nullptr) {
            continue;
          }
          if (const auto* as = std::get_if<AssignStmt>(&st->node); as != nullptr) {
            scan_e(as->rhs.get(), scan_e);
          } else if (const auto* rs = std::get_if<ReturnStmt>(&st->node); rs != nullptr) {
            scan_e(rs->value.get(), scan_e);
          }
        }
      }
    };
    for (const auto& it : parsed_unit->unit_items) {
      if (const auto* cls = std::get_if<ClassDecl>(&it.node); cls != nullptr) {
        check_cls_sem(*cls);
      }
    }
    sv::sema::CheckImplicitStaticInit(*parsed_unit, diags, fid);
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
  // SVL-WVR-001: unclosed `svlang-lint:off` block waiver (never self-waived).
  if (options.respect_waivers && IsRuleEnabled(options, "SVL-WVR-001")) {
    for (const WaiverEntry& w : waivers) {
      if (w.end_line == UINT32_MAX) {
        ++res.warning_count;
        res.findings.push_back(LintFinding{
            .rule_id = "SVL-WVR-001",
            .severity = LintSeverity::kWarning,
            .file = fname,
            .line = w.start_line,
            .column = 1,
            .length = 15,
            .message = "unclosed 'svlang-lint:off' block waiver (missing 'svlang-lint:on')",
        });
      }
    }
  }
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

void CollectTlmConnectedPorts(std::string_view content, std::vector<std::string>& out) {
  const std::string masked = detail::MaskComments(content, /*mask_strings=*/true);
  std::unordered_set<std::string> seen(out.begin(), out.end());
  auto add_port = [&](std::string_view name) {
    if (name.empty()) {
      return;
    }
    const auto c0 = static_cast<unsigned char>(name[0]);
    if (std::isalpha(c0) == 0 && name[0] != '_') {
      return;
    }
    std::string s(name);
    if (seen.insert(s).second) {
      out.push_back(std::move(s));
    }
  };
  auto extract_trailing_ident = [&](size_t end_pos) -> std::string_view {
    size_t idx = end_pos;
    while (idx > 0 && (masked[idx - 1] == ' ' || masked[idx - 1] == '\t')) {
      --idx;
    }
    // Skip trailing subscripts like `mon.ap[0].connect(...)`.
    while (idx > 0 && masked[idx - 1] == ']') {
      int depth = 1;
      --idx;
      while (idx > 0 && depth > 0) {
        --idx;
        if (masked[idx] == ']') {
          ++depth;
        } else if (masked[idx] == '[') {
          --depth;
        }
      }
      while (idx > 0 && (masked[idx - 1] == ' ' || masked[idx - 1] == '\t')) {
        --idx;
      }
    }
    const size_t id_end = idx;
    while (idx > 0 && detail::IsIdentChar(masked[idx - 1])) {
      --idx;
    }
    return std::string_view(masked).substr(idx, id_end - idx);
  };

  constexpr std::string_view kConnect = ".connect(";
  size_t pos = 0;
  while ((pos = masked.find(kConnect, pos)) != std::string_view::npos) {
    // 1. Receiver port before `.connect(` (e.g., `mon.ap.connect(...)` -> `ap`).
    add_port(extract_trailing_ident(pos));

    // 2. Target port inside `.connect(<target>)` (e.g., `mon.ap.connect(agent.ap_out)` ->
    // `ap_out`).
    size_t p = pos + kConnect.size();
    int depth = 1;
    while (p < masked.size() && depth > 0) {
      if (masked[p] == '(') {
        ++depth;
      } else if (masked[p] == ')') {
        --depth;
      }
      if (depth > 0) {
        ++p;
      }
    }
    if (depth == 0 && p > pos + kConnect.size()) {
      add_port(extract_trailing_ident(p));
    }
    pos += kConnect.size();
  }
}

void CollectExternalMemberReads(std::string_view content, std::vector<std::string>& out) {
  const std::string masked = detail::MaskComments(content, /*mask_strings=*/true);
  std::unordered_set<std::string> seen(out.begin(), out.end());
  for (const auto& [raw_line, _] : detail::SplitLinesWithOffsets(masked)) {
    // Split line into `;`-separated statement fragments at paren/bracket depth 0.
    size_t seg_start = 0;
    int split_p = 0;
    int split_b = 0;
    auto process_frag = [&](std::string_view frag) {
      frag = Trim(frag);
      if (frag.empty() || frag.find('.') == std::string_view::npos) {
        return;
      }
      const detail::AssignOpMatch assign = detail::FindAssignOp(frag);
      int pdepth = 0;
      int bdepth = 0;
      for (size_t i = 0; i < frag.size(); ++i) {
        const char c = frag[i];
        if (c == '(') {
          ++pdepth;
          continue;
        }
        if (c == ')') {
          if (pdepth > 0) {
            --pdepth;
          }
          continue;
        }
        if (c == '[') {
          ++bdepth;
          continue;
        }
        if (c == ']') {
          if (bdepth > 0) {
            --bdepth;
          }
          continue;
        }
        if (c != '.' || i == 0 || i + 1 >= frag.size()) {
          continue;
        }
        const char prev = frag[i - 1];
        if (!detail::IsIdentChar(prev) && prev != ']' && prev != ')') {
          continue;
        }
        const auto next_uc = static_cast<unsigned char>(frag[i + 1]);
        if (std::isalpha(next_uc) == 0 && frag[i + 1] != '_') {
          continue;
        }
        // Reject `this.<prop>` and `super.<prop>` (internal accesses, not external reads).
        if (detail::IsIdentChar(prev)) {
          size_t ps = i;
          while (ps > 0 && detail::IsIdentChar(frag[ps - 1])) {
            --ps;
          }
          const std::string_view recv = frag.substr(ps, i - ps);
          if (recv == "this" || recv == "super") {
            continue;
          }
        }
        size_t end = i + 1;
        while (end < frag.size() && detail::IsIdentChar(frag[end])) {
          ++end;
        }
        const std::string_view prop = frag.substr(i + 1, end - (i + 1));
        size_t after = end;
        while (after < frag.size() && (frag[after] == ' ' || frag[after] == '\t')) {
          ++after;
        }
        // Skip method calls (`obj.method(...)`).
        if (after < frag.size() && frag[after] == '(') {
          continue;
        }
        // Skip standalone increment/decrement mutations (`obj.prop++`).
        if (after + 1 < frag.size() &&
            ((frag[after] == '+' && frag[after + 1] == '+') ||
             (frag[after] == '-' && frag[after + 1] == '-')) &&
            !assign.Found() && pdepth == 0 && bdepth == 0 &&
            detail::FindWord(frag, "return") == std::string_view::npos) {
          continue;
        }
        // Skip pure assignment LHS (`obj.prop = val`, `obj.arr[k] = val`).
        if (assign.Found() && !assign.is_compound && i < assign.op_pos && pdepth == 0 &&
            bdepth == 0) {
          continue;
        }
        std::string s(prop);
        if (seen.insert(s).second) {
          out.push_back(std::move(s));
        }
      }
    };

    for (size_t i = 0; i < raw_line.size(); ++i) {
      const char c = raw_line[i];
      if (c == '(') {
        ++split_p;
      } else if (c == ')' && split_p > 0) {
        --split_p;
      } else if (c == '[') {
        ++split_b;
      } else if (c == ']' && split_b > 0) {
        --split_b;
      } else if (c == ';' && split_p == 0 && split_b == 0) {
        process_frag(raw_line.substr(seg_start, i - seg_start));
        seg_start = i + 1;
      }
    }
    if (seg_start < raw_line.size()) {
      process_frag(raw_line.substr(seg_start));
    }
  }
}

Result<LintResult> LintFiles(const std::vector<std::filesystem::path>& paths,
                             const LintOptions& options) {
  std::vector<std::string> contents;
  contents.reserve(paths.size());
  for (const auto& p : paths) {
    std::ifstream ifs(p);
    if (!ifs.is_open()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, sv::Format("failed to open '{}'", p.string())));
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    contents.push_back(ss.str());
  }

  std::vector<std::vector<std::string>> per_file_tlm(paths.size());
  std::vector<std::vector<std::string>> per_file_reads(paths.size());
  if (paths.size() > 1) {
    for (size_t i = 0; i < paths.size(); ++i) {
      CollectTlmConnectedPorts(contents[i], per_file_tlm[i]);
      CollectExternalMemberReads(contents[i], per_file_reads[i]);
    }
  }

  LintResult combined;
  for (size_t i = 0; i < paths.size(); ++i) {
    LintOptions eff = options;
    eff.include_dirs.push_back(paths[i].parent_path());
    if (paths.size() > 1) {
      std::unordered_set<std::string> seen_tlm(eff.external_tlm_connects.begin(),
                                               eff.external_tlm_connects.end());
      std::unordered_set<std::string> seen_reads(eff.external_member_reads.begin(),
                                                 eff.external_member_reads.end());
      for (size_t j = 0; j < paths.size(); ++j) {
        if (j == i) {
          continue;
        }
        for (const std::string& p : per_file_tlm[j]) {
          if (seen_tlm.insert(p).second) {
            eff.external_tlm_connects.push_back(p);
          }
        }
        for (const std::string& r : per_file_reads[j]) {
          if (seen_reads.insert(r).second) {
            eff.external_member_reads.push_back(r);
          }
        }
      }
    }
    LintResult res = LintBuffer(paths[i].string(), contents[i], eff);
    combined.waived_count += res.waived_count;
    combined.error_count += res.error_count;
    combined.warning_count += res.warning_count;
    for (auto& f : res.findings) {
      combined.findings.push_back(std::move(f));
    }
  }
  return combined;
}

namespace {

std::vector<std::string_view> ExtractMacroCalls(std::string_view text) {
  std::vector<std::string_view> out;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '`') {
      continue;
    }
    const size_t start = i + 1;
    if (start >= text.size()) {
      break;
    }
    const auto first = static_cast<unsigned char>(text[start]);
    if (std::isalpha(first) == 0 && text[start] != '_') {
      continue;
    }
    size_t end = start + 1;
    while (end < text.size() &&
           (std::isalnum(static_cast<unsigned char>(text[end])) != 0 || text[end] == '_')) {
      ++end;
    }
    out.push_back(text.substr(start, end - start));
    i = end - 1;
  }
  return out;
}

uint64_t Fnv1a64(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (char c : s) {
    h ^= static_cast<uint8_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

std::string BuildUnifiedDiff(std::string_view filename, std::string_view before,
                             std::string_view after) {
  if (before == after) {
    return {};
  }
  const auto old_lines = detail::SplitLinesWithOffsets(before);
  const auto new_lines = detail::SplitLinesWithOffsets(after);
  size_t prefix = 0;
  while (prefix < old_lines.size() && prefix < new_lines.size() &&
         old_lines[prefix].first == new_lines[prefix].first) {
    ++prefix;
  }
  size_t suffix = 0;
  while (suffix + prefix < old_lines.size() && suffix + prefix < new_lines.size() &&
         old_lines[old_lines.size() - 1 - suffix].first ==
             new_lines[new_lines.size() - 1 - suffix].first) {
    ++suffix;
  }
  const size_t old_mid = old_lines.size() - prefix - suffix;
  const size_t new_mid = new_lines.size() - prefix - suffix;
  const size_t ctx_before = prefix > 3 ? 3 : prefix;
  const size_t ctx_after = suffix > 3 ? 3 : suffix;
  const size_t hunk_old_start = prefix - ctx_before;
  const size_t hunk_new_start = prefix - ctx_before;
  const size_t hunk_old_len = ctx_before + old_mid + ctx_after;
  const size_t hunk_new_len = ctx_before + new_mid + ctx_after;

  std::string diff;
  const std::string_view fname = filename.empty() ? "<buffer>" : filename;
  diff += sv::Format("--- a/{}\n+++ b/{}\n@@ -{},{} +{},{} @@\n", fname, fname, hunk_old_start + 1,
                     hunk_old_len, hunk_new_start + 1, hunk_new_len);
  for (size_t i = hunk_old_start; i < prefix; ++i) {
    diff.push_back(' ');
    diff.append(old_lines[i].first);
    diff.push_back('\n');
  }
  for (size_t i = prefix; i < prefix + old_mid; ++i) {
    diff.push_back('-');
    diff.append(old_lines[i].first);
    diff.push_back('\n');
  }
  for (size_t i = prefix; i < prefix + new_mid; ++i) {
    diff.push_back('+');
    diff.append(new_lines[i].first);
    diff.push_back('\n');
  }
  for (size_t i = old_lines.size() - suffix; i < old_lines.size() - suffix + ctx_after; ++i) {
    diff.push_back(' ');
    diff.append(old_lines[i].first);
    diff.push_back('\n');
  }
  return diff;
}

std::string_view FixSafetyName(FixSafety s) noexcept {
  switch (s) {
    case FixSafety::kSafe:
      return "safe";
    case FixSafety::kUnsafe:
      return "unsafe";
    case FixSafety::kDisplayOnly:
      return "display-only";
  }
  return "display-only";
}

}  // namespace

bool DropsMacroCall(std::string_view source, uint32_t offset, uint32_t length,
                    std::string_view replacement) {
  if (offset > source.size() || offset + length > source.size()) {
    return false;
  }
  const auto orig_macros = ExtractMacroCalls(source.substr(offset, length));
  if (orig_macros.empty()) {
    return false;
  }
  const auto repl_macros = ExtractMacroCalls(replacement);
  for (std::string_view m : orig_macros) {
    const bool kept = std::ranges::any_of(repl_macros, [m](std::string_view r) { return r == m; });
    if (!kept) {
      return true;
    }
  }
  return false;
}

FixApplyResult ApplyFixes(std::string_view source, std::string_view filename,
                          const std::vector<LintFinding>& findings,
                          const FixApplyOptions& options) {
  FixApplyResult res;
  res.content.assign(source);

  std::vector<TextEdit> edits;
  for (const LintFinding& f : findings) {
    if (!f.fix.has_value()) {
      continue;
    }
    if (!options.only_rules.empty()) {
      const bool matched = std::ranges::any_of(options.only_rules, [&](const std::string& sel) {
        return RuleSelectorMatches(sel, f.rule_id);
      });
      if (!matched) {
        continue;
      }
    }
    const FixSafety safety = f.fix->EffectiveSafety();
    if (safety == FixSafety::kDisplayOnly) {
      continue;
    }
    if (safety == FixSafety::kUnsafe && !options.unsafe_ok) {
      ++res.skipped_unsafe;
      continue;
    }
    // Validate the entire fix bundle atomically against bounds and macro-call guard.
    bool valid_bundle = !f.fix->edits.empty();
    bool macro_dropped = false;
    for (const TextEdit& e : f.fix->edits) {
      if (e.byte_offset > source.size() || e.byte_offset + e.byte_length > source.size()) {
        valid_bundle = false;
        break;
      }
      if (DropsMacroCall(source, e.byte_offset, e.byte_length, e.replacement)) {
        macro_dropped = true;
        valid_bundle = false;
        break;
      }
    }
    if (macro_dropped) {
      ++res.skipped_macro;
      continue;
    }
    if (!valid_bundle) {
      continue;
    }
    for (const TextEdit& e : f.fix->edits) {
      edits.push_back(e);
    }
  }

  std::ranges::sort(edits, [](const TextEdit& a, const TextEdit& b) {
    if (a.byte_offset != b.byte_offset) {
      return a.byte_offset < b.byte_offset;
    }
    if (a.byte_length != b.byte_length) {
      return a.byte_length < b.byte_length;
    }
    return a.replacement < b.replacement;
  });

  std::vector<TextEdit> clean;
  clean.reserve(edits.size());
  uint32_t last_start = 0;
  uint32_t last_end = 0;
  bool has_prev = false;
  for (const TextEdit& e : edits) {
    if (has_prev && e.byte_offset == clean.back().byte_offset &&
        e.byte_length == clean.back().byte_length && e.replacement == clean.back().replacement) {
      continue;  // Identical duplicate edit.
    }
    if (has_prev && (e.byte_offset < last_end || e.byte_offset == last_start)) {
      ++res.skipped_overlap;
      continue;
    }
    clean.push_back(e);
    last_start = e.byte_offset;
    last_end = e.byte_offset + e.byte_length;
    has_prev = true;
  }

  res.applied = static_cast<uint32_t>(clean.size());
  for (size_t i = clean.size(); i > 0; --i) {
    const TextEdit& e = clean[i - 1];
    res.content.replace(e.byte_offset, e.byte_length, e.replacement);
  }
  if (res.content != source) {
    res.unified_diff = BuildUnifiedDiff(filename, source, res.content);
  }
  return res;
}

std::string ApplySafeFixes(std::string_view source, const std::vector<LintFinding>& findings) {
  return ApplyFixes(source, "", findings, FixApplyOptions{.unsafe_ok = false}).content;
}

std::string ApplyFixesToFixedPoint(std::string_view filename, std::string_view content,
                                   const LintOptions& lint_opts, const FixApplyOptions& fix_opts,
                                   uint32_t max_passes, uint32_t* passes_run) {
  std::string current(content);
  std::unordered_set<uint64_t> seen;
  seen.insert(Fnv1a64(current));

  // Ensure CMP-ERR-001 is checked so we never touch files with compile errors.
  LintOptions pass_opts = lint_opts;
  if (!pass_opts.select.empty() && !IsRuleEnabled(pass_opts, "CMP-ERR-001")) {
    pass_opts.select.emplace_back("CMP-ERR-001");
  }

  uint32_t passes = 0;
  const uint32_t limit = max_passes == 0 ? 1u : max_passes;
  for (uint32_t p = 0; p < limit; ++p) {
    const LintResult lr = LintBuffer(filename, current, pass_opts);
    const bool has_compile_err = std::ranges::any_of(
        lr.findings, [](const LintFinding& f) { return f.rule_id == "CMP-ERR-001"; });
    if (has_compile_err) {
      break;
    }
    const FixApplyResult applied = ApplyFixes(current, filename, lr.findings, fix_opts);
    if (applied.applied == 0 || applied.content == current) {
      break;
    }
    ++passes;
    const uint64_t h = Fnv1a64(applied.content);
    if (seen.contains(h)) {
      // Oscillation / cycle detected: stop before looping.
      break;
    }
    seen.insert(h);
    current = applied.content;
  }
  if (passes_run != nullptr) {
    *passes_run = passes;
  }
  return current;
}

std::string RenderLintJson(const LintResult& result) {
  std::string out;
  out.reserve(256 + result.findings.size() * 160);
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
    if (f.fix.has_value()) {
      out += sv::Format(
          "    {\"rule\": {}, \"severity\": {}, \"file\": {}, \"line\": {}, "
          "\"column\": {}, \"message\": {}, \"fixable\": true, \"safety\": {}}",
          EscapeJson(f.rule_id), EscapeJson(sev), EscapeJson(f.file), f.line, f.column,
          EscapeJson(f.message), EscapeJson(FixSafetyName(f.fix->EffectiveSafety())));
    } else {
      out += sv::Format(
          "    {\"rule\": {}, \"severity\": {}, \"file\": {}, \"line\": {}, "
          "\"column\": {}, \"message\": {}, \"fixable\": false}",
          EscapeJson(f.rule_id), EscapeJson(sev), EscapeJson(f.file), f.line, f.column,
          EscapeJson(f.message));
    }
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
      "CMP-ERR-001", "CMP-ERR-002", "RTL-BLK-001", "RTL-BLK-002", "RTL-CAS-001", "RTL-CDC-001",
      "RTL-DAT-001", "RTL-DAT-002", "RTL-DAT-003", "RTL-DAT-004", "RTL-DAT-005", "RTL-DAT-006",
      "RTL-FSM-001", "RTL-FSM-002", "RTL-FSM-003", "RTL-SYN-001", "RTL-SYN-002", "RTL-SYN-003",
      "RTL-SYN-004", "RTL-SYN-005", "RTL-SYN-007", "SVA-FPV-001", "SVA-FPV-002", "SVA-FPV-003",
      "SVA-FPV-004", "SVA-FPV-005", "SVA-PRP-001", "SVA-PRP-002", "SVA-PRP-003", "SVA-PRP-004",
      "SVA-PRP-005", "SVA-PRP-006", "SVA-PRP-007", "SVA-PRP-008", "SVA-PRP-009", "SVA-PRP-010",
      "SVA-PRP-011", "SVA-PRP-012", "SVA-PRP-013", "SVA-PRP-014", "SVA-PRP-015", "SVA-PRP-016",
      "SVA-RST-001", "SVL-BAN-001", "SVL-CON-001", "SVL-CON-002", "SVL-CON-003", "SVL-CON-004",
      "SVL-CON-005", "SVL-CON-006", "SVL-CON-007", "SVL-CON-008", "SVL-CON-009", "SVL-CON-010",
      "SVL-CON-011", "SVL-CON-012", "SVL-CON-013", "SVL-CON-014", "SVL-CON-015", "SVL-CON-016",
      "SVL-CON-017", "SVL-CON-018", "SVL-CON-019", "SVL-CON-020", "SVL-CON-021", "SVL-CON-022",
      "SVL-CON-023", "SVL-CON-024", "SVL-CON-025", "SVL-CON-026", "SVL-CON-027", "SVL-CON-028",
      "SVL-CON-029", "SVL-CON-030", "SVL-COR-001", "SVL-COR-002", "SVL-COR-003", "SVL-COR-004",
      "SVL-COR-005", "SVL-COR-006", "SVL-COR-007", "SVL-COR-008", "SVL-COR-009", "SVL-COR-010",
      "SVL-COR-011", "SVL-COR-012", "SVL-COR-013", "SVL-COR-014", "SVL-COR-015", "SVL-COR-016",
      "SVL-COR-017", "SVL-COR-018", "SVL-COR-019", "SVL-COR-020", "SVL-COR-021", "SVL-COR-022",
      "SVL-COR-023", "SVL-COR-024", "SVL-COR-025", "SVL-COR-026", "SVL-COV-001", "SVL-COV-002",
      "SVL-COV-003", "SVL-COV-004", "SVL-COV-005", "SVL-COV-006", "SVL-COV-007", "SVL-COV-008",
      "SVL-COV-009", "SVL-COV-010", "SVL-COV-011", "SVL-COV-012", "SVL-COV-013", "SVL-COV-014",
      "SVL-COV-015", "SVL-COV-016", "SVL-COV-017", "SVL-COV-020", "SVL-COV-021", "SVL-DED-001",
      "SVL-DED-002", "SVL-DED-003", "SVL-DED-004", "SVL-DED-005", "SVL-DED-006", "SVL-DED-007",
      "SVL-DED-008", "SVL-DED-009", "SVL-DED-010", "SVL-DED-011", "SVL-DED-012", "SVL-DED-013",
      "SVL-DED-014", "SVL-DED-015", "SVL-DED-016", "SVL-DED-017", "SVL-DEP-001", "SVL-DEP-002",
      "SVL-DEP-003", "SVL-DEP-004", "SVL-DEP-005", "SVL-DEP-006", "SVL-DEP-007", "SVL-DPI-002",
      "SVL-MNT-001", "SVL-MNT-002", "SVL-MNT-003", "SVL-MNT-004", "SVL-MNT-005", "SVL-MNT-006",
      "SVL-MNT-007", "SVL-MNT-008", "SVL-MNT-009", "SVL-MNT-010", "SVL-MNT-011", "SVL-MNT-012",
      "SVL-MNT-013", "SVL-MNT-014", "SVL-MNT-015", "SVL-MNT-016", "SVL-MNT-017", "SVL-MNT-018",
      "SVL-MNT-019", "SVL-MNT-020", "SVL-MNT-021", "SVL-MNT-022", "SVL-MNT-023", "SVL-MNT-024",
      "SVL-MNT-025", "SVL-MNT-026", "SVL-MNT-029", "SVL-MNT-030", "SVL-MNT-031", "SVL-MNT-032",
      "SVL-MNT-033", "SVL-MNT-034", "SVL-MNT-035", "SVL-MNT-036", "SVL-MNT-037", "SVL-MNT-038",
      "SVL-MNT-039", "SVL-MNT-040", "SVL-MNT-041", "SVL-MNT-042", "SVL-MNT-043", "SVL-MNT-044",
      "SVL-MNT-045", "SVL-MNT-046", "SVL-MNT-047", "SVL-MNT-048", "SVL-MNT-049", "SVL-MNT-050",
      "SVL-MNT-051", "SVL-MNT-052", "SVL-MNT-053", "SVL-MNT-054", "SVL-MNT-055", "SVL-MNT-056",
      "SVL-NAM-001", "SVL-NAM-002", "SVL-NAM-003", "SVL-NAM-004", "SVL-NAM-005", "SVL-OOP-001",
      "SVL-OOP-002", "SVL-OOP-003", "SVL-OOP-004", "SVL-OOP-005", "SVL-OOP-006", "SVL-OOP-007",
      "SVL-OOP-008", "SVL-OOP-009", "SVL-OOP-010", "SVL-OOP-011", "SVL-OOP-012", "SVL-OOP-013",
      "SVL-OOP-014", "SVL-OOP-015", "SVL-OOP-016", "SVL-OOP-017", "SVL-OOP-018", "SVL-OOP-019",
      "SVL-OOP-020", "SVL-OOP-021", "SVL-PRF-001", "SVL-PRF-002", "SVL-PRF-003", "SVL-PRF-004",
      "SVL-PRF-005", "SVL-PRF-006", "SVL-PRF-007", "SVL-PRF-008", "SVL-PRF-009", "SVL-PRF-010",
      "SVL-PRF-011", "SVL-PRF-012", "SVL-PRF-013", "SVL-PRF-014", "SVL-PRF-015", "SVL-PRF-016",
      "SVL-PRT-001", "SVL-PRT-002", "SVL-PRT-003", "SVL-RND-001", "SVL-RND-002", "SVL-RND-003",
      "SVL-RND-004", "SVL-RND-005", "SVL-RND-006", "SVL-RND-007", "SVL-RND-008", "SVL-RND-009",
      "SVL-RND-010", "SVL-RND-011", "SVL-RND-012", "SVL-RND-013", "SVL-RND-014", "SVL-RND-015",
      "SVL-RND-016", "SVL-RND-017", "SVL-RND-018", "SVL-RND-019", "SVL-RND-020", "SVL-RND-021",
      "SVL-RND-022", "SVL-RND-023", "SVL-RND-024", "SVL-RND-025", "SVL-RND-026", "SVL-RND-030",
      "SVL-RND-031", "SVL-RND-032", "SVL-RND-033", "SVL-RND-034", "SVL-RND-035", "SVL-RND-036",
      "SVL-RND-037", "SVL-SEC-001", "SVL-SEC-002", "SVL-STY-001", "SVL-STY-002", "SVL-STY-004",
      "SVL-STY-005", "SVL-STY-006", "SVL-STY-007", "SVL-STY-008", "SVL-STY-009", "SVL-STY-010",
      "SVL-STY-012", "SVL-STY-013", "SVL-STY-014", "SVL-STY-015", "SVL-STY-016", "SVL-STY-017",
      "SVL-STY-018", "SVL-STY-019", "SVL-STY-020", "SVL-TYP-001", "SVL-TYP-002", "SVL-TYP-003",
      "SVL-TYP-004", "SVL-TYP-005", "SVL-TYP-006", "SVL-TYP-007", "SVL-TYP-008", "SVL-TYP-009",
      "SVL-WVR-001", "SVL-WVR-002", "UVM-BAN-001", "UVM-CFG-001", "UVM-CFG-002", "UVM-CFG-003",
      "UVM-CFG-004", "UVM-CFG-005", "UVM-CFG-006", "UVM-CFG-007", "UVM-CFG-008", "UVM-CFG-009",
      "UVM-CFG-010", "UVM-CFG-011", "UVM-CFG-012", "UVM-CFG-013", "UVM-CFG-014", "UVM-CFG-015",
      "UVM-CMP-001", "UVM-CMP-002", "UVM-CMP-003", "UVM-CMP-004", "UVM-CMP-005", "UVM-CMP-006",
      "UVM-CMP-007", "UVM-CMP-008", "UVM-CMP-009", "UVM-CMP-010", "UVM-CMP-011", "UVM-CMP-012",
      "UVM-CMP-013", "UVM-CMP-014", "UVM-CMP-015", "UVM-CMP-016", "UVM-CMP-017", "UVM-CMP-018",
      "UVM-CMP-019", "UVM-CMP-020", "UVM-CMP-021", "UVM-CMP-022", "UVM-CMP-023", "UVM-CMP-024",
      "UVM-CMP-025", "UVM-CMP-026", "UVM-CMP-027", "UVM-CMP-028", "UVM-CMP-029", "UVM-DEP-001",
      "UVM-DEP-002", "UVM-DEP-003", "UVM-DEP-004", "UVM-DEP-005", "UVM-DEP-006", "UVM-DEP-007",
      "UVM-DEP-008", "UVM-FAC-001", "UVM-FAC-002", "UVM-FAC-003", "UVM-FAC-004", "UVM-FAC-005",
      "UVM-FAC-006", "UVM-FAC-007", "UVM-FAC-008", "UVM-NAM-001", "UVM-NAM-002", "UVM-NAM-003",
      "UVM-NAM-004", "UVM-NAM-005", "UVM-OBJ-001", "UVM-OBJ-002", "UVM-OBJ-003", "UVM-OBJ-004",
      "UVM-OBJ-005", "UVM-OBJ-006", "UVM-PHS-001", "UVM-PHS-002", "UVM-PHS-003", "UVM-PHS-005",
      "UVM-PHS-006", "UVM-PHS-007", "UVM-PHS-008", "UVM-PHS-009", "UVM-PHS-010", "UVM-PHS-011",
      "UVM-PHS-012", "UVM-PHS-013", "UVM-PRT-001", "UVM-PRT-002", "UVM-RAL-001", "UVM-RAL-002",
      "UVM-RAL-003", "UVM-RAL-004", "UVM-RAL-005", "UVM-RAL-006", "UVM-RAL-007", "UVM-RAL-008",
      "UVM-RAL-009", "UVM-RAL-010", "UVM-SEQ-001", "UVM-SEQ-002", "UVM-SEQ-003", "UVM-SEQ-004",
      "UVM-SEQ-005", "UVM-SEQ-006", "UVM-SEQ-007", "UVM-SEQ-008", "UVM-SEQ-009", "UVM-SEQ-010",
      "UVM-SEQ-011", "UVM-SEQ-012", "UVM-SEQ-013", "UVM-SEQ-014", "UVM-SEQ-015", "UVM-SEQ-016",
      "UVM-SEQ-017", "UVM-SEQ-018", "UVM-SEQ-019", "UVM-SEQ-020", "UVM-SEQ-021", "UVM-TLM-001",
      "UVM-TLM-002", "UVM-TLM-003", "UVM-TLM-004", "UVM-TLM-005", "UVM-TLM-007", "UVM-TLM-008",
      "UVM-TLM-009", "UVM-TLM-010", "UVM-TLM-011", "UVM-TLM-012",
  };
}

}  // namespace sv::lint
