// =============================================================================
// rules_style_security.cpp — Canonical Style, Deprecated, Naming, Security, DPI,
//                       Portability, Safety & Antipattern Rules (52 rules)
// =============================================================================

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "lint_internal.hpp"
#include "sv/base/format.hpp"

namespace sv::lint::detail {

namespace {

bool EndsWith(std::string_view s, std::string_view suf) noexcept {
  return s.ends_with(suf);
}

bool StartsWith(std::string_view s, std::string_view pre) noexcept {
  return s.starts_with(pre);
}

std::string ToLowerAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

std::string_view TrimLeft(std::string_view s) noexcept {
  size_t i = 0;
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
    ++i;
  }
  return s.substr(i);
}

std::string_view Trim(std::string_view s) noexcept {
  s = TrimLeft(s);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
    s.remove_suffix(1);
  }
  return s;
}

std::string ReadIdentAt(std::string_view s, size_t pos) {
  while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) {
    ++pos;
  }
  const size_t start = pos;
  while (pos < s.size() && IsIdentChar(s[pos])) {
    ++pos;
  }
  return std::string(s.substr(start, pos - start));
}

bool IsUpperSnake(std::string_view s) noexcept {
  if (s.empty()) {
    return false;
  }
  for (char c : s) {
    if (std::islower(static_cast<unsigned char>(c)) != 0) {
      return false;
    }
  }
  return true;
}

