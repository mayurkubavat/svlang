// =============================================================================
// rules_types_readability.cpp — Types, Metrics & Readability Canonical Rules (41 rules):
//   rtl_tb_bridge (3), smells (4), errors (6), types (7), metrics (9), readability (12)
// =============================================================================

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "lint_internal.hpp"
#include "sv/base/format.hpp"
#include "sv/base/logic4.hpp"

namespace sv::lint::detail {

namespace {

std::string_view TrimL(std::string_view s) noexcept {
  size_t i = 0;
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
    ++i;
  }
  return s.substr(i);
}

std::string_view TrimS(std::string_view s) noexcept {
  s = TrimL(s);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
    s.remove_suffix(1);
  }
  return s;
}

std::string LowerAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

std::string ReadWord(std::string_view s, size_t pos) {
  while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) {
    ++pos;
  }
  const size_t start = pos;
  while (pos < s.size() && IsIdentChar(s[pos])) {
    ++pos;
  }
  return std::string(s.substr(start, pos - start));
}

bool HasVowel(std::string_view tok) noexcept {
  for (char c : tok) {
    const char l = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (l == 'a' || l == 'e' || l == 'i' || l == 'o' || l == 'u' || l == 'y') {
      return true;
    }
  }
  return false;
}

bool IsAllAlpha(std::string_view tok) noexcept {
  if (tok.empty()) {
    return false;
  }
  for (char c : tok) {
    if (std::isalpha(static_cast<unsigned char>(c)) == 0) {
      return false;
    }
  }
  return true;
}

bool IsCommonDvAbbrev(std::string_view w) noexcept {
  static const std::unordered_set<std::string_view> kAllow = {
      "ctrl", "cnt",  "clk", "rst",  "cfg",  "drv",  "mon",  "scb", "pkt",  "pkts", "ptr",  "src",
      "dst",  "len",  "idx", "tmp",  "strb", "addr", "wr",   "rd",  "en",   "vld",  "rdy",  "req",
      "gnt",  "ack",  "err", "irq",  "dma",  "fsm",  "fifo", "tlm", "uvm",  "ral",  "csr",  "crc",
      "ecc",  "lsb",  "msb", "jtag", "apb",  "axi",  "ahb",  "spi", "i2c",  "uart", "pcie", "sva",
      "fpv",  "rtl",  "dut", "vif",  "seq",  "sqr",  "agt",  "env", "mgr",  "cb",   "tr",   "txn",
      "num",  "max",  "min", "cnt",  "chk",  "chks", "lvl",  "msk", "flg",  "flgs", "msg",  "msgs",
      "cmd",  "cmds", "rsp", "rsps", "sts",  "int",  "bit",  "reg", "std",  "sys",  "mem",  "blk",
      "grp",  "div",  "tx",  "rx",   "tb",   "lp",   "pmu",  "pwr", "iso",  "ret",  "pst",  "svl",
      "mnt",  "cor",  "con", "typ",  "prf",  "ded",  "oop",  "rnd", "cov",  "sty",  "nam",  "dep",
      "sec",  "dpi",  "prt", "wvr",  "cmp",  "fac",  "phs",  "obj", "brst", "sync", "cnts",
  };
  return kAllow.contains(w);
}

// Extract class spans from masked source: (name, base, start_off, end_off, is_virtual).
struct RawClassSpan {
  std::string name;
  std::string base;
  size_t start = 0;
  size_t end = 0;
  uint32_t start_line = 1;
  bool is_virtual = false;
};

std::vector<RawClassSpan> ExtractRawClasses(std::string_view masked, const LintContext& ctx) {
  std::vector<RawClassSpan> out;
  size_t pos = 0;
  while ((pos = FindWord(masked, "class", pos)) != std::string_view::npos) {
    // Skip `typedef class Foo;`.
    const size_t ls = masked.rfind('\n', pos);
    const std::string_view line_pre =
        masked.substr(ls == std::string_view::npos ? 0 : ls + 1,
                      pos - (ls == std::string_view::npos ? 0 : ls + 1));
    if (FindWord(line_pre, "typedef") != std::string_view::npos) {
      pos += 5;
      continue;
    }
    const bool is_virt = FindWord(line_pre, "virtual") != std::string_view::npos;
    const std::string cname = ReadWord(masked, pos + 5);
    const size_t semi = masked.find(';', pos);
    const size_t ec = FindWord(masked, "endclass", pos);
    if (semi == std::string_view::npos || ec == std::string_view::npos) {
      pos += 5;
      continue;
    }
    std::string base;
    const std::string_view hdr = masked.substr(pos, semi - pos);
    if (const size_t ext = FindWord(hdr, "extends"); ext != std::string_view::npos) {
      base = ReadWord(hdr, ext + 7);
    }
    out.push_back(RawClassSpan{
        .name = cname,
        .base = base,
        .start = pos,
        .end = ec + 8,
        .start_line = ctx.LineCol(pos).first,
        .is_virtual = is_virt,
    });
    pos = ec + 8;
  }
  return out;
}

// =============================================================================
// 1. RTL-TB Bridge (3 rules): SVL-CON-015, SVL-CON-021, SVL-CON-024
// =============================================================================
void CheckRtlTbBridge(LintContext& ctx, std::string_view masked) {
  // Collect clocking block names & output signals.
  std::unordered_map<std::string, std::unordered_set<std::string>> cb_outputs;
  {
    size_t pos = 0;
    while ((pos = FindWord(masked, "clocking", pos)) != std::string_view::npos) {
      const std::string cb_name = ReadWord(masked, pos + 8);
      const size_t ecb = FindWord(masked, "endclocking", pos);
      if (!cb_name.empty() && ecb != std::string_view::npos) {
        const std::string_view body = masked.substr(pos, ecb - pos);
        size_t op = 0;
        while ((op = FindWord(body, "output", op)) != std::string_view::npos) {
          const size_t semi = body.find(';', op);
          if (semi != std::string_view::npos) {
            std::string_view rest = body.substr(op + 6, semi - op - 6);
            // Skip optional skew `#1step` / `#0`.
            const size_t hash = rest.find('#');
            if (hash != std::string_view::npos) {
              size_t sp = rest.find_first_of(" \t", hash);
              if (sp != std::string_view::npos) {
                rest = rest.substr(sp);
              }
            }
            const std::string sig = ReadWord(rest, 0);
            if (!sig.empty() && sig != "input" && sig != "output") {
              cb_outputs[cb_name].insert(sig);
            }
          }
          op += 6;
        }
      }
      pos += 8;
    }
  }

  if (ctx.Enabled("SVL-CON-015") || ctx.Enabled("SVL-CON-024")) {
    const auto lines = SplitLinesWithOffsets(masked);
    for (const auto& [cb, sigs] : cb_outputs) {
      for (const std::string& sig : sigs) {
        std::string pat;
        pat.reserve(cb.size() + sig.size() + 2);
        pat.push_back('.');
        pat.append(cb);
        pat.push_back('.');
        pat.append(sig);
        for (size_t i = 0; i < lines.size(); ++i) {
          const std::string_view ln = lines[i].first;
          const size_t hit = ln.find(pat);
          if (hit == std::string_view::npos) {
            continue;
          }
          const std::string_view after = TrimL(ln.substr(hit + pat.size()));
          // Check blocking assignment `=` (not `==`, not `<=`).
          if (ctx.Enabled("SVL-CON-024") && !after.empty() && after[0] == '=' &&
              (after.size() < 2 || after[1] != '=')) {
            const size_t eq_off = lines[i].second + static_cast<size_t>(after.data() - ln.data());
            const size_t fn_pos = masked.rfind("function", eq_off);
            const size_t efn_pos = masked.rfind("endfunction", eq_off);
            const bool in_fn = (fn_pos != std::string_view::npos) &&
                               (efn_pos == std::string_view::npos || fn_pos > efn_pos);
            const FixSafety safety = in_fn ? FixSafety::kDisplayOnly : FixSafety::kUnsafe;
            const std::string title =
                in_fn ? "Move the drive into a task and use non-blocking '<='"
                      : "Replace blocking assignment '=' with non-blocking clocking drive '<='";
            ctx.Emit("SVL-CON-024", LintSeverity::kError, static_cast<uint32_t>(i + 1),
                     static_cast<uint32_t>(hit + 1), static_cast<uint32_t>(pat.size()),
                     "blocking assignment '=' to clocking block output; use nonblocking '<='",
                     MakeFix(title, eq_off, 1, "<=", safety));
          }
          // Check read of clocking block output (inside `if`, `==`, RHS after `=`/`<=`, `return`).
          if (ctx.Enabled("SVL-CON-015")) {
            const bool is_nb_lhs = after.starts_with("<=");
            const bool is_blk_lhs =
                (!after.empty() && after[0] == '=' && (after.size() < 2 || after[1] != '='));
            if (!is_nb_lhs && !is_blk_lhs) {
              ctx.Emit(
                  "SVL-CON-015", LintSeverity::kError, static_cast<uint32_t>(i + 1),
                  static_cast<uint32_t>(hit + 1), static_cast<uint32_t>(pat.size()),
                  sv::Format("reading clocking block output '{}.{}' is illegal/skewed", cb, sig));
            }
          }
        }
      }
    }
  }

  // SVL-CON-021: driving virtual interface inside uvm_driver without checking reset.
  if (ctx.Enabled("SVL-CON-021")) {
    for (const RawClassSpan& cls : ExtractRawClasses(masked, ctx)) {
      if (cls.base != "uvm_driver") {
        continue;
      }
      const std::string_view body = masked.substr(cls.start, cls.end - cls.start);
      const size_t drive_pos = body.find("vif.");
      if (drive_pos != std::string_view::npos &&
          body.find("<=", drive_pos) != std::string_view::npos) {
        const std::string low = LowerAscii(body);
        if (low.find("rst") == std::string::npos && low.find("reset") == std::string::npos) {
          const auto [ln, col] = ctx.LineCol(cls.start + drive_pos);
          ctx.Emit("SVL-CON-021", LintSeverity::kWarning, ln, col, 4,
                   "uvm_driver drives virtual interface without checking hardware reset");
        }
      }
    }
  }
}