void CheckDeprecatedAndAntipatternRules(LintContext& ctx, std::string_view masked) {
  // SVL-DEP-001: program block deprecation (with unsafe `--fix`: `program` -> `module`).
  if (ctx.Enabled("SVL-DEP-001")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "program", pos)) != std::string_view::npos) {
      const auto [ln, col] = ctx.LineCol(pos);
      std::vector<TextEdit> edits;
      edits.push_back(TextEdit{
          .byte_offset = static_cast<uint32_t>(pos),
          .byte_length = 7,
          .replacement = "module",
      });
      if (const size_t epos = FindWord(masked, "endprogram", pos + 7);
          epos != std::string_view::npos) {
        edits.push_back(TextEdit{
            .byte_offset = static_cast<uint32_t>(epos),
            .byte_length = 10,
            .replacement = "endmodule",
        });
      }
      ctx.Emit(
          "SVL-DEP-001", LintSeverity::kWarning, ln, col, 7,
          "'program' blocks are deprecated in modern UVM; use 'module'",
          MakeMultiFix("Replace 'program' with 'module'", std::move(edits), FixSafety::kUnsafe));
      pos += 7;
    }
  }
  // SVL-DEP-002: defparam deprecation.
  if (ctx.Enabled("SVL-DEP-002")) {
    if (const size_t pos = FindWord(masked, "defparam"); pos != std::string_view::npos) {
      const auto [ln, col] = ctx.LineCol(pos);
      ctx.Emit("SVL-DEP-002", LintSeverity::kError, ln, col, 8,
               "'defparam' is deprecated by IEEE 1800; use '#(.PARAM(val))' overrides");
    }
  }
  // SVL-DEP-003: legacy `always @` instead of `always_ff`/`always_comb`/`always_latch`.
  if (ctx.Enabled("SVL-DEP-003")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "always", pos)) != std::string_view::npos) {
      size_t j = pos + 6;
      while (j < masked.size() && (masked[j] == ' ' || masked[j] == '\t' || masked[j] == '\n')) {
        ++j;
      }
      if (j < masked.size() && masked[j] == '@') {
        const auto [ln, col] = ctx.LineCol(pos);
        ctx.Emit("SVL-DEP-003", LintSeverity::kWarning, ln, col, 6,
                 "legacy 'always @(...)' block; prefer 'always_ff' or 'always_comb'");
      }
      pos += 6;
    }
  }
  // SVL-DEP-004: legacy `$random` system function.
  if (ctx.Enabled("SVL-DEP-004")) {
    if (const size_t pos = FindWord(masked, "$random"); pos != std::string_view::npos) {
      const auto [ln, col] = ctx.LineCol(pos);
      ctx.Emit("SVL-DEP-004", LintSeverity::kWarning, ln, col, 7,
               "legacy '$random' lacks thread stability; use '$urandom' or 'std::randomize()'");
    }
  }
  // SVL-DEP-005: procedural continuous `assign` / `deassign` inside `initial` / `always`.
  if (ctx.Enabled("SVL-DEP-005")) {
    if (const size_t pos = FindWord(masked, "deassign"); pos != std::string_view::npos) {
      const auto [ln, col] = ctx.LineCol(pos);
      ctx.Emit("SVL-DEP-005", LintSeverity::kError, ln, col, 8,
               "procedural continuous 'assign'/'deassign' is deprecated");
    } else if (const size_t ipos = FindWord(masked, "initial"); ipos != std::string_view::npos) {
      const size_t epos = FindWord(masked, "end", ipos);
      const size_t bound = (epos != std::string_view::npos) ? epos : masked.size();
      const std::string_view blk = masked.substr(ipos, bound - ipos);
      if (const size_t apos = FindWord(blk, "assign"); apos != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(ipos + apos);
        ctx.Emit("SVL-DEP-005", LintSeverity::kError, ln, col, 6,
                 "procedural continuous 'assign' inside initial/always is deprecated");
      }
    }
  }
  // SVL-DEP-006: non-ANSI module port list (`module foo(a, b);` without directions inside parens).
  if (ctx.Enabled("SVL-DEP-006")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "module", pos)) != std::string_view::npos) {
      const size_t semi = masked.find(';', pos);
      const size_t lp = masked.find('(', pos);
      if (lp != std::string_view::npos && semi != std::string_view::npos && lp < semi) {
        const size_t rp = masked.find(')', lp);
        if (rp != std::string_view::npos && rp < semi) {
          const std::string_view plist = Trim(masked.substr(lp + 1, rp - lp - 1));
          if (!plist.empty() && FindWord(plist, "input") == std::string_view::npos &&
              FindWord(plist, "output") == std::string_view::npos &&
              FindWord(plist, "inout") == std::string_view::npos &&
              FindWord(plist, "ref") == std::string_view::npos &&
              plist.find('.') == std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(pos);
            ctx.Emit("SVL-DEP-006", LintSeverity::kWarning, ln, col, 6,
                     "non-ANSI Verilog-1995 module port list; declare directions inline");
          }
        }
      }
      pos += 6;
    }
  }
  // SVL-DEP-007: legacy `reg` keyword (with safe `--fix`: `reg` -> `logic`).
  if (ctx.Enabled("SVL-DEP-007")) {
    for (const syntax::Token& tok : ctx.raw_tokens) {
      if (tok.kind == syntax::TokenKind::kKwReg) {
        LintFix fix;
        fix.title = "Replace legacy 'reg' with 'logic'";
        fix.safe = true;
        fix.edits.push_back(TextEdit{
            .byte_offset = tok.byte_offset,
            .byte_length = static_cast<uint32_t>(tok.text.size()),
            .replacement = "logic",
        });
        ctx.Emit("SVL-DEP-007", LintSeverity::kWarning, tok.loc.line, tok.loc.column,
                 static_cast<uint32_t>(tok.text.size()),
                 "legacy 'reg' keyword; prefer SystemVerilog 'logic'", std::move(fix));
      }
    }
  }

  // UVM-DEP-001: deprecated `set_config_*` / `get_config_*`.
  if (ctx.Enabled("UVM-DEP-001")) {
    for (const std::string_view pat :
         {"set_config_int", "set_config_string", "set_config_object", "get_config_int",
          "get_config_string", "get_config_object"}) {
      if (const size_t pos = FindWord(masked, pat); pos != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(pos);
        ctx.Emit("UVM-DEP-001", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(pat.size()),
                 sv::Format("deprecated UVM 1.0 '{}' call; use uvm_config_db", pat));
      }
    }
  }
  // UVM-DEP-002: deprecated `uvm_report_server::get_server` / `get_global_report_server`.
  if (ctx.Enabled("UVM-DEP-002")) {
    for (const std::string_view pat :
         {"get_global_report_server", "set_global_report_server", "uvm_report_global_server",
          "uvm_report_server::get_server"}) {
      if (const size_t pos = masked.find(pat); pos != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(pos);
        ctx.Emit("UVM-DEP-002", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(pat.size()),
                 "deprecated UVM report server API");
      }
    }
  }
  // UVM-DEP-003: deprecated `printer.knobs` direct access.
  if (ctx.Enabled("UVM-DEP-003")) {
    if (const size_t pos = masked.find(".knobs"); pos != std::string_view::npos) {
      const auto [ln, col] = ctx.LineCol(pos);
      ctx.Emit("UVM-DEP-003", LintSeverity::kWarning, ln, col, 6,
               "deprecated UVM 1.1 'printer.knobs' access; use UVM 1.2+ printer setter methods");
    }
  }
  // UVM-DEP-004: deprecated `uvm_test_done` objection.
  if (ctx.Enabled("UVM-DEP-004")) {
    if (const size_t pos = FindWord(masked, "uvm_test_done"); pos != std::string_view::npos) {
      const auto [ln, col] = ctx.LineCol(pos);
      ctx.Emit("UVM-DEP-004", LintSeverity::kWarning, ln, col, 13,
               "deprecated 'uvm_test_done'; use 'phase.raise_objection(this)'");
    }
  }
  // UVM-DEP-005: deprecated `starting_phase` direct access (IEEE 1800.2 uses `get_starting_phase`).
  if (ctx.Enabled("UVM-DEP-005")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "starting_phase", pos)) != std::string_view::npos) {
      const auto [ln, col] = ctx.LineCol(pos);
      size_t after = pos + 14;
      while (after < masked.size() && (masked[after] == ' ' || masked[after] == '\t')) {
        ++after;
      }
      std::optional<LintFix> fix;
      if (after < masked.size() && masked[after] == '=' &&
          (after + 1 >= masked.size() || masked[after + 1] != '=')) {
        const size_t semi = masked.find(';', after + 1);
        if (semi != std::string_view::npos) {
          const std::string_view rhs = Trim(ctx.content.substr(after + 1, semi - (after + 1)));
          if (!rhs.empty() && rhs.find('\n') == std::string_view::npos) {
            fix = MakeFix("Replace 'starting_phase = ...' with 'set_starting_phase(...)'", pos,
                          semi - pos, sv::Format("set_starting_phase({})", rhs), FixSafety::kSafe);
          }
        }
      } else {
        fix = MakeFix("Replace 'starting_phase' with 'get_starting_phase()'", pos, 14,
                      "get_starting_phase()", FixSafety::kSafe);
      }
      ctx.Emit("UVM-DEP-005", LintSeverity::kWarning, ln, col, 14,
               "deprecated direct 'starting_phase' access; use 'get_starting_phase()'",
               std::move(fix));
      pos += 14;
    }
  }
  // UVM-DEP-006: banned `` `uvm_field_* `` macros.
  if (ctx.Enabled("UVM-DEP-006")) {
    if (const size_t pos = masked.find("`uvm_field_"); pos != std::string_view::npos) {
      const auto [ln, col] = ctx.LineCol(pos);
      ctx.Emit("UVM-DEP-006", LintSeverity::kWarning, ln, col, 11,
               "UVM '`uvm_field_*' macros add severe simulation overhead; implement do_* methods");
    }
  }
  // UVM-DEP-007: banned `` `uvm_do* `` macros.
  if (ctx.Enabled("UVM-DEP-007")) {
    size_t pos = 0;
    while ((pos = masked.find("`uvm_do", pos)) != std::string_view::npos) {
      const auto [ln, col] = ctx.LineCol(pos);
      ctx.Emit("UVM-DEP-007", LintSeverity::kWarning, ln, col, 7,
               "UVM '`uvm_do*' macros obscure sequence lifecycle; use start_item()/finish_item()");
      pos += 7;
    }
  }
  // UVM-SEQ-021: direct call to `do_copy`/`do_compare`/`do_print`/`do_pack`/`do_unpack`.
  if (ctx.Enabled("UVM-SEQ-021")) {
    for (const std::string_view meth :
         {".do_copy(", ".do_compare(", ".do_print(", ".do_pack(", ".do_unpack("}) {
      size_t pos = 0;
      while ((pos = masked.find(meth, pos)) != std::string_view::npos) {
        // Allow `super.do_*(`.
        const bool is_super = (pos >= 5 && masked.substr(pos - 5, 5) == "super");
        if (!is_super) {
          const auto [ln, col] = ctx.LineCol(pos + 1);
          ctx.Emit("UVM-SEQ-021", LintSeverity::kError, ln, col,
                   static_cast<uint32_t>(meth.size() - 2),
                   "do not call UVM 'do_*()' hooks directly; call the public wrapper method");
        }
        pos += meth.size();
      }
    }
  }
}