// =============================================================================
// 2. Smells (4 rules): SVL-MNT-052..055
// =============================================================================
void CheckSmells(LintContext& ctx, std::string_view masked, std::string_view masked_keep_str) {
  // SVL-MNT-052: class field used as `for (field = ...)` loop counter.
  if (ctx.Enabled("SVL-MNT-052") && ctx.unit != nullptr) {
    auto check_cls = [&](const syntax::ClassDecl& cls) {
      if (!ctx.InPrimaryFile(cls.loc)) {
        return;
      }
      std::unordered_set<std::string> fields;
      for (const auto& f : cls.fields) {
        fields.insert(f.name);
      }
      for (const auto& f : cls.fields) {
        const std::string pat = "for (" + f.name + " =";
        const std::string pat2 = "for(" + f.name + " =";
        if (masked.find(pat) != std::string_view::npos ||
            masked.find(pat2) != std::string_view::npos) {
          ctx.Emit(
              "SVL-MNT-052", LintSeverity::kWarning, f.loc.line, f.loc.column,
              static_cast<uint32_t>(f.name.size()),
              sv::Format("loop counter '{}' declared as class property; declare locally", f.name));
        }
      }
    };
    for (const auto& it : ctx.unit->unit_items) {
      if (const auto* c = std::get_if<syntax::ClassDecl>(&it.node); c != nullptr) {
        check_cls(*c);
      }
    }
  }

  // SVL-MNT-053: hardcoded `#delay` inside a `uvm_sequence`.
  if (ctx.Enabled("SVL-MNT-053")) {
    for (const RawClassSpan& cls : ExtractRawClasses(masked, ctx)) {
      if (cls.base != "uvm_sequence") {
        continue;
      }
      const std::string_view body = masked.substr(cls.start, cls.end - cls.start);
      size_t pos = 0;
      while ((pos = body.find('#', pos)) != std::string_view::npos) {
        if (pos + 1 < body.size() && std::isdigit(static_cast<unsigned char>(body[pos + 1])) != 0) {
          const auto [ln, col] = ctx.LineCol(cls.start + pos);
          ctx.Emit("SVL-MNT-053", LintSeverity::kWarning, ln, col, 2,
                   "hardcoded physical '#delay' inside uvm_sequence; synchronize via driver/clock");
          break;
        }
        ++pos;
      }
    }
  }

  // SVL-MNT-054: generic single-word report ID (`"ERR"`, `"INFO"`, `"MSG"`, `"DBG"`, `"WARN"`).
  if (ctx.Enabled("SVL-MNT-054")) {
    static const std::unordered_set<std::string_view> kGenericIds = {
        "ERR", "ERROR", "INFO", "MSG", "DBG", "DEBUG", "WARN", "WARNING", "LOG", "TEST", "ID",
    };
    for (const std::string_view fn :
         {"uvm_report_info(", "uvm_report_warning(", "uvm_report_error(", "uvm_report_fatal(",
          "`uvm_info(", "`uvm_warning(", "`uvm_error(", "`uvm_fatal("}) {
      size_t pos = 0;
      while ((pos = masked_keep_str.find(fn, pos)) != std::string_view::npos) {
        const size_t q1 = masked_keep_str.find('"', pos + fn.size());
        const size_t q2 = (q1 != std::string_view::npos) ? masked_keep_str.find('"', q1 + 1)
                                                         : std::string_view::npos;
        if (q1 != std::string_view::npos && q2 != std::string_view::npos &&
            q1 < pos + fn.size() + 8) {
          const std::string_view id = masked_keep_str.substr(q1 + 1, q2 - q1 - 1);
          if (kGenericIds.contains(id)) {
            const auto [ln, col] = ctx.LineCol(q1);
            ctx.Emit("SVL-MNT-054", LintSeverity::kWarning, ln, col,
                     static_cast<uint32_t>(id.size()),
                     sv::Format("generic UVM report ID '{}'; use a component-specific ID", id));
          }
        }
        pos += fn.size();
      }
    }
  }

  // SVL-MNT-055: cyclomatic complexity > 15 in a function/task.
  if (ctx.Enabled("SVL-MNT-055")) {
    size_t pos = 0;
    while (pos < masked.size()) {
      const size_t pf = FindWord(masked, "function", pos);
      const size_t pt = FindWord(masked, "task", pos);
      const size_t start = std::min(pf, pt);
      if (start == std::string_view::npos) {
        break;
      }
      const bool is_fn = (start == pf);
      const size_t end =
          FindWord(masked, is_fn ? "endfunction" : "endtask", start + (is_fn ? 8 : 4));
      if (end == std::string_view::npos) {
        break;
      }
      const std::string_view body = masked.substr(start, end - start);
      uint32_t cc = 1;
      for (const std::string_view kw : {"if", "for", "foreach", "while", "repeat", "case"}) {
        size_t p = 0;
        while ((p = FindWord(body, kw, p)) != std::string_view::npos) {
          ++cc;
          p += kw.size();
        }
      }
      for (const std::string_view op : {"&&", "||", "?"}) {
        size_t p = 0;
        while ((p = body.find(op, p)) != std::string_view::npos) {
          ++cc;
          p += op.size();
        }
      }
      if (cc > 15u) {
        const auto [ln, col] = ctx.LineCol(start);
        ctx.Emit("SVL-MNT-055", LintSeverity::kWarning, ln, col, is_fn ? 8u : 4u,
                 sv::Format("method cyclomatic complexity {} exceeds threshold of 15", cc));
      }
      pos = end + 7;
    }
  }
}

// =============================================================================
// 3. Errors (6 rules): SVL-COR-019..021, UVM-CMP-014, UVM-OBJ-006, UVM-TLM-012
// =============================================================================
void CheckErrorsCategory(LintContext& ctx, std::string_view masked,
                         std::string_view masked_keep_str) {
  const auto classes = ExtractRawClasses(masked, ctx);

  // SVL-COR-019: failure checked (`!.*randomize` or `!$cast` or `!uvm_config_db`) then logged as
  // `uvm_info` / `$display` or swallowed without `uvm_error`/`uvm_fatal`/`return`.
  if (ctx.Enabled("SVL-COR-019")) {
    const auto lines = SplitLinesWithOffsets(masked_keep_str);
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view ln = TrimS(lines[i].first);
      if (FindWord(ln, "if") != std::string_view::npos &&
          (ln.find("!tr.randomize") != std::string_view::npos ||
           ln.find("!$cast") != std::string_view::npos ||
           (ln.find("randomize(") != std::string_view::npos &&
            (ln.find('!') != std::string_view::npos ||
             ln.find("== 0") != std::string_view::npos)) ||
           (ln.find("$cast(") != std::string_view::npos &&
            (ln.find('!') != std::string_view::npos ||
             ln.find("== 0") != std::string_view::npos)))) {
        std::string window;
        for (size_t j = i; j < std::min(lines.size(), i + 4); ++j) {
          window += std::string(lines[j].first) + "\n";
        }
        const bool has_err = window.find("uvm_error") != std::string::npos ||
                             window.find("uvm_fatal") != std::string::npos ||
                             window.find("$error") != std::string::npos ||
                             window.find("$fatal") != std::string::npos ||
                             FindWord(window, "return") != std::string_view::npos;
        const bool has_info_or_empty = window.find("uvm_info") != std::string::npos ||
                                       window.find("$display") != std::string::npos ||
                                       window.find("begin\n") != std::string::npos ||
                                       window.find(';') != std::string::npos;
        if (!has_err && has_info_or_empty) {
          ctx.Emit("SVL-COR-019", LintSeverity::kError, static_cast<uint32_t>(i + 1), 1, 2,
                   "checked failure only logged as info or ignored instead of raising error/fatal");
        }
      }
    }
  }

  // SVL-COR-020: `if (!uvm_config_db...::get(...) || h == null)` calls `uvm_error` without
  // stopping (`return`/`else`/creating fallback), then dereferences handle.
  if (ctx.Enabled("SVL-COR-020")) {
    const auto lines = SplitLinesWithOffsets(masked_keep_str);
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view ln = TrimS(lines[i].first);
      if (FindWord(ln, "if") != std::string_view::npos &&
          (ln.find("uvm_config_db") != std::string_view::npos ||
           ln.find("== null") != std::string_view::npos)) {
        std::string blk;
        for (size_t j = i; j < std::min(lines.size(), i + 6); ++j) {
          blk += std::string(lines[j].first) + "\n";
          if (lines[j].first.find("end") != std::string_view::npos && j > i) {
            break;
          }
        }
        if (blk.find("uvm_error") != std::string::npos &&
            blk.find("uvm_fatal") == std::string::npos &&
            FindWord(blk, "return") == std::string_view::npos &&
            FindWord(blk, "else") == std::string_view::npos &&
            blk.find("create(") == std::string::npos && blk.find("new(") == std::string::npos) {
          ctx.Emit("SVL-COR-020", LintSeverity::kError, static_cast<uint32_t>(i + 1), 1, 2,
                   "`uvm_error does not halt execution; guard null handle with `uvm_fatal, "
                   "return, or default");
        }
      }
    }
  }

  // SVL-COR-021: `$finish` or `$stop` inside a class (skips UVM check/report phases).
  if (ctx.Enabled("SVL-COR-021")) {
    for (const RawClassSpan& cls : classes) {
      const std::string_view body = masked.substr(cls.start, cls.end - cls.start);
      for (const std::string_view kw : {"$finish", "$stop"}) {
        if (const size_t hit = FindWord(body, kw); hit != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(cls.start + hit);
          ctx.Emit(
              "SVL-COR-021", LintSeverity::kError, ln, col, static_cast<uint32_t>(kw.size()),
              sv::Format("'{}' inside class '{}' bypasses UVM check/report phases", kw, cls.name));
        }
      }
    }
  }

  // UVM-CMP-014: blanket error demotion in `uvm_report_catcher` without filtering on ID/message.
  if (ctx.Enabled("UVM-CMP-014")) {
    for (const RawClassSpan& cls : classes) {
      if (cls.base != "uvm_report_catcher") {
        continue;
      }
      const std::string_view body = masked.substr(cls.start, cls.end - cls.start);
      if (body.find("set_severity(") != std::string_view::npos &&
          body.find("get_id(") == std::string_view::npos &&
          body.find("get_message(") == std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(cls.start + body.find("set_severity("));
        ctx.Emit("UVM-CMP-014", LintSeverity::kError, ln, col, 12,
                 "uvm_report_catcher demotes errors globally without filtering on get_id()");
      }
    }
  }

  // UVM-OBJ-006: fixed `#delay` immediately before `drop_objection`.
  if (ctx.Enabled("UVM-OBJ-006")) {
    const auto lines = SplitLinesWithOffsets(masked);
    for (size_t i = 0; i < lines.size(); ++i) {
      if (lines[i].first.find("drop_objection(") == std::string_view::npos) {
        continue;
      }
      // Check current line or immediately preceding non-empty line for `#<digit>`.
      for (size_t k = (i > 0 ? i - 1 : i); k <= i; ++k) {
        const std::string_view ln = TrimS(lines[k].first);
        if (ln.size() >= 2 && ln[0] == '#' &&
            std::isdigit(static_cast<unsigned char>(ln[1])) != 0) {
          ctx.Emit("UVM-OBJ-006", LintSeverity::kWarning, static_cast<uint32_t>(k + 1), 1, 2,
                   "fixed '#delay' before drop_objection; use set_drain_time or event handshake");
          break;
        }
      }
    }
  }

  // UVM-TLM-012: `uvm_scoreboard` collects items without any compare/error/assert check.
  if (ctx.Enabled("UVM-TLM-012")) {
    for (const RawClassSpan& cls : classes) {
      if (cls.base != "uvm_scoreboard") {
        continue;
      }
      const std::string_view body = masked.substr(cls.start, cls.end - cls.start);
      const size_t first_semi = body.find(';');
      if (first_semi != std::string_view::npos &&
          body.substr(0, first_semi).find("#(") != std::string_view::npos) {
        continue;  // Parameterized base scoreboard; subclasses do checking.
      }
      const bool checks = body.find("uvm_error") != std::string_view::npos ||
                          body.find("uvm_fatal") != std::string_view::npos ||
                          body.find("$error") != std::string_view::npos ||
                          FindWord(body, "assert") != std::string_view::npos ||
                          body.find(".compare(") != std::string_view::npos ||
                          body.find("check_") != std::string_view::npos ||
                          body.find("super.write") != std::string_view::npos;
      if (!checks) {
        ctx.Emit("UVM-TLM-012", LintSeverity::kError, cls.start_line, 1,
                 static_cast<uint32_t>(cls.name.size()),
                 sv::Format("scoreboard '{}' collects transactions without comparing or reporting "
                            "errors",
                            cls.name));
      }
    }
  }
}