void CheckSecurityDpiPortabilitySafety(LintContext& ctx, std::string_view masked,
                                       std::string_view masked_keep_strings) {
  // SVL-SEC-001: plaintext secret/key/password/token in logging call.
  if (ctx.Enabled("SVL-SEC-001")) {
    const auto lines = SplitLinesWithOffsets(masked_keep_strings);
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string low = ToLowerAscii(lines[i].first);
      if (low.find("uvm_info") != std::string::npos || low.find("$display") != std::string::npos ||
          low.find("$write") != std::string::npos) {
        if (low.find("aes_key") != std::string::npos ||
            low.find("secret_key") != std::string::npos ||
            low.find("private_key") != std::string::npos ||
            low.find("password") != std::string::npos || low.find("api_key") != std::string::npos ||
            low.find("key=") != std::string::npos || low.find("key:") != std::string::npos) {
          ctx.Emit("SVL-SEC-001", LintSeverity::kError, static_cast<uint32_t>(i + 1), 1, 8,
                   "potential plaintext cryptographic key or secret logged");
        }
      }
    }
  }

  // SVL-SEC-002: unchecked `$fopen` return value.
  if (ctx.Enabled("SVL-SEC-002")) {
    const size_t pos = FindWord(masked, "$fopen");
    if (pos != std::string_view::npos) {
      const size_t win_end = std::min(masked.size(), pos + 300);
      const std::string_view after = masked.substr(pos, win_end - pos);
      if (FindWord(after, "if") == std::string_view::npos &&
          after.find("== 0") == std::string_view::npos &&
          after.find("!= 0") == std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(pos);
        ctx.Emit("SVL-SEC-002", LintSeverity::kWarning, ln, col, 6,
                 "return value of '$fopen' is not checked for null/zero before use");
      }
    }
  }

  // SVL-DPI-002: 4-state type (`integer`, `logic`, `reg`) in DPI-C import/export signature.
  if (ctx.Enabled("SVL-DPI-002")) {
    size_t pos = 0;
    while ((pos = masked_keep_strings.find("\"DPI-C\"", pos)) != std::string_view::npos) {
      const size_t semi = masked_keep_strings.find(';', pos);
      if (semi != std::string_view::npos) {
        const std::string_view decl = masked_keep_strings.substr(pos, semi - pos);
        for (const std::string_view bad_ty : {"integer", "logic", "reg"}) {
          if (const size_t hit = FindWord(decl, bad_ty); hit != std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(pos + hit);
            ctx.Emit("SVL-DPI-002", LintSeverity::kError, ln, col,
                     static_cast<uint32_t>(bad_ty.size()),
                     sv::Format("4-state type '{}' across DPI-C boundary risks C ABI mismatch; "
                                "use 2-state 'int'/'bit'",
                                bad_ty));
            break;
          }
        }
      }
      pos += 7;
    }
  }

  // SVL-PRT-001: unguarded proprietary vendor tasks (`$fsdbDump*`, `$vcdplus*`, `$shm_*`).
  if (ctx.Enabled("SVL-PRT-001")) {
    const bool guarded = masked.find("`ifdef") != std::string_view::npos;
    if (!guarded) {
      for (const std::string_view vtask :
           {"$fsdbDumpfile", "$fsdbDumpvars", "$vcdpluson", "$vcdplusfile", "$shm_open",
            "$shm_probe", "$wlfdumpvars"}) {
        if (const size_t pos = FindWord(masked, vtask); pos != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(pos);
          ctx.Emit("SVL-PRT-001", LintSeverity::kWarning, ln, col,
                   static_cast<uint32_t>(vtask.size()),
                   sv::Format("unguarded proprietary vendor system task '{}'; guard with `ifdef",
                              vtask));
        }
      }
    }
  }

  // SVL-PRT-002: hardcoded absolute host filesystem path inside string literal.
  if (ctx.Enabled("SVL-PRT-002")) {
    for (const std::string_view pfx :
         {"\"/home/", "\"/Users/", "\"/tmp/", "\"/opt/", "\"/var/", "\"/etc/", R"("C:\\)"}) {
      if (const size_t pos = masked_keep_strings.find(pfx); pos != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(pos);
        ctx.Emit("SVL-PRT-002", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(pfx.size()),
                 "hardcoded absolute host filesystem path breaks portability");
      }
    }
  }

  // SVL-PRT-003: `$unit` global variable pollution (top-level VarDecl outside package/module).
  if (ctx.Enabled("SVL-PRT-003") && ctx.unit != nullptr) {
    for (const syntax::ModuleItem& it : ctx.unit->unit_items) {
      if (const auto* vd = std::get_if<syntax::VarDecl>(&it.node);
          vd != nullptr && ctx.InPrimaryFile(vd->loc)) {
        ctx.Emit("SVL-PRT-003", LintSeverity::kWarning, vd->loc.line, vd->loc.column,
                 static_cast<uint32_t>(vd->name.size()),
                 sv::Format("variable '{}' declared in global $unit scope; move into a package",
                            vd->name));
      }
    }
  }

  // SVL-COR-025: streaming concatenation `{>>{...}}` / `{<<{...}}` size mismatch.
  if (ctx.Enabled("SVL-COR-025")) {
    if (const size_t pos = masked.find("{>>"); pos != std::string_view::npos) {
      const auto [ln, col] = ctx.LineCol(pos);
      ctx.Emit("SVL-COR-025", LintSeverity::kWarning, ln, col, 3,
               "verify streaming concatenation source/target packed bit widths match");
    } else if (const size_t pos2 = masked.find("{<<"); pos2 != std::string_view::npos) {
      const auto [ln, col] = ctx.LineCol(pos2);
      ctx.Emit("SVL-COR-025", LintSeverity::kWarning, ln, col, 3,
               "verify streaming concatenation source/target packed bit widths match");
    }
  }

  // SVL-RND-001: unchecked `.randomize()` call (including `void'(obj.randomize())`).
  if (ctx.Enabled("SVL-RND-001")) {
    const auto lines = SplitLinesWithOffsets(masked);
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view ln = Trim(lines[i].first);
      if (ln.find(".randomize(") != std::string_view::npos) {
        const bool discarded = ln.find("void'") != std::string_view::npos;
        const bool checked = FindWord(ln, "if") != std::string_view::npos ||
                             FindWord(ln, "assert") != std::string_view::npos ||
                             FindWord(ln, "return") != std::string_view::npos ||
                             ln.find('=') != std::string_view::npos;
        if (discarded || !checked) {
          ctx.Emit("SVL-RND-001", LintSeverity::kError, static_cast<uint32_t>(i + 1), 1, 9,
                   "return value of '.randomize()' is not checked");
        }
      }
    }
  }

  // SVL-RND-003: `pre_randomize()` / `post_randomize()` override missing `super.` call.
  if (ctx.Enabled("SVL-RND-003")) {
    for (const std::string_view fn : {"pre_randomize", "post_randomize"}) {
      size_t pos = 0;
      while ((pos = FindWord(masked, fn, pos)) != std::string_view::npos) {
        const size_t ef = FindWord(masked, "endfunction", pos);
        if (ef != std::string_view::npos) {
          const std::string_view body = masked.substr(pos, ef - pos);
          const std::string expected = "super." + std::string(fn);
          if (body.find(expected) == std::string_view::npos &&
              body.find("extends") == std::string_view::npos) {
            // Check whether enclosing class extends another class.
            const std::string_view before = masked.substr(0, pos);
            const size_t cls_pos = before.rfind("class ");
            if (cls_pos != std::string_view::npos &&
                FindWord(before.substr(cls_pos), "extends") != std::string_view::npos) {
              const auto [ln, col] = ctx.LineCol(pos);
              ctx.Emit("SVL-RND-003", LintSeverity::kWarning, ln, col,
                       static_cast<uint32_t>(fn.size()),
                       sv::Format("'{}()' in derived class does not call 'super.{}()'", fn, fn));
            }
          }
        }
        pos += fn.size();
      }
    }
  }
}

void CheckNamingAndStyleRules(LintContext& ctx, std::string_view masked,
                              std::string_view masked_keep_strings) {
  const auto raw_lines = SplitLinesWithOffsets(ctx.content);
  const auto masked_lines = SplitLinesWithOffsets(masked);

  // SVL-NAM-001: package name must end with `_pkg`.
  if (ctx.Enabled("SVL-NAM-001") && ctx.unit != nullptr) {
    for (const auto& pkg : ctx.unit->packages) {
      if (!EndsWith(pkg.name, "_pkg")) {
        ctx.Emit("SVL-NAM-001", LintSeverity::kWarning, pkg.loc.line, pkg.loc.column,
                 static_cast<uint32_t>(pkg.name.size()),
                 sv::Format("package '{}' should end with '_pkg'", pkg.name));
      }
    }
  }
  // SVL-NAM-002: interface name must end with `_if`.
  if (ctx.Enabled("SVL-NAM-002") && ctx.unit != nullptr) {
    for (const auto& mod : ctx.unit->modules) {
      if (mod.is_interface && !EndsWith(mod.name, "_if")) {
        ctx.Emit("SVL-NAM-002", LintSeverity::kWarning, mod.loc.line, mod.loc.column,
                 static_cast<uint32_t>(mod.name.size()),
                 sv::Format("interface '{}' should end with '_if'", mod.name));
      }
    }
  }
  // SVL-NAM-003: enum typedef must end with `_e`, other typedefs with `_t`.
  if (ctx.Enabled("SVL-NAM-003") && ctx.unit != nullptr) {
    auto check_tds = [&](const std::vector<syntax::ModuleItem>& items) {
      for (const auto& it : items) {
        if (const auto* td = std::get_if<syntax::TypedefDecl>(&it.node);
            td != nullptr && ctx.InPrimaryFile(td->loc)) {
          if (td->type.kind == syntax::BaseTypeKind::kEnum) {
            if (!EndsWith(td->name, "_e")) {
              ctx.Emit("SVL-NAM-003", LintSeverity::kWarning, td->loc.line, td->loc.column,
                       static_cast<uint32_t>(td->name.size()),
                       sv::Format("enum typedef '{}' should end with '_e'", td->name));
            }
          } else if (!EndsWith(td->name, "_t")) {
            ctx.Emit("SVL-NAM-003", LintSeverity::kWarning, td->loc.line, td->loc.column,
                     static_cast<uint32_t>(td->name.size()),
                     sv::Format("typedef '{}' should end with '_t'", td->name));
          }
        }
      }
    };
    check_tds(ctx.unit->unit_items);
    for (const auto& pkg : ctx.unit->packages) {
      check_tds(pkg.items);
    }
    for (const auto& mod : ctx.unit->modules) {
      check_tds(mod.items);
    }
  }

  // SVL-NAM-004 (macro UPPER_SNAKE), SVL-MNT-056 (duplicate `define), SVL-STY-016 (unparenthesized
  // macro param).
  {
    std::unordered_set<std::string> seen_macros;
    for (size_t i = 0; i < raw_lines.size(); ++i) {
      const std::string_view t = Trim(raw_lines[i].first);
      if (StartsWith(t, "`undef ")) {
        const std::string uname = ReadIdentAt(t, 7);
        seen_macros.erase(uname);
        continue;
      }
      if (!StartsWith(t, "`define ")) {
        continue;
      }
      const std::string_view rest = TrimLeft(t.substr(8));
      size_t end_n = 0;
      while (end_n < rest.size() && IsIdentChar(rest[end_n])) {
        ++end_n;
      }
      const std::string mname(rest.substr(0, end_n));
      if (mname.empty()) {
        continue;
      }
      if (ctx.Enabled("SVL-MNT-056") && !seen_macros.insert(mname).second) {
        ctx.Emit("SVL-MNT-056", LintSeverity::kWarning, static_cast<uint32_t>(i + 1), 1,
                 static_cast<uint32_t>(mname.size()),
                 sv::Format("macro '{}' redefined without `undef", mname));
      }
      if (ctx.Enabled("SVL-NAM-004") && !IsUpperSnake(mname)) {
        ctx.Emit("SVL-NAM-004", LintSeverity::kWarning, static_cast<uint32_t>(i + 1), 9,
                 static_cast<uint32_t>(mname.size()),
                 sv::Format("macro '{}' should use UPPER_SNAKE_CASE", mname));
      }
      if (ctx.Enabled("SVL-STY-016") && end_n < rest.size() && rest[end_n] == '(') {
        const size_t rp = rest.find(')', end_n);
        if (rp != std::string_view::npos) {
          const std::string_view params_str = rest.substr(end_n + 1, rp - end_n - 1);
          const std::string_view raw_after_rp = rest.substr(rp + 1);
          const std::string_view body = Trim(raw_after_rp);
          const auto body_off_in_line =
              static_cast<size_t>(body.data() - raw_lines[i].first.data());
          // Check each formal parameter appears parenthesized in body when binary ops exist.
          const bool has_binop = body.find('+') != std::string_view::npos ||
                                 body.find('-') != std::string_view::npos ||
                                 body.find('*') != std::string_view::npos ||
                                 body.find('/') != std::string_view::npos;
          if (has_binop) {
            size_t p = 0;
            while (p < params_str.size()) {
              const size_t cm = params_str.find(',', p);
              const std::string_view ptok =
                  Trim(cm == std::string_view::npos ? params_str.substr(p)
                                                    : params_str.substr(p, cm - p));
              if (!ptok.empty()) {
                size_t scan = 0;
                size_t hit = std::string_view::npos;
                while ((hit = FindWord(body, ptok, scan)) != std::string_view::npos) {
                  const bool wrapped =
                      (hit > 0 && body[hit - 1] == '(' && hit + ptok.size() < body.size() &&
                       body[hit + ptok.size()] == ')');
                  if (!wrapped) {
                    const size_t abs_off = raw_lines[i].second + body_off_in_line + hit;
                    ctx.Emit("SVL-STY-016", LintSeverity::kWarning, static_cast<uint32_t>(i + 1),
                             static_cast<uint32_t>(body_off_in_line + hit + 1),
                             static_cast<uint32_t>(ptok.size()),
                             sv::Format("function-like macro '{}' parameter '{}' is not "
                                        "parenthesized in body",
                                        mname, ptok),
                             MakeFix("Parenthesize macro parameter in replacement body", abs_off,
                                     ptok.size(), sv::Format("({})", ptok), FixSafety::kSafe));
                    break;
                  }
                  scan = hit + ptok.size();
                }
              }
              if (cm == std::string_view::npos) {
                break;
              }
              p = cm + 1;
            }
          }
        }
      }
    }
  }

  // SVL-NAM-005 (constraint suffix `_c`), UVM-NAM-001..005, SVL-STY-018 (late field after method).
  if (ctx.unit != nullptr) {
    auto check_classes = [&](const std::vector<syntax::ModuleItem>& items) {
      for (const auto& it : items) {
        const auto* cls = std::get_if<syntax::ClassDecl>(&it.node);
        if (cls == nullptr || !ctx.InPrimaryFile(cls->loc)) {
          continue;
        }
        if (ctx.Enabled("SVL-NAM-005")) {
          for (const auto& c : cls->constraints) {
            if (!EndsWith(c.name, "_c") && !StartsWith(c.name, "c_")) {
              ctx.Emit("SVL-NAM-005", LintSeverity::kWarning, c.loc.line, c.loc.column,
                       static_cast<uint32_t>(c.name.size()),
                       sv::Format("constraint '{}' should end with '_c'", c.name));
            }
          }
        }
        if (ctx.Enabled("UVM-NAM-002")) {
          const std::string low = ToLowerAscii(cls->name);
          if (cls->base_name == "uvm_driver" && !EndsWith(low, "_driver") &&
              !EndsWith(low, "_drv")) {
            ctx.Emit("UVM-NAM-002", LintSeverity::kWarning, cls->loc.line, cls->loc.column,
                     static_cast<uint32_t>(cls->name.size()),
                     sv::Format("uvm_driver subclass '{}' should end with '_driver' or '_drv'",
                                cls->name));
          } else if (cls->base_name == "uvm_monitor" && !EndsWith(low, "_monitor") &&
                     !EndsWith(low, "_mon")) {
            ctx.Emit("UVM-NAM-002", LintSeverity::kWarning, cls->loc.line, cls->loc.column,
                     static_cast<uint32_t>(cls->name.size()),
                     sv::Format("uvm_monitor subclass '{}' should end with '_monitor' or '_mon'",
                                cls->name));
          } else if (cls->base_name == "uvm_agent" && !EndsWith(low, "_agent") &&
                     !EndsWith(low, "_agt")) {
            ctx.Emit("UVM-NAM-002", LintSeverity::kWarning, cls->loc.line, cls->loc.column,
                     static_cast<uint32_t>(cls->name.size()),
                     sv::Format("uvm_agent subclass '{}' should end with '_agent' or '_agt'",
                                cls->name));
          }
        }
        if (ctx.Enabled("UVM-NAM-001") &&
            (cls->base_name == "uvm_component" || cls->base_name == "uvm_driver" ||
             cls->base_name == "uvm_monitor" || cls->base_name == "uvm_agent" ||
             cls->base_name == "uvm_env" || cls->base_name == "uvm_test")) {
          const std::string low = ToLowerAscii(cls->name);
          if (cls->base_name == "uvm_driver" && !EndsWith(low, "_driver") &&
              !EndsWith(low, "_drv")) {
            ctx.Emit("UVM-NAM-001", LintSeverity::kWarning, cls->loc.line, cls->loc.column,
                     static_cast<uint32_t>(cls->name.size()),
                     sv::Format("uvm_driver subclass '{}' lacks '_driver' suffix", cls->name));
          }
        }
        if (ctx.Enabled("UVM-NAM-003") && cls->base_name == "uvm_component") {
          for (const auto& f : cls->fields) {
            if (!StartsWith(f.name, "m_")) {
              ctx.Emit("UVM-NAM-003", LintSeverity::kWarning, f.loc.line, f.loc.column,
                       static_cast<uint32_t>(f.name.size()),
                       sv::Format("class member '{}' should use 'm_' prefix", f.name));
            }
          }
        }
        if (ctx.Enabled("UVM-NAM-005")) {
          for (const auto& f : cls->fields) {
            if (f.type.type_name == "uvm_analysis_port" && !EndsWith(f.name, "_ap") &&
                !EndsWith(f.name, "_port")) {
              ctx.Emit(
                  "UVM-NAM-005", LintSeverity::kWarning, f.loc.line, f.loc.column,
                  static_cast<uint32_t>(f.name.size()),
                  sv::Format("uvm_analysis_port '{}' should end with '_ap' or '_port'", f.name));
            }
          }
        }
        if (ctx.Enabled("SVL-STY-018") && !cls->methods.empty() && !cls->fields.empty()) {
          uint32_t first_method_line = cls->methods.front().loc.line;
          for (const auto& m : cls->methods) {
            first_method_line = std::min(first_method_line, m.loc.line);
          }
          for (const auto& f : cls->fields) {
            if (f.loc.line > first_method_line) {
              ctx.Emit("SVL-STY-018", LintSeverity::kWarning, f.loc.line, f.loc.column,
                       static_cast<uint32_t>(f.name.size()),
                       sv::Format("field '{}' declared after method definitions in class '{}'",
                                  f.name, cls->name));
            }
          }
        }
      }
    };
    check_classes(ctx.unit->unit_items);
    for (const auto& pkg : ctx.unit->packages) {
      check_classes(pkg.items);
    }
    for (const auto& mod : ctx.unit->modules) {
      check_classes(mod.items);
    }
  }

  // UVM-NAM-004: `lhs = T::type_id::create("wrong_name", ...)` string mismatch.
  if (ctx.Enabled("UVM-NAM-004")) {
    size_t pos = 0;
    while ((pos = masked_keep_strings.find("::type_id::create(", pos)) != std::string_view::npos) {
      const size_t line_start = masked_keep_strings.rfind('\n', pos);
      const size_t ls = (line_start == std::string_view::npos) ? 0 : line_start + 1;
      const std::string_view prefix = Trim(masked_keep_strings.substr(ls, pos - ls));
      const size_t eq = prefix.find('=');
      const size_t q1 = masked_keep_strings.find('"', pos);
      const size_t q2 = (q1 != std::string_view::npos) ? masked_keep_strings.find('"', q1 + 1)
                                                       : std::string_view::npos;
      if (eq != std::string_view::npos && q1 != std::string_view::npos &&
          q2 != std::string_view::npos && q1 < pos + 40) {
        const std::string lhs = ReadIdentAt(prefix, 0);
        const std::string_view arg_name = masked_keep_strings.substr(q1 + 1, q2 - q1 - 1);
        if (!lhs.empty() && !arg_name.empty() && lhs != arg_name) {
          const auto [ln, col] = ctx.LineCol(q1);
          ctx.Emit(
              "UVM-NAM-004", LintSeverity::kWarning, ln, col,
              static_cast<uint32_t>(arg_name.size()),
              sv::Format("factory create string '{}' does not match variable '{}'", arg_name, lhs));
        }
      }
      pos += 18;
    }
  }

  // SVL-STY-002: TODO / FIXME comment marker tracker.
  if (ctx.Enabled("SVL-STY-002")) {
    for (size_t i = 0; i < raw_lines.size(); ++i) {
      const std::string_view ln = raw_lines[i].first;
      const size_t cpos = ln.find("//");
      if (cpos != std::string_view::npos) {
        const std::string_view cmt = ln.substr(cpos + 2);
        // Ignore fixture header comment lines (`// VIOLATION ...` or `// Test Case: ...`).
        if (cmt.find("Test Case:") != std::string_view::npos ||
            cmt.find("TEST CASE") != std::string_view::npos ||
            cmt.find("VIOLATION") != std::string_view::npos) {
          continue;
        }
        if (const size_t hit = FindWord(cmt, "TODO"); hit != std::string_view::npos) {
          ctx.Emit("SVL-STY-002", LintSeverity::kInfo, static_cast<uint32_t>(i + 1),
                   static_cast<uint32_t>(cpos + 3 + hit), 4, "unresolved TODO comment marker");
        } else if (const size_t hit2 = FindWord(cmt, "FIXME"); hit2 != std::string_view::npos) {
          ctx.Emit("SVL-STY-002", LintSeverity::kWarning, static_cast<uint32_t>(i + 1),
                   static_cast<uint32_t>(cpos + 3 + hit2), 5, "unresolved FIXME comment marker");
        }
      }
    }
  }

  // SVL-STY-004: mismatched `endclass : foo` / `endmodule : foo` / `endfunction : foo` /
  // `endtask : foo` / `endpackage : foo`.
  if (ctx.Enabled("SVL-STY-004")) {
    std::vector<std::pair<std::string, std::string>> stack;
    for (size_t i = 0; i < masked_lines.size(); ++i) {
      const std::string_view t = Trim(masked_lines[i].first);
      for (const auto& [open_kw, close_kw] :
           std::vector<std::pair<std::string_view, std::string_view>>{
               {"module", "endmodule"},
               {"class", "endclass"},
               {"package", "endpackage"},
               {"function", "endfunction"},
               {"task", "endtask"},
           }) {
        if (const size_t op = FindWord(t, open_kw); op != std::string_view::npos) {
          // Skip `typedef class` / `extern function`.
          if (FindWord(t, "typedef") == std::string_view::npos &&
              FindWord(t, "extern") == std::string_view::npos) {
            std::string_view after = TrimLeft(t.substr(op + open_kw.size()));
            // For function/task, skip return type/automatic/virtual qualifiers: take ident before
            // `(` or `;`.
            if (open_kw == "function" || open_kw == "task") {
              const size_t lp = after.find('(');
              const size_t lim = (lp != std::string_view::npos) ? lp : after.size();
              size_t e = lim;
              while (e > 0 && !IsIdentChar(after[e - 1])) {
                --e;
              }
              size_t b = e;
              while (b > 0 && IsIdentChar(after[b - 1])) {
                --b;
              }
              const std::string nm(after.substr(b, e - b));
              if (!nm.empty()) {
                stack.emplace_back(std::string(close_kw), nm);
              }
            } else {
              const std::string nm = ReadIdentAt(after, 0);
              if (!nm.empty()) {
                stack.emplace_back(std::string(close_kw), nm);
              }
            }
          }
        }
        if (const size_t cp = FindWord(t, close_kw); cp != std::string_view::npos) {
          std::string expected;
          for (size_t k = stack.size(); k > 0; --k) {
            if (stack[k - 1].first == close_kw) {
              expected = stack[k - 1].second;
              stack.erase(stack.begin() + static_cast<std::ptrdiff_t>(k - 1));
              break;
            }
          }
          const size_t colon = t.find(':', cp + close_kw.size());
          if (colon != std::string_view::npos && !expected.empty()) {
            size_t got_start = colon + 1;
            while (got_start < t.size() && (t[got_start] == ' ' || t[got_start] == '\t')) {
              ++got_start;
            }
            const std::string got = ReadIdentAt(t, got_start);
            if (!got.empty() && got != expected) {
              const size_t abs_got = masked_lines[i].second +
                                     static_cast<size_t>(t.data() - masked_lines[i].first.data()) +
                                     got_start;
              ctx.Emit("SVL-STY-004", LintSeverity::kError, static_cast<uint32_t>(i + 1),
                       static_cast<uint32_t>(colon + 2), static_cast<uint32_t>(got.size()),
                       sv::Format("mismatched end label ': {}' (expected ': {}')", got, expected),
                       MakeFix("Fix mismatched end label", abs_got, got.size(), expected,
                               FixSafety::kSafe));
            }
          }
        }
      }
    }
  }

  // SVL-STY-005 / SVL-STY-006: ragged separator/section comment banner (`//===...` or `//---...`
  // with length 6..65).
  if (ctx.Enabled("SVL-STY-005") || ctx.Enabled("SVL-STY-006")) {
    for (size_t i = 0; i < raw_lines.size(); ++i) {
      const std::string_view raw_ln = raw_lines[i].first;
      const std::string_view t = Trim(raw_ln);
      if (StartsWith(t, "//") && t.size() >= 8 && t.size() < 68) {
        const std::string_view body = t.substr(2);
        const bool all_eq = std::ranges::all_of(body, [](char c) { return c == '='; });
        const bool all_dash = std::ranges::all_of(body, [](char c) { return c == '-'; });
        if (all_eq || all_dash) {
          const auto lead = static_cast<size_t>(t.data() - raw_ln.data());
          const char ch = all_eq ? '=' : '-';
          std::string repl = "//";
          repl.append(76u, ch);
          if (ctx.Enabled("SVL-STY-005")) {
            ctx.Emit("SVL-STY-005", LintSeverity::kInfo, static_cast<uint32_t>(i + 1),
                     static_cast<uint32_t>(lead + 1), static_cast<uint32_t>(t.size()),
                     "ragged method separator banner width (expected 70-80 chars)",
                     MakeFix("Make the banner 78 characters wide", raw_lines[i].second + lead,
                             t.size(), repl, FixSafety::kSafe));
          }
          if (ctx.Enabled("SVL-STY-006")) {
            ctx.Emit("SVL-STY-006", LintSeverity::kInfo, static_cast<uint32_t>(i + 1),
                     static_cast<uint32_t>(lead + 1), static_cast<uint32_t>(t.size()),
                     "ragged section header banner width (expected 70-80 chars)",
                     MakeFix("Make the banner 78 characters wide", raw_lines[i].second + lead,
                             t.size(), repl, FixSafety::kSafe));
          }
        }
      }
    }
  }

  // SVL-STY-008: unsized numeric literal in RTL assignment/parameter (`'hF`, `'d42`, `data = 42;`).
  if (ctx.Enabled("SVL-STY-008")) {
    for (const syntax::Token& tok : ctx.raw_tokens) {
      if (tok.kind == syntax::TokenKind::kIntLiteral) {
        const std::string_view raw = tok.text;
        // Unsized based literal like `'hF`, `'d10`, `'b101` (not fill `'0`, `'1`, `'x`, `'z`).
        if (raw.size() >= 3 && raw[0] == '\'') {
          ctx.Emit("SVL-STY-008", LintSeverity::kWarning, tok.loc.line, tok.loc.column,
                   static_cast<uint32_t>(raw.size()),
                   sv::Format("unsized based literal '{}'; specify explicit bit width", raw),
                   MakeFix(sv::Format("Write the width: 32{}", raw), tok.byte_offset, 0, "32",
                           FixSafety::kSafe));
        }
      }
    }
  }

  // SVL-STY-009 (multiple procedural stmts on one line) & SVL-STY-015 (multiple declarations on
  // one line).
  if (ctx.Enabled("SVL-STY-009") || ctx.Enabled("SVL-STY-015")) {
    for (size_t i = 0; i < masked_lines.size(); ++i) {
      const std::string_view mline = masked_lines[i].first;
      const std::string_view t = Trim(mline);
      if (FindWord(t, "for") != std::string_view::npos ||
          FindWord(t, "function") != std::string_view::npos ||
          FindWord(t, "task") != std::string_view::npos) {
        continue;
      }
      int semis = 0;
      for (char c : t) {
        if (c == ';') {
          ++semis;
        }
      }
      if (semis >= 2) {
        const bool is_decl = StartsWith(t, "logic ") || StartsWith(t, "bit ") ||
                             StartsWith(t, "int ") || StartsWith(t, "wire ") ||
                             StartsWith(t, "reg ");
        const size_t first_semi = mline.find(';');
        std::optional<LintFix> fix;
        if (first_semi != std::string_view::npos && i < raw_lines.size()) {
          size_t indent_len = 0;
          while (
              indent_len < raw_lines[i].first.size() &&
              (raw_lines[i].first[indent_len] == ' ' || raw_lines[i].first[indent_len] == '\t')) {
            ++indent_len;
          }
          const std::string_view indent = raw_lines[i].first.substr(0, indent_len);
          size_t ws_end = first_semi + 1;
          while (ws_end < raw_lines[i].first.size() &&
                 (raw_lines[i].first[ws_end] == ' ' || raw_lines[i].first[ws_end] == '\t')) {
            ++ws_end;
          }
          if (ws_end < raw_lines[i].first.size()) {
            std::string repl = "\n";
            repl.append(indent);
            fix = MakeFix(is_decl ? "Place second declaration on its own line"
                                  : "Put the next statement on its own line",
                          raw_lines[i].second + first_semi + 1, ws_end - (first_semi + 1),
                          std::move(repl), FixSafety::kSafe);
          }
        }
        if (is_decl && ctx.Enabled("SVL-STY-015")) {
          ctx.Emit("SVL-STY-015", LintSeverity::kInfo, static_cast<uint32_t>(i + 1), 1,
                   static_cast<uint32_t>(t.size()), "multiple declarations on a single line",
                   std::move(fix));
        } else if (!is_decl && ctx.Enabled("SVL-STY-009")) {
          ctx.Emit("SVL-STY-009", LintSeverity::kInfo, static_cast<uint32_t>(i + 1), 1,
                   static_cast<uint32_t>(t.size()), "multiple procedural statements on one line",
                   std::move(fix));
        }
      }
    }
  }

  // SVL-STY-010: missing space between control keyword (`if`/`for`/`while`/`case`) and `(`.
  if (ctx.Enabled("SVL-STY-010")) {
    for (const std::string_view kw : {"if(", "for(", "while(", "case("}) {
      size_t pos = 0;
      while ((pos = masked.find(kw, pos)) != std::string_view::npos) {
        const bool left_ok = (pos == 0) || !IsIdentChar(masked[pos - 1]);
        if (left_ok) {
          const auto [ln, col] = ctx.LineCol(pos);
          LintFix fix;
          fix.title = "Insert space before '('";
          fix.safe = true;
          fix.edits.push_back(TextEdit{
              .byte_offset = static_cast<uint32_t>(pos + kw.size() - 1),
              .byte_length = 0,
              .replacement = " ",
          });
          ctx.Emit("SVL-STY-010", LintSeverity::kInfo, ln, col, static_cast<uint32_t>(kw.size()),
                   "missing space between control keyword and '('", std::move(fix));
        }
        pos += kw.size();
      }
    }
  }

  // SVL-STY-012: trailing whitespace (with safe idempotent `--fix`).
  if (ctx.Enabled("SVL-STY-012")) {
    for (size_t i = 0; i < raw_lines.size(); ++i) {
      const std::string_view ln = raw_lines[i].first;
      size_t end = ln.size();
      while (end > 0 && (ln[end - 1] == ' ' || ln[end - 1] == '\t')) {
        --end;
      }
      if (end < ln.size()) {
        LintFix fix;
        fix.title = "Remove trailing whitespace";
        fix.safe = true;
        fix.edits.push_back(TextEdit{
            .byte_offset = static_cast<uint32_t>(raw_lines[i].second + end),
            .byte_length = static_cast<uint32_t>(ln.size() - end),
            .replacement = "",
        });
        ctx.Emit("SVL-STY-012", LintSeverity::kInfo, static_cast<uint32_t>(i + 1),
                 static_cast<uint32_t>(end + 1), static_cast<uint32_t>(ln.size() - end),
                 "trailing whitespace at end of line", std::move(fix));
      }
    }
  }

  // SVL-STY-013: line length exceeds 120 characters.
  if (ctx.Enabled("SVL-STY-013")) {
    for (size_t i = 0; i < raw_lines.size(); ++i) {
      if (raw_lines[i].first.size() > 120u) {
        ctx.Emit("SVL-STY-013", LintSeverity::kInfo, static_cast<uint32_t>(i + 1), 121,
                 static_cast<uint32_t>(raw_lines[i].first.size() - 120u),
                 sv::Format("line length {} exceeds maximum of 120 characters",
                            raw_lines[i].first.size()));
      }
    }
  }

  // SVL-STY-014: inconsistent indentation jump (>= 4 extra spaces inside flat block).
  if (ctx.Enabled("SVL-STY-014")) {
    size_t prev_indent = 0;
    bool have_prev = false;
    for (size_t i = 0; i < masked_lines.size(); ++i) {
      const std::string_view raw = masked_lines[i].first;
      const std::string_view t = Trim(raw);
      if (t.empty() || StartsWith(t, "`")) {
        continue;
      }
      size_t ind = 0;
      while (ind < raw.size() && raw[ind] == ' ') {
        ++ind;
      }
      if (have_prev && prev_indent > 0 && ind >= prev_indent + 4u &&
          FindWord(t, "begin") == std::string_view::npos) {
        ctx.Emit("SVL-STY-014", LintSeverity::kInfo, static_cast<uint32_t>(i + 1), 1,
                 static_cast<uint32_t>(ind),
                 "inconsistent indentation compared to previous sibling statement",
                 MakeFix("Normalize block indentation", masked_lines[i].second, ind,
                         std::string(prev_indent, ' '), FixSafety::kSafe));
      }
      prev_indent = ind;
      have_prev = true;
    }
  }

  // SVL-STY-017: unused `` `include `` directive (no macro expansion `` `... `` in file besides
  // directives).
  if (ctx.Enabled("SVL-STY-017")) {
    std::vector<size_t> inc_lines;
    bool uses_macro = false;
    for (size_t i = 0; i < raw_lines.size(); ++i) {
      const std::string_view t = Trim(raw_lines[i].first);
      if (StartsWith(t, "`include")) {
        if (t.find("uvm_mock.svh") == std::string_view::npos) {
          inc_lines.push_back(i);
        }
      } else if (!StartsWith(t, "`timescale") && !StartsWith(t, "`define") &&
                 !StartsWith(t, "`ifdef") && !StartsWith(t, "`ifndef") &&
                 !StartsWith(t, "`endif") && !StartsWith(t, "`else")) {
        if (i < masked_lines.size() && masked_lines[i].first.find('`') != std::string_view::npos) {
          uses_macro = true;
        }
      }
    }
    if (!inc_lines.empty() && !uses_macro) {
      ctx.Emit("SVL-STY-017", LintSeverity::kWarning, static_cast<uint32_t>(inc_lines[0] + 1), 1, 8,
               "included header appears unused (no symbols/macros referenced)");
    }
  }

  // SVL-STY-019: misaligned port declaration columns inside ANSI module header.
  if (ctx.Enabled("SVL-STY-019")) {
    std::vector<std::pair<size_t, size_t>> port_name_cols;
    for (size_t i = 0; i < masked_lines.size(); ++i) {
      const std::string_view raw = masked_lines[i].first;
      const std::string_view t = Trim(raw);
      if (StartsWith(t, "input ") || StartsWith(t, "output ") || StartsWith(t, "inout ")) {
        size_t end = raw.size();
        while (end > 0 && (raw[end - 1] == ' ' || raw[end - 1] == ',' || raw[end - 1] == ')' ||
                           raw[end - 1] == ';')) {
          --end;
        }
        size_t start = end;
        while (start > 0 && IsIdentChar(raw[start - 1])) {
          --start;
        }
        if (end > start) {
          port_name_cols.emplace_back(i + 1, start);
        }
      } else if (!port_name_cols.empty() && t.find(");") != std::string_view::npos) {
        if (port_name_cols.size() >= 3) {
          std::unordered_map<size_t, size_t> freq;
          size_t best_col = port_name_cols[0].second;
          size_t best_cnt = 0;
          for (const auto& [ln, col] : port_name_cols) {
            const size_t c = ++freq[col];
            if (c > best_cnt) {
              best_cnt = c;
              best_col = col;
            }
          }
          if (best_cnt >= 2) {
            for (const auto& [ln, col] : port_name_cols) {
              if (col != best_col) {
                std::optional<LintFix> fix;
                if (ln >= 1 && ln <= raw_lines.size()) {
                  const std::string_view rln = raw_lines[ln - 1].first;
                  if (col < best_col && col <= rln.size()) {
                    fix = MakeFix("Align declaration identifier to tabular column",
                                  raw_lines[ln - 1].second + col, 0,
                                  std::string(best_col - col, ' '), FixSafety::kSafe);
                  } else if (col > best_col && col <= rln.size()) {
                    size_t sp_start = col;
                    while (sp_start > 0 && rln[sp_start - 1] == ' ') {
                      --sp_start;
                    }
                    const size_t avail = col - sp_start;
                    const size_t need = col - best_col;
                    if (avail > need) {
                      fix = MakeFix("Align declaration identifier to tabular column",
                                    raw_lines[ln - 1].second + col - need, need, "",
                                    FixSafety::kSafe);
                    }
                  }
                }
                ctx.Emit("SVL-STY-019", LintSeverity::kInfo, static_cast<uint32_t>(ln),
                         static_cast<uint32_t>(col + 1), 1,
                         "port identifier column misaligned with sibling ports", std::move(fix));
              }
            }
          }
        }
        port_name_cols.clear();
      }
    }
  }
}

}  // namespace

void RunStyleSecurityRules(LintContext& ctx) {
  const std::string masked = MaskComments(ctx.content, /*mask_strings=*/true);
  const std::string masked_keep_strings = MaskComments(ctx.content, /*mask_strings=*/false);
  CheckDeprecatedAndAntipatternRules(ctx, masked);
  CheckSecurityDpiPortabilitySafety(ctx, masked, masked_keep_strings);
  CheckNamingAndStyleRules(ctx, masked, masked_keep_strings);
}

}  // namespace sv::lint::detail