// =============================================================================
// 4. Types (7 rules): SVL-TYP-001..007
// =============================================================================
void CheckTypesCategory(LintContext& ctx, std::string_view masked) {
  // SVL-TYP-001: mixed signed / unsigned comparison.
  if (ctx.Enabled("SVL-TYP-001")) {
    std::unordered_set<std::string> signed_vars;
    std::unordered_set<std::string> unsigned_vars;
    const auto lines = SplitLinesWithOffsets(masked);
    for (const auto& [ln, _] : lines) {
      const std::string_view t = TrimS(ln);
      if (FindWord(t, "signed") != std::string_view::npos &&
          FindWord(t, "unsigned") == std::string_view::npos) {
        const size_t p = FindWord(t, "signed");
        const std::string v = ReadWord(t, p + 6);
        if (!v.empty()) {
          signed_vars.insert(v);
        }
      } else if (FindWord(t, "unsigned") != std::string_view::npos) {
        const size_t p = FindWord(t, "unsigned");
        const std::string v = ReadWord(t, p + 8);
        if (!v.empty()) {
          unsigned_vars.insert(v);
        }
      }
    }
    if (!signed_vars.empty() && !unsigned_vars.empty()) {
      for (size_t i = 0; i < lines.size(); ++i) {
        const std::string_view t = lines[i].first;
        if (t.find('<') != std::string_view::npos || t.find('>') != std::string_view::npos ||
            t.find("==") != std::string_view::npos || t.find("!=") != std::string_view::npos) {
          bool has_s = false;
          bool has_u = false;
          for (const auto& sv : signed_vars) {
            if (FindWord(t, sv) != std::string_view::npos) {
              has_s = true;
            }
          }
          for (const auto& uv : unsigned_vars) {
            if (FindWord(t, uv) != std::string_view::npos) {
              has_u = true;
            }
          }
          if (has_s && has_u) {
            ctx.Emit("SVL-TYP-001", LintSeverity::kError, static_cast<uint32_t>(i + 1), 1, 2,
                     "comparison mixes signed and unsigned operands (implicit unsigned coercion)");
          }
        }
      }
    }
  }

  // SVL-TYP-002: `$cast(a, b)` where `a` and `b` have identical static class type.
  if (ctx.Enabled("SVL-TYP-002")) {
    std::unordered_map<std::string, std::string> var_types;
    if (ctx.unit != nullptr) {
      auto rec_cls = [&](const syntax::ClassDecl& cls) {
        if (!ctx.InPrimaryFile(cls.loc)) {
          return;
        }
        for (const auto& f : cls.fields) {
          if (!f.type.type_name.empty()) {
            var_types[f.name] = f.type.type_name;
          }
        }
      };
      for (const auto& it : ctx.unit->unit_items) {
        if (const auto* c = std::get_if<syntax::ClassDecl>(&it.node); c != nullptr) {
          rec_cls(*c);
        }
      }
    }
    size_t pos = 0;
    while ((pos = masked.find("$cast(", pos)) != std::string_view::npos) {
      const size_t rp = masked.find(')', pos + 6);
      if (rp != std::string_view::npos) {
        const std::string_view args = masked.substr(pos + 6, rp - pos - 6);
        const size_t cm = args.find(',');
        if (cm != std::string_view::npos) {
          const std::string a = std::string(TrimS(args.substr(0, cm)));
          const std::string b = std::string(TrimS(args.substr(cm + 1)));
          if (var_types.contains(a) && var_types.contains(b) && var_types[a] == var_types[b]) {
            const auto [ln, col] = ctx.LineCol(pos);
            ctx.Emit(
                "SVL-TYP-002", LintSeverity::kWarning, ln, col, 5,
                sv::Format("redundant $cast between identical static type '{}'", var_types[a]));
          }
        }
      }
      pos += 6;
    }
  }

  // SVL-TYP-003: fixed-size unpacked array assigned array literal `'{...}` with wrong element
  // count.
  if (ctx.Enabled("SVL-TYP-003")) {
    std::unordered_map<std::string, size_t> fixed_arrs;
    const auto lines = SplitLinesWithOffsets(masked);
    for (const auto& [ln, _] : lines) {
      const size_t lb = ln.find('[');
      const size_t rb = (lb != std::string_view::npos) ? ln.find(']', lb) : std::string_view::npos;
      if (lb != std::string_view::npos && rb != std::string_view::npos && rb > lb + 1) {
        const std::string_view dim_s = TrimS(ln.substr(lb + 1, rb - lb - 1));
        if (!dim_s.empty() && std::isdigit(static_cast<unsigned char>(dim_s[0])) != 0 &&
            dim_s.find(':') == std::string_view::npos) {
          size_t e = lb;
          while (e > 0 && !IsIdentChar(ln[e - 1])) {
            --e;
          }
          size_t b = e;
          while (b > 0 && IsIdentChar(ln[b - 1])) {
            --b;
          }
          if (e > b) {
            fixed_arrs[std::string(ln.substr(b, e - b))] =
                std::strtoul(std::string(dim_s).c_str(), nullptr, 10);
          }
        }
      }
    }
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view ln = lines[i].first;
      const size_t pat = ln.find("'{");
      const size_t rb =
          (pat != std::string_view::npos) ? ln.find('}', pat) : std::string_view::npos;
      if (pat == std::string_view::npos || rb == std::string_view::npos) {
        continue;
      }
      const std::string_view elems = TrimS(ln.substr(pat + 2, rb - pat - 2));
      if (elems.find("default") != std::string_view::npos ||
          elems.find(':') != std::string_view::npos) {
        continue;
      }
      size_t count = elems.empty() ? 0u : 1u;
      for (char c : elems) {
        if (c == ',') {
          ++count;
        }
      }
      for (const auto& [name, expected] : fixed_arrs) {
        if (FindWord(ln.substr(0, pat), name) != std::string_view::npos && count != expected) {
          ctx.Emit("SVL-TYP-003", LintSeverity::kError, static_cast<uint32_t>(i + 1), 1,
                   static_cast<uint32_t>(name.size()),
                   sv::Format("array literal has {} elements for fixed array '{}' of size {}",
                              count, name, expected));
        }
      }
    }
  }

  // SVL-TYP-004: `task` declared with non-void return type (`task int foo()`).
  if (ctx.Enabled("SVL-TYP-004")) {
    const auto lines = SplitLinesWithOffsets(masked);
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view t = TrimS(lines[i].first);
      const size_t tp = FindWord(t, "task");
      if (tp == std::string_view::npos) {
        continue;
      }
      const std::string next = ReadWord(t, tp + 4);
      if (next == "int" || next == "bit" || next == "logic" || next == "string" || next == "byte" ||
          next == "shortint" || next == "longint" || next == "real" || next == "integer") {
        ctx.Emit(
            "SVL-TYP-004", LintSeverity::kError, static_cast<uint32_t>(i + 1),
            static_cast<uint32_t>(tp + 1), 4,
            sv::Format("task declared with return type '{}'; tasks cannot return values", next));
      }
    }
  }

  // SVL-TYP-005: enum cast `enum_t'(const_val)` with value not in declared enum values.
  if (ctx.Enabled("SVL-TYP-005") && ctx.unit != nullptr) {
    std::unordered_map<std::string, std::unordered_set<uint64_t>> enum_vals;
    auto collect_td = [&](const std::vector<syntax::ModuleItem>& items) {
      for (const auto& it : items) {
        if (const auto* td = std::get_if<syntax::TypedefDecl>(&it.node);
            td != nullptr && td->type.kind == syntax::BaseTypeKind::kEnum &&
            ctx.InPrimaryFile(td->loc)) {
          uint64_t next_v = 0;
          auto& s = enum_vals[td->name];
          for (const auto& em : td->type.enum_members) {
            if (em.value != nullptr) {
              if (const auto* il = std::get_if<syntax::IntLiteralExpr>(&em.value->node);
                  il != nullptr) {
                if (auto parsed = Logic4::ParseSvLiteral(il->raw); parsed.has_value()) {
                  next_v = parsed->ToU64().value_or(next_v);
                }
              }
            }
            s.insert(next_v);
            ++next_v;
          }
        }
      }
    };
    collect_td(ctx.unit->unit_items);
    for (const auto& pkg : ctx.unit->packages) {
      collect_td(pkg.items);
    }
    for (const auto& mod : ctx.unit->modules) {
      collect_td(mod.items);
    }
    for (const auto& [ename, vals] : enum_vals) {
      const std::string pat = ename + "'(";
      size_t pos = 0;
      while ((pos = masked.find(pat, pos)) != std::string_view::npos) {
        const size_t rp = masked.find(')', pos + pat.size());
        if (rp != std::string_view::npos) {
          const std::string_view inner =
              TrimS(masked.substr(pos + pat.size(), rp - pos - pat.size()));
          if (auto parsed = Logic4::ParseSvLiteral(inner); parsed.has_value()) {
            const uint64_t v = parsed->ToU64().value_or(0);
            if (!vals.contains(v)) {
              const auto [ln, col] = ctx.LineCol(pos);
              ctx.Emit("SVL-TYP-005", LintSeverity::kError, ln, col,
                       static_cast<uint32_t>(ename.size()),
                       sv::Format("cast value {} is not a valid enumerator of '{}'", v, ename));
            }
          }
        }
        pos += pat.size();
      }
    }
  }

  // SVL-TYP-006: `for (int unsigned i = ...; i >= 0; i--)` infinite unsigned countdown loop.
  if (ctx.Enabled("SVL-TYP-006")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "for", pos)) != std::string_view::npos) {
      const size_t lp = masked.find('(', pos + 3);
      const size_t rp =
          (lp != std::string_view::npos) ? masked.find(')', lp) : std::string_view::npos;
      if (lp != std::string_view::npos && rp != std::string_view::npos) {
        const std::string_view hdr = masked.substr(lp + 1, rp - lp - 1);
        if (FindWord(hdr, "unsigned") != std::string_view::npos &&
            hdr.find(">= 0") != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(pos);
          ctx.Emit("SVL-TYP-006", LintSeverity::kError, ln, col, 3,
                   "unsigned loop variable compared '>= 0' is always true (infinite loop)");
        }
      }
      pos += 3;
    }
  }

  // SVL-TYP-007: named struct literal pattern `'{fieldB: ..., fieldA: ...}` out of declaration
  // order.
  if (ctx.Enabled("SVL-TYP-007") && ctx.unit != nullptr) {
    std::unordered_map<std::string, std::vector<std::string>> struct_fields;
    auto collect_st = [&](const std::vector<syntax::ModuleItem>& items) {
      for (const auto& it : items) {
        if (const auto* td = std::get_if<syntax::TypedefDecl>(&it.node);
            td != nullptr && td->type.kind == syntax::BaseTypeKind::kStructPacked &&
            ctx.InPrimaryFile(td->loc)) {
          std::vector<std::string> fnames;
          fnames.reserve(td->type.struct_fields.size());
          for (const auto& sf : td->type.struct_fields) {
            fnames.push_back(sf.name);
          }
          struct_fields[td->name] = std::move(fnames);
        }
      }
    };
    collect_st(ctx.unit->unit_items);
    for (const auto& mod : ctx.unit->modules) {
      collect_st(mod.items);
    }
    if (!struct_fields.empty()) {
      size_t pos = 0;
      while ((pos = masked.find("'{", pos)) != std::string_view::npos) {
        const size_t rb = masked.find('}', pos + 2);
        if (rb != std::string_view::npos) {
          const std::string_view body = masked.substr(pos + 2, rb - pos - 2);
          std::vector<std::string> keys;
          size_t p = 0;
          while (p < body.size()) {
            const size_t cm = body.find(',', p);
            const std::string_view part =
                TrimS(cm == std::string_view::npos ? body.substr(p) : body.substr(p, cm - p));
            if (const size_t col = part.find(':'); col != std::string_view::npos) {
              const std::string k = std::string(TrimS(part.substr(0, col)));
              if (!k.empty() && k != "default") {
                keys.push_back(k);
              }
            }
            if (cm == std::string_view::npos) {
              break;
            }
            p = cm + 1;
          }
          if (keys.size() >= 2) {
            for (const auto& [sname, flds] : struct_fields) {
              if (flds.size() == keys.size()) {
                std::set<std::string> s1(flds.begin(), flds.end());
                std::set<std::string> s2(keys.begin(), keys.end());
                if (s1 == s2 && flds != keys) {
                  const auto [ln, col] = ctx.LineCol(pos);
                  ctx.Emit("SVL-TYP-007", LintSeverity::kWarning, ln, col, 2,
                           sv::Format("struct '{}' assignment pattern fields are out of "
                                      "declaration order",
                                      sname));
                }
              }
            }
          }
        }
        pos += 2;
      }
    }
  }
}

// =============================================================================
// 5. Metrics (9 rules): SVL-MNT-029..037
// =============================================================================
void CheckMetricsCategory(LintContext& ctx, std::string_view masked) {
  const auto lines = SplitLinesWithOffsets(masked);

  // Per-method metrics: SVL-MNT-029 (cognitive), 030 (stmt count), 031 (param count), 032
  // (nesting depth), 033 (complex boolean), 035 (line budget).
  {
    size_t pos = 0;
    while (pos < masked.size()) {
      const size_t pf = FindWord(masked, "function", pos);
      const size_t pt = FindWord(masked, "task", pos);
      const size_t start = std::min(pf, pt);
      if (start == std::string_view::npos) {
        break;
      }
      const bool is_fn = (start == pf);
      const size_t ls = masked.rfind('\n', start);
      const std::string_view pre =
          masked.substr(ls == std::string_view::npos ? 0 : ls + 1,
                        start - (ls == std::string_view::npos ? 0 : ls + 1));
      if (FindWord(pre, "extern") != std::string_view::npos ||
          FindWord(pre, "pure") != std::string_view::npos) {
        pos = start + (is_fn ? 8 : 4);
        continue;
      }
      const size_t end =
          FindWord(masked, is_fn ? "endfunction" : "endtask", start + (is_fn ? 8 : 4));
      if (end == std::string_view::npos) {
        break;
      }
      const std::string_view body = masked.substr(start, end - start);
      const uint32_t start_line = ctx.LineCol(start).first;
      const uint32_t end_line = ctx.LineCol(end).first;

      // SVL-MNT-035: method line budget (> 40 lines).
      if (ctx.Enabled("SVL-MNT-035") && (end_line - start_line + 1u) > 40u) {
        ctx.Emit("SVL-MNT-035", LintSeverity::kWarning, start_line, 1, is_fn ? 8u : 4u,
                 sv::Format("method spans {} lines (budget 40)", end_line - start_line + 1u));
      }

      // SVL-MNT-031: parameter count (> 6 args).
      if (ctx.Enabled("SVL-MNT-031")) {
        const size_t lp = body.find('(');
        const size_t rp =
            (lp != std::string_view::npos) ? body.find(')', lp) : std::string_view::npos;
        const size_t semi = body.find(';');
        if (lp != std::string_view::npos && rp != std::string_view::npos &&
            semi != std::string_view::npos && rp < semi) {
          const std::string_view plist = TrimS(body.substr(lp + 1, rp - lp - 1));
          if (!plist.empty()) {
            uint32_t nargs = 1;
            for (char c : plist) {
              if (c == ',') {
                ++nargs;
              }
            }
            if (nargs > 6u) {
              ctx.Emit("SVL-MNT-031", LintSeverity::kWarning, start_line, 1, is_fn ? 8u : 4u,
                       sv::Format("method has {} parameters (max 6); group into a struct/object",
                                  nargs));
            }
          }
        }
      }

      // SVL-MNT-030: statement count (> 80 semicolons).
      if (ctx.Enabled("SVL-MNT-030")) {
        uint32_t stmts = 0;
        for (char c : body) {
          if (c == ';') {
            ++stmts;
          }
        }
        if (stmts > 80u) {
          ctx.Emit("SVL-MNT-030", LintSeverity::kWarning, start_line, 1, is_fn ? 8u : 4u,
                   sv::Format("method has {} statements (budget 80)", stmts));
        }
      }

      // SVL-MNT-029 (cognitive complexity) & SVL-MNT-032 (nesting depth > 4).
      if (ctx.Enabled("SVL-MNT-029") || ctx.Enabled("SVL-MNT-032")) {
        uint32_t depth = 0;
        uint32_t max_depth = 0;
        uint32_t cognitive = 0;
        const auto mlines = SplitLinesWithOffsets(body);
        for (const auto& [ml, _] : mlines) {
          const std::string_view t = TrimS(ml);
          if (FindWord(t, "end") != std::string_view::npos ||
              FindWord(t, "join") != std::string_view::npos ||
              FindWord(t, "join_any") != std::string_view::npos ||
              FindWord(t, "join_none") != std::string_view::npos ||
              FindWord(t, "endcase") != std::string_view::npos) {
            if (depth > 0) {
              --depth;
            }
          }
          bool is_ctrl = false;
          for (const std::string_view kw :
               {"if", "for", "foreach", "while", "repeat", "forever", "case", "fork"}) {
            if (FindWord(t, kw) != std::string_view::npos) {
              is_ctrl = true;
              break;
            }
          }
          if (is_ctrl) {
            cognitive += 1u + depth;
            const uint32_t eff_depth = depth + 1u;
            max_depth = std::max(max_depth, eff_depth);
          }
          if (FindWord(t, "begin") != std::string_view::npos ||
              FindWord(t, "fork") != std::string_view::npos ||
              FindWord(t, "case") != std::string_view::npos) {
            ++depth;
            max_depth = std::max(max_depth, depth);
          }
        }
        if (ctx.Enabled("SVL-MNT-029") && cognitive > 15u) {
          ctx.Emit("SVL-MNT-029", LintSeverity::kWarning, start_line, 1, is_fn ? 8u : 4u,
                   sv::Format("method cognitive complexity {} exceeds threshold of 15", cognitive));
        }
        if (ctx.Enabled("SVL-MNT-032") && max_depth > 4u) {
          ctx.Emit("SVL-MNT-032", LintSeverity::kWarning, start_line, 1, is_fn ? 8u : 4u,
                   sv::Format("control-flow nesting depth {} exceeds maximum of 4", max_depth));
        }
      }

      pos = end + 7;
    }
  }

  // SVL-MNT-033: boolean condition with >= 5 logical ops (`&&` / `||`).
  if (ctx.Enabled("SVL-MNT-033")) {
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view ln = lines[i].first;
      if (FindWord(ln, "if") == std::string_view::npos &&
          FindWord(ln, "while") == std::string_view::npos) {
        continue;
      }
      uint32_t ops = 0;
      for (const std::string_view op : {"&&", "||"}) {
        size_t p = 0;
        while ((p = ln.find(op, p)) != std::string_view::npos) {
          ++ops;
          p += 2;
        }
      }
      if (ops >= 5u) {
        ctx.Emit("SVL-MNT-033", LintSeverity::kWarning, static_cast<uint32_t>(i + 1), 1, 2,
                 sv::Format("boolean condition has {} logical operators; extract named predicates",
                            ops));
      }
    }
  }

  // SVL-MNT-034 (class property budget > 25), SVL-MNT-036 (item rand budget > 8),
  // SVL-MNT-037 (config knob budget > 10).
  if (ctx.unit != nullptr) {
    auto check_cls = [&](const syntax::ClassDecl& cls) {
      if (!ctx.InPrimaryFile(cls.loc)) {
        return;
      }
      const std::string low = LowerAscii(cls.name);
      const bool is_cfg = low.ends_with("_cfg") || low.ends_with("_config");
      if (ctx.Enabled("SVL-MNT-034") && !is_cfg && cls.fields.size() > 25u) {
        ctx.Emit(
            "SVL-MNT-034", LintSeverity::kWarning, cls.loc.line, cls.loc.column,
            static_cast<uint32_t>(cls.name.size()),
            sv::Format("class '{}' has {} properties (budget 25)", cls.name, cls.fields.size()));
      }
      if (ctx.Enabled("SVL-MNT-036") && cls.base_name == "uvm_sequence_item") {
        uint32_t rand_cnt = 0;
        for (const auto& f : cls.fields) {
          if (f.rand_qual != syntax::AstRandQual::kNone) {
            ++rand_cnt;
          }
        }
        if (rand_cnt > 8u) {
          ctx.Emit(
              "SVL-MNT-036", LintSeverity::kWarning, cls.loc.line, cls.loc.column,
              static_cast<uint32_t>(cls.name.size()),
              sv::Format("sequence item '{}' has {} rand fields (budget 8)", cls.name, rand_cnt));
        }
      }
      if (ctx.Enabled("SVL-MNT-037") && is_cfg && cls.fields.size() > 10u) {
        ctx.Emit("SVL-MNT-037", LintSeverity::kWarning, cls.loc.line, cls.loc.column,
                 static_cast<uint32_t>(cls.name.size()),
                 sv::Format("config class '{}' has {} flat knobs (budget 10); split hierarchically",
                            cls.name, cls.fields.size()));
      }
    };
    for (const auto& it : ctx.unit->unit_items) {
      if (const auto* c = std::get_if<syntax::ClassDecl>(&it.node); c != nullptr) {
        check_cls(*c);
      }
    }
    for (const auto& pkg : ctx.unit->packages) {
      for (const auto& it : pkg.items) {
        if (const auto* c = std::get_if<syntax::ClassDecl>(&it.node); c != nullptr) {
          check_cls(*c);
        }
      }
    }
  }
}

// =============================================================================
// 6. Readability (12 rules): SVL-COR-023, SVL-MNT-001, SVL-MNT-042..051
// =============================================================================
void CheckReadabilityCategory(LintContext& ctx, std::string_view masked) {
  const auto raw_lines = SplitLinesWithOffsets(ctx.content);
  const auto masked_lines = SplitLinesWithOffsets(masked);

  // SVL-COR-023: unparenthesized macro argument in operator/ternary expression.
  if (ctx.Enabled("SVL-COR-023")) {
    for (size_t i = 0; i < raw_lines.size(); ++i) {
      const std::string_view t = TrimS(raw_lines[i].first);
      if (!t.starts_with("`define ")) {
        continue;
      }
      const std::string_view rest = TrimL(t.substr(8));
      size_t end_n = 0;
      while (end_n < rest.size() && IsIdentChar(rest[end_n])) {
        ++end_n;
      }
      if (end_n >= rest.size() || rest[end_n] != '(') {
        continue;
      }
      const size_t rp = rest.find(')', end_n);
      if (rp == std::string_view::npos) {
        continue;
      }
      const std::string_view pstr = rest.substr(end_n + 1, rp - end_n - 1);
      // Strip trailing `//` comment on macro line.
      std::string_view body = rest.substr(rp + 1);
      if (const size_t cmt = body.find("//"); cmt != std::string_view::npos) {
        body = body.substr(0, cmt);
      }
      body = TrimS(body);
      const bool has_op =
          body.find('*') != std::string_view::npos || body.find('+') != std::string_view::npos ||
          body.find('-') != std::string_view::npos || body.find('/') != std::string_view::npos ||
          body.find('?') != std::string_view::npos;
      if (!has_op) {
        continue;
      }
      size_t p = 0;
      while (p < pstr.size()) {
        const size_t cm = pstr.find(',', p);
        const std::string_view ptok =
            TrimS(cm == std::string_view::npos ? pstr.substr(p) : pstr.substr(p, cm - p));
        if (!ptok.empty()) {
          size_t hit = 0;
          bool unparen = false;
          while ((hit = FindWord(body, ptok, hit)) != std::string_view::npos) {
            const bool wrapped =
                (hit > 0 && body[hit - 1] == '(' && hit + ptok.size() < body.size() &&
                 body[hit + ptok.size()] == ')');
            if (!wrapped) {
              unparen = true;
              break;
            }
            hit += ptok.size();
          }
          if (unparen) {
            ctx.Emit(
                "SVL-COR-023", LintSeverity::kError, static_cast<uint32_t>(i + 1), 1,
                static_cast<uint32_t>(ptok.size()),
                sv::Format("macro argument '{}' is unparenthesized in operator expression", ptok));
            break;
          }
        }
        if (cm == std::string_view::npos) {
          break;
        }
        p = cm + 1;
      }
    }
  }

  // SVL-MNT-001: non-const `ref` argument in non-virtual method that is never written.
  if (ctx.Enabled("SVL-MNT-001")) {
    size_t pos = 0;
    while (pos < masked.size()) {
      const size_t pf = FindWord(masked, "function", pos);
      const size_t pt = FindWord(masked, "task", pos);
      const size_t start = std::min(pf, pt);
      if (start == std::string_view::npos) {
        break;
      }
      const bool is_fn = (start == pf);
      const size_t ls = masked.rfind('\n', start);
      const std::string_view pre =
          masked.substr(ls == std::string_view::npos ? 0 : ls + 1,
                        start - (ls == std::string_view::npos ? 0 : ls + 1));
      const size_t end =
          FindWord(masked, is_fn ? "endfunction" : "endtask", start + (is_fn ? 8 : 4));
      if (end == std::string_view::npos) {
        break;
      }
      if (FindWord(pre, "virtual") == std::string_view::npos) {
        const size_t lp = masked.find('(', start);
        const size_t rp =
            (lp != std::string_view::npos) ? masked.find(')', lp) : std::string_view::npos;
        if (lp != std::string_view::npos && rp != std::string_view::npos && rp < end) {
          const std::string_view plist = masked.substr(lp + 1, rp - lp - 1);
          const size_t refp = FindWord(plist, "ref");
          if (refp != std::string_view::npos &&
              FindWord(plist.substr(0, refp), "const") == std::string_view::npos) {
            // Find the argument name (ident before `,` or `[` or end).
            const size_t cm = plist.find(',', refp);
            std::string_view seg =
                TrimS(cm == std::string_view::npos ? plist.substr(refp + 3)
                                                   : plist.substr(refp + 3, cm - refp - 3));
            if (const size_t lb = seg.find('['); lb != std::string_view::npos) {
              seg = TrimS(seg.substr(0, lb));
            }
            size_t e = seg.size();
            while (e > 0 && IsIdentChar(seg[e - 1])) {
              --e;
            }
            const std::string arg_name(seg.substr(e));
            const std::string_view body = masked.substr(rp + 1, end - rp - 1);
            const auto has_assign_after = [&](std::string_view prefix) {
              size_t hit = 0;
              while ((hit = body.find(prefix, hit)) != std::string_view::npos) {
                const size_t semi = body.find(';', hit);
                const std::string_view stmt = (semi == std::string_view::npos)
                                                  ? body.substr(hit)
                                                  : body.substr(hit, semi - hit);
                for (size_t k = prefix.size(); k < stmt.size(); ++k) {
                  if (stmt[k] == '=' && (k + 1 >= stmt.size() || stmt[k + 1] != '=') &&
                      (k == 0 || (stmt[k - 1] != '=' && stmt[k - 1] != '!' && stmt[k - 1] != '<' &&
                                  stmt[k - 1] != '>'))) {
                    return true;
                  }
                }
                hit += prefix.size();
              }
              return false;
            };
            const bool written = body.find(arg_name + " =") != std::string_view::npos ||
                                 body.find(arg_name + "++") != std::string_view::npos ||
                                 body.find(arg_name + "--") != std::string_view::npos ||
                                 body.find("++" + arg_name) != std::string_view::npos ||
                                 body.find("--" + arg_name) != std::string_view::npos ||
                                 has_assign_after(arg_name + "[") ||
                                 body.find(arg_name + ".push") != std::string_view::npos ||
                                 body.find(arg_name + ".pop") != std::string_view::npos ||
                                 body.find(arg_name + ".delete") != std::string_view::npos;
            if (!arg_name.empty() && !written) {
              const size_t ref_abs = lp + 1 + refp;
              const auto [ln, col] = ctx.LineCol(ref_abs);
              ctx.Emit("SVL-MNT-001", LintSeverity::kWarning, ln, col, 3,
                       sv::Format("'ref' argument '{}' is read-only; use 'const ref'", arg_name),
                       MakeFix("Declare read-only ref argument as 'const ref'", ref_abs, 3,
                               "const ref", FixSafety::kSafe));
            }
          }
        }
      }
      pos = end + 7;
    }
  }

  // SVL-MNT-042: call with >= 3 positional 0/1 boolean flag literals.
  if (ctx.Enabled("SVL-MNT-042")) {
    for (size_t i = 0; i < masked_lines.size(); ++i) {
      const std::string_view ln = TrimS(masked_lines[i].first);
      if (FindWord(ln, "function") != std::string_view::npos ||
          FindWord(ln, "task") != std::string_view::npos ||
          ln.find("'{") != std::string_view::npos) {
        continue;
      }
      const size_t lp = ln.find('(');
      const size_t rp = (lp != std::string_view::npos) ? ln.find(')', lp) : std::string_view::npos;
      if (lp != std::string_view::npos && rp != std::string_view::npos && rp > lp + 1) {
        const std::string_view args = ln.substr(lp + 1, rp - lp - 1);
        uint32_t bool_lits = 0;
        size_t p = 0;
        while (p < args.size()) {
          const size_t cm = args.find(',', p);
          const std::string_view a =
              TrimS(cm == std::string_view::npos ? args.substr(p) : args.substr(p, cm - p));
          if (a == "0" || a == "1" || a == "1'b0" || a == "1'b1") {
            ++bool_lits;
          }
          if (cm == std::string_view::npos) {
            break;
          }
          p = cm + 1;
        }
        if (bool_lits >= 3u) {
          ctx.Emit("SVL-MNT-042", LintSeverity::kWarning, static_cast<uint32_t>(i + 1),
                   static_cast<uint32_t>(lp + 1), 1,
                   "call passes 3+ positional 0/1 flag literals; use named arguments or enums");
        }
      }
    }
  }

  // SVL-MNT-043: bare magic number (> 1) inside `if`/`for`/`while`.
  if (ctx.Enabled("SVL-MNT-043")) {
    for (size_t i = 0; i < masked_lines.size(); ++i) {
      const std::string_view ln = TrimS(masked_lines[i].first);
      if (FindWord(ln, "if") == std::string_view::npos &&
          FindWord(ln, "for") == std::string_view::npos &&
          FindWord(ln, "while") == std::string_view::npos) {
        continue;
      }
      for (size_t k = 0; k < ln.size(); ++k) {
        if (std::isdigit(static_cast<unsigned char>(ln[k])) != 0 &&
            (k == 0 || (!IsIdentChar(ln[k - 1]) && ln[k - 1] != '\''))) {
          size_t e = k;
          while (e < ln.size() && std::isdigit(static_cast<unsigned char>(ln[e])) != 0) {
            ++e;
          }
          if (e < ln.size() && ln[e] == '\'') {
            k = e;
            continue;
          }
          const uint64_t val = std::strtoull(std::string(ln.substr(k, e - k)).c_str(), nullptr, 10);
          if (val >= 2u) {
            ctx.Emit(
                "SVL-MNT-043", LintSeverity::kInfo, static_cast<uint32_t>(i + 1),
                static_cast<uint32_t>(k + 1), static_cast<uint32_t>(e - k),
                sv::Format("magic number '{}' in control condition; use a named localparam", val));
            break;
          }
          k = e;
        }
      }
    }
  }

  // SVL-MNT-044: >= 2 consecutive lines of commented-out code statements.
  if (ctx.Enabled("SVL-MNT-044")) {
    uint32_t run = 0;
    size_t run_start = 0;
    for (size_t i = 0; i < raw_lines.size(); ++i) {
      const std::string_view t = TrimS(raw_lines[i].first);
      bool looks_like_code = false;
      if (t.starts_with("//")) {
        std::string_view c = TrimS(t.substr(2));
        if (const size_t ic = c.find("//"); ic != std::string_view::npos) {
          c = TrimS(c.substr(0, ic));
        }
        if (c.ends_with(';') && c.find("Copyright") == std::string_view::npos &&
            (c.find("++") != std::string_view::npos || c.find("--") != std::string_view::npos ||
             c.starts_with('#') || c.find(" = ") != std::string_view::npos ||
             c.find(" <= ") != std::string_view::npos || c.find("();") != std::string_view::npos)) {
          looks_like_code = true;
        }
      }
      if (looks_like_code) {
        if (run == 0) {
          run_start = i + 1;
        }
        ++run;
      } else {
        if (run >= 2u) {
          ctx.Emit("SVL-MNT-044", LintSeverity::kInfo, static_cast<uint32_t>(run_start), 1, 2,
                   "block of commented-out statements left in source");
        }
        run = 0;
      }
    }
  }

  // SVL-MNT-045: undocumented `virtual` / `pure virtual` hook in a `virtual class`.
  if (ctx.Enabled("SVL-MNT-045")) {
    for (const RawClassSpan& cls : ExtractRawClasses(masked, ctx)) {
      if (!cls.is_virtual) {
        continue;
      }
      const uint32_t end_line = ctx.LineCol(cls.end).first;
      for (uint32_t ln = cls.start_line + 1; ln < end_line && ln <= raw_lines.size(); ++ln) {
        const std::string_view t = TrimS(masked_lines[ln - 1].first);
        if ((FindWord(t, "virtual") != std::string_view::npos) &&
            (FindWord(t, "function") != std::string_view::npos ||
             FindWord(t, "task") != std::string_view::npos)) {
          const bool prev_is_comment =
              (ln >= 2 && (TrimS(raw_lines[ln - 2].first).starts_with("//") ||
                           TrimS(raw_lines[ln - 2].first).ends_with("*/")));
          if (!prev_is_comment) {
            ctx.Emit("SVL-MNT-045", LintSeverity::kInfo, ln, 1, 7,
                     "virtual hook in abstract base class lacks a descriptive doc comment");
          }
        }
      }
    }
  }

  // SVL-MNT-046: redundant boolean `== 1'b1` / `if (cond) return 1; else return 0;`.
  if (ctx.Enabled("SVL-MNT-046")) {
    for (size_t i = 0; i < masked_lines.size(); ++i) {
      const std::string_view raw_ln = masked_lines[i].first;
      const std::string_view ln = TrimS(raw_ln);
      size_t cmp_pos = raw_ln.find("== 1'b1");
      bool negate = false;
      if (cmp_pos == std::string_view::npos) {
        cmp_pos = raw_ln.find("== 1'b0");
        if (cmp_pos != std::string_view::npos) {
          negate = true;
        } else {
          cmp_pos = raw_ln.find("!= 1'b0");
        }
      }
      if (cmp_pos != std::string_view::npos) {
        std::optional<LintFix> fix;
        size_t id_end = cmp_pos;
        while (id_end > 0 && raw_ln[id_end - 1] == ' ') {
          --id_end;
        }
        size_t id_start = id_end;
        while (id_start > 0 && (IsIdentChar(raw_ln[id_start - 1]) || raw_ln[id_start - 1] == '.')) {
          --id_start;
        }
        if (id_end > id_start) {
          const std::string_view lhs_id = raw_ln.substr(id_start, id_end - id_start);
          const std::string repl = negate ? sv::Format("!{}", lhs_id) : std::string(lhs_id);
          fix = MakeFix(sv::Format("Write '{}'", repl), masked_lines[i].second + id_start,
                        (cmp_pos + 7) - id_start, repl, FixSafety::kSafe);
        }
        ctx.Emit("SVL-MNT-046", LintSeverity::kInfo, static_cast<uint32_t>(i + 1), 1, 2,
                 "redundant boolean comparison against 1'b0/1'b1; simplify expression",
                 std::move(fix));
      } else if (FindWord(ln, "if") != std::string_view::npos &&
                 ln.find("return 1;") != std::string_view::npos && i + 1 < masked_lines.size() &&
                 masked_lines[i + 1].first.find("return 0;") != std::string_view::npos) {
        std::optional<LintFix> fix;
        const size_t if_pos = FindWord(raw_ln, "if");
        const size_t lp =
            (if_pos != std::string_view::npos) ? raw_ln.find('(', if_pos) : std::string_view::npos;
        size_t rp = std::string_view::npos;
        if (lp != std::string_view::npos) {
          int depth = 0;
          for (size_t k = lp; k < raw_ln.size(); ++k) {
            if (raw_ln[k] == '(') {
              ++depth;
            } else if (raw_ln[k] == ')') {
              --depth;
              if (depth == 0) {
                rp = k;
                break;
              }
            }
          }
        }
        const size_t r0 = masked_lines[i + 1].first.find("return 0;");
        if (if_pos != std::string_view::npos && lp != std::string_view::npos &&
            rp != std::string_view::npos && r0 != std::string_view::npos) {
          const std::string_view cond = TrimS(raw_ln.substr(lp + 1, rp - lp - 1));
          const size_t abs_start = masked_lines[i].second + if_pos;
          const size_t abs_end = masked_lines[i + 1].second + r0 + 9;
          if (!cond.empty() && abs_end > abs_start) {
            fix = MakeFix("Simplify if/else return boolean to direct return", abs_start,
                          abs_end - abs_start, sv::Format("return ({});", cond), FixSafety::kSafe);
          }
        }
        ctx.Emit("SVL-MNT-046", LintSeverity::kInfo, static_cast<uint32_t>(i + 1), 1, 2,
                 "simplify 'if (cond) return 1; else return 0;' to 'return (cond);'",
                 std::move(fix));
      }
    }
  }

  // SVL-MNT-047: double-negative flag (`!disable_*`, `~no_*`, `!skip_*`).
  if (ctx.Enabled("SVL-MNT-047")) {
    for (size_t i = 0; i < masked_lines.size(); ++i) {
      const std::string_view ln = masked_lines[i].first;
      for (size_t k = 0; k + 2 < ln.size(); ++k) {
        if ((ln[k] == '!' || ln[k] == '~') && (k + 1 < ln.size() && ln[k + 1] != '=')) {
          // Extract dotted chain after `!`/`~` (e.g. `cfg.disable_parity_chk`).
          size_t j = k + 1;
          while (j < ln.size() && (ln[j] == ' ' || ln[j] == '(')) {
            ++j;
          }
          const size_t start = j;
          while (j < ln.size() && (IsIdentChar(ln[j]) || ln[j] == '.')) {
            ++j;
          }
          std::string_view sym = ln.substr(start, j - start);
          if (const size_t dot = sym.rfind('.'); dot != std::string_view::npos) {
            sym = sym.substr(dot + 1);
          }
          if ((sym.starts_with("disable_") ||
               (sym.starts_with("no_") && !sym.starts_with("no_of_")) || sym.starts_with("skip_") ||
               sym.starts_with("not_"))) {
            ctx.Emit(
                "SVL-MNT-047", LintSeverity::kInfo, static_cast<uint32_t>(i + 1),
                static_cast<uint32_t>(k + 1), static_cast<uint32_t>(sym.size()),
                sv::Format("double-negative condition '!{}'; prefer a positive enable flag", sym));
          }
        }
      }
    }
  }

  // SVL-MNT-048: non-descriptive member/variable name (`tmp`, `tmp2`, `temp`, `foo`, `bar`).
  if (ctx.Enabled("SVL-MNT-048") && ctx.unit != nullptr) {
    static const std::unordered_set<std::string_view> kVague = {
        "tmp", "tmp1", "tmp2", "temp", "foo", "bar", "baz", "stuff", "thing",
    };
    auto check_cls = [&](const syntax::ClassDecl& cls) {
      if (!ctx.InPrimaryFile(cls.loc)) {
        return;
      }
      for (const auto& f : cls.fields) {
        if (kVague.contains(f.name)) {
          ctx.Emit(
              "SVL-MNT-048", LintSeverity::kInfo, f.loc.line, f.loc.column,
              static_cast<uint32_t>(f.name.size()),
              sv::Format("non-descriptive identifier '{}'; choose a domain-specific name", f.name));
        }
      }
    };
    for (const auto& it : ctx.unit->unit_items) {
      if (const auto* c = std::get_if<syntax::ClassDecl>(&it.node); c != nullptr) {
        check_cls(*c);
      }
    }
  }

  // SVL-MNT-049: vowel-stripped unclear abbreviation (>= 5-letter alphabetic segment without
  // vowels).
  if (ctx.Enabled("SVL-MNT-049")) {
    for (const syntax::Token& tok : ctx.raw_tokens) {
      if (tok.kind != syntax::TokenKind::kIdent) {
        continue;
      }
      std::string_view name = tok.text;
      size_t p = 0;
      while (p < name.size()) {
        const size_t us = name.find('_', p);
        const std::string_view seg =
            (us == std::string_view::npos) ? name.substr(p) : name.substr(p, us - p);
        if (seg.size() >= 5u && IsAllAlpha(seg) && !HasVowel(seg) &&
            !IsCommonDvAbbrev(LowerAscii(seg))) {
          ctx.Emit("SVL-MNT-049", LintSeverity::kInfo, tok.loc.line, tok.loc.column,
                   static_cast<uint32_t>(tok.text.size()),
                   sv::Format("unclear vowel-stripped abbreviation '{}' in '{}'", seg, tok.text));
          break;
        }
        if (us == std::string_view::npos) {
          break;
        }
        p = us + 1;
      }
    }
  }

  // SVL-MNT-050: redundant comment merely repeating the immediately following call words.
  if (ctx.Enabled("SVL-MNT-050")) {
    for (size_t i = 0; i + 1 < raw_lines.size(); ++i) {
      const std::string_view ct = TrimS(raw_lines[i].first);
      const std::string_view nt = TrimS(masked_lines[i + 1].first);
      if (!ct.starts_with("//") || nt.empty() || ct.find("SVL-MNT") != std::string_view::npos) {
        continue;
      }
      // Extract call identifier on next line (`foo_bar();`).
      const size_t lp = nt.find('(');
      if (lp == std::string_view::npos) {
        continue;
      }
      const std::string_view callee = TrimS(nt.substr(0, lp));
      if (callee.find('_') == std::string_view::npos) {
        continue;
      }
      // Compare normalized words of comment (stripping stop words "the"/"a") vs callee segments.
      std::vector<std::string> cwords;
      std::string_view body = TrimS(ct.substr(2));
      size_t p = 0;
      while (p < body.size()) {
        while (p < body.size() && std::isalpha(static_cast<unsigned char>(body[p])) == 0) {
          ++p;
        }
        const size_t s = p;
        while (p < body.size() && std::isalpha(static_cast<unsigned char>(body[p])) != 0) {
          ++p;
        }
        if (p > s) {
          const std::string w = LowerAscii(body.substr(s, p - s));
          if (w != "the" && w != "a" && w != "an") {
            cwords.push_back(w);
          }
        }
      }
      std::vector<std::string> kwords;
      size_t kp = 0;
      while (kp < callee.size()) {
        const size_t us = callee.find('_', kp);
        const std::string_view seg =
            (us == std::string_view::npos) ? callee.substr(kp) : callee.substr(kp, us - kp);
        if (!seg.empty()) {
          kwords.push_back(LowerAscii(seg));
        }
        if (us == std::string_view::npos) {
          break;
        }
        kp = us + 1;
      }
      if (!cwords.empty() && cwords == kwords) {
        ctx.Emit("SVL-MNT-050", LintSeverity::kInfo, static_cast<uint32_t>(i + 1), 1,
                 static_cast<uint32_t>(ct.size()),
                 "redundant comment restates the code without explaining why");
      }
    }
  }

  // SVL-MNT-051: UVM component/sequence class lacking a descriptive doc comment.
  if (ctx.Enabled("SVL-MNT-051")) {
    for (const RawClassSpan& cls : ExtractRawClasses(masked, ctx)) {
      const bool needs_doc = cls.base == "uvm_scoreboard" || cls.base == "uvm_driver" ||
                             cls.base == "uvm_monitor" || cls.base == "uvm_agent" ||
                             cls.base == "uvm_env" || cls.base == "uvm_sequence" ||
                             cls.base == "uvm_test";
      if (!needs_doc) {
        continue;
      }
      bool has_doc = false;
      if (cls.start_line >= 2 && cls.start_line - 2 < raw_lines.size()) {
        const std::string_view prev = TrimS(raw_lines[cls.start_line - 2].first);
        if ((prev.starts_with("//") || prev.ends_with("*/")) &&
            prev.find("Copyright") == std::string_view::npos &&
            prev.find("SVL-MNT-051") == std::string_view::npos) {
          has_doc = true;
        }
      }
      if (!has_doc) {
        ctx.Emit("SVL-MNT-051", LintSeverity::kInfo, cls.start_line, 1,
                 static_cast<uint32_t>(cls.name.size()),
                 sv::Format("UVM testbench class '{}' lacks a descriptive doc comment", cls.name));
      }
    }
  }
}

}  // namespace

void RunTypesReadabilityRules(LintContext& ctx) {
  const std::string masked = MaskComments(ctx.content, /*mask_strings=*/true);
  const std::string masked_keep_str = MaskComments(ctx.content, /*mask_strings=*/false);
  CheckRtlTbBridge(ctx, masked);
  CheckSmells(ctx, masked, masked_keep_str);
  CheckErrorsCategory(ctx, masked, masked_keep_str);
  CheckTypesCategory(ctx, masked);
  CheckMetricsCategory(ctx, masked);
  CheckReadabilityCategory(ctx, masked);
}

}  // namespace sv::lint::detail
