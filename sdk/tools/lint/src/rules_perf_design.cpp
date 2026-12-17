// =============================================================================
// rules_perf_design.cpp — Performance, Deadcode & Design Canonical Rules (48 rules):
//   performance (14), deadcode (17), design (17)
// =============================================================================

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <queue>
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

namespace sv::lint::detail {

namespace {

std::string_view TrimL4(std::string_view s) noexcept {
  size_t i = 0;
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
    ++i;
  }
  return s.substr(i);
}

std::string_view Trim4(std::string_view s) noexcept {
  s = TrimL4(s);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
    s.remove_suffix(1);
  }
  return s;
}

std::string_view TrimAll4(std::string_view s) noexcept {
  size_t i = 0;
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) {
    ++i;
  }
  s = s.substr(i);
  while (!s.empty() &&
         (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
    s.remove_suffix(1);
  }
  return s;
}

std::string ReadIdent4(std::string_view s, size_t pos) {
  while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) {
    ++pos;
  }
  const size_t st = pos;
  while (pos < s.size() && IsIdentChar(s[pos])) {
    ++pos;
  }
  return std::string(s.substr(st, pos - st));
}

uint32_t CountWordOccurrences(std::string_view text, std::string_view word) {
  if (word.empty()) {
    return 0;
  }
  uint32_t n = 0;
  size_t pos = 0;
  while ((pos = FindWord(text, word, pos)) != std::string_view::npos) {
    ++n;
    pos += word.size();
  }
  return n;
}

struct ClassInfo4 {
  std::string name;
  std::string base;
  size_t start = 0;
  size_t end = 0;
  uint32_t start_line = 1;
};

std::vector<ClassInfo4> ScanClasses4(std::string_view masked, const LintContext& ctx) {
  std::vector<ClassInfo4> out;
  size_t pos = 0;
  while ((pos = FindWord(masked, "class", pos)) != std::string_view::npos) {
    const size_t ls = masked.rfind('\n', pos);
    const std::string_view pre = masked.substr(ls == std::string_view::npos ? 0 : ls + 1,
                                               pos - (ls == std::string_view::npos ? 0 : ls + 1));
    if (FindWord(pre, "typedef") != std::string_view::npos) {
      pos += 5;
      continue;
    }
    const std::string cname = ReadIdent4(masked, pos + 5);
    const size_t semi = masked.find(';', pos);
    const size_t ec = FindWord(masked, "endclass", pos);
    if (semi == std::string_view::npos || ec == std::string_view::npos) {
      pos += 5;
      continue;
    }
    std::string base;
    const std::string_view hdr = masked.substr(pos, semi - pos);
    if (const size_t ext = FindWord(hdr, "extends"); ext != std::string_view::npos) {
      base = ReadIdent4(hdr, ext + 7);
    }
    out.push_back(ClassInfo4{
        .name = cname,
        .base = base,
        .start = pos,
        .end = ec + 8,
        .start_line = ctx.LineCol(pos).first,
    });
    pos = ec + 8;
  }
  return out;
}

// =============================================================================
// 1. Performance (14 rules): SVL-PRF-001..013, SVL-PRF-016
// =============================================================================
void CheckPerformanceRules(LintContext& ctx, std::string_view masked,
                           std::string_view masked_keep_str) {
  const auto lines = SplitLinesWithOffsets(masked);

  // SVL-PRF-001: passing dynamic array / queue / unpacked array by value (missing `ref`/`const
  // ref`).
  if (ctx.Enabled("SVL-PRF-001")) {
    size_t pos = 0;
    while (pos < masked.size()) {
      const size_t pf = FindWord(masked, "function", pos);
      const size_t pt = FindWord(masked, "task", pos);
      const size_t start = std::min(pf, pt);
      if (start == std::string_view::npos) {
        break;
      }
      const size_t lp = masked.find('(', start);
      const size_t rp =
          (lp != std::string_view::npos) ? masked.find(')', lp) : std::string_view::npos;
      const size_t semi = masked.find(';', start);
      if (lp != std::string_view::npos && rp != std::string_view::npos &&
          semi != std::string_view::npos && rp < semi) {
        const std::string_view plist = masked.substr(lp + 1, rp - lp - 1);
        size_t p = 0;
        while (p < plist.size()) {
          const size_t cm = plist.find(',', p);
          const std::string_view arg =
              Trim4(cm == std::string_view::npos ? plist.substr(p) : plist.substr(p, cm - p));
          if ((arg.find("[]") != std::string_view::npos ||
               arg.find("[$]") != std::string_view::npos) &&
              FindWord(arg, "ref") == std::string_view::npos) {
            const size_t arg_abs = lp + 1 + static_cast<size_t>(arg.data() - plist.data());
            const auto [ln, col] = ctx.LineCol(arg_abs);
            std::optional<LintFix> fix;
            if (arg.starts_with("input ")) {
              fix = MakeFix("Pass read-only aggregate argument by 'const ref'", arg_abs, 5,
                            "const ref", FixSafety::kUnsafe);
            } else if (!arg.starts_with("output ") && !arg.starts_with("inout ")) {
              fix = MakeFix("Pass read-only aggregate argument by 'const ref'", arg_abs, 0,
                            "const ref ", FixSafety::kUnsafe);
            }
            ctx.Emit("SVL-PRF-001", LintSeverity::kWarning, ln, col, 2,
                     "dynamic array/queue parameter passed by value; use 'const ref' or 'ref'",
                     std::move(fix));
          }
          if (cm == std::string_view::npos) {
            break;
          }
          p = cm + 1;
        }
      }
      pos = start + 4;
    }
  }

  // SVL-PRF-002: `.sum()` / `.product()` without `with (...)` width cast on byte/bit arrays.
  if (ctx.Enabled("SVL-PRF-002")) {
    for (const std::string_view meth : {".sum()", ".product()"}) {
      size_t pos = 0;
      while ((pos = masked.find(meth, pos)) != std::string_view::npos) {
        const std::string_view after = TrimL4(masked.substr(pos + meth.size()));
        if (!after.starts_with("with")) {
          const auto [ln, col] = ctx.LineCol(pos);
          ctx.Emit("SVL-PRF-002", LintSeverity::kWarning, ln, col,
                   static_cast<uint32_t>(meth.size()),
                   "array reduction without 'with (int'(item))' evaluates at element bit width");
        }
        pos += meth.size();
      }
    }
  }

  // SVL-PRF-003 (incremental `arr = new[arr.size() + 1](arr)` in loop),
  // SVL-PRF-010 (string concat in loop), SVL-PRF-011 (`new[...]` dyn array in loop),
  // SVL-PRF-016 (`new()` class allocation in loop).
  if (ctx.Enabled("SVL-PRF-003") || ctx.Enabled("SVL-PRF-010") || ctx.Enabled("SVL-PRF-011") ||
      ctx.Enabled("SVL-PRF-016")) {
    size_t pos = 0;
    while (pos < masked.size()) {
      const size_t p1 = FindWord(masked, "for", pos);
      const size_t p2 = FindWord(masked, "while", pos);
      const size_t p3 = FindWord(masked, "foreach", pos);
      const size_t p4 = FindWord(masked, "repeat", pos);
      const size_t lp = std::min({p1, p2, p3, p4});
      if (lp == std::string_view::npos) {
        break;
      }
      const size_t beg = FindWord(masked, "begin", lp);
      const size_t end = (beg != std::string_view::npos) ? FindWord(masked, "end", beg + 5)
                                                         : masked.find(';', lp + 10);
      if (end == std::string_view::npos) {
        break;
      }
      const std::string_view body = masked.substr(lp, end - lp);
      if (ctx.Enabled("SVL-PRF-003")) {
        if (const size_t hit = body.find("new[");
            hit != std::string_view::npos && body.find(".size()", hit) != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(lp + hit);
          ctx.Emit("SVL-PRF-003", LintSeverity::kWarning, ln, col, 4,
                   "incremental dynamic array reallocation inside loop causes O(N^2) copying");
        }
      }
      if (ctx.Enabled("SVL-PRF-011")) {
        if (const size_t hit = body.find("new["); hit != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(lp + hit);
          ctx.Emit("SVL-PRF-011", LintSeverity::kWarning, ln, col, 4,
                   "dynamic array allocation 'new[...]' inside loop; preallocate outside loop");
        }
      }
      if (ctx.Enabled("SVL-PRF-010")) {
        // String concatenation `{str, ...}` or `s = {s, ...}` inside loop.
        if (const size_t hit = body.find("= {"); hit != std::string_view::npos) {
          const size_t semi = body.find(';', hit);
          const std::string_view seg =
              (semi != std::string_view::npos) ? body.substr(hit, semi - hit) : body.substr(hit);
          if (seg.find(',') != std::string_view::npos &&
              (masked_keep_str.substr(lp + hit, seg.size()).find('"') != std::string_view::npos ||
               body.find("$sformatf") != std::string_view::npos)) {
            const auto [ln, col] = ctx.LineCol(lp + hit);
            ctx.Emit("SVL-PRF-010", LintSeverity::kWarning, ln, col, 3,
                     "string concatenation inside loop causes O(N^2) allocations");
          }
        }
      }
      if (ctx.Enabled("SVL-PRF-016")) {
        if (const size_t hit = body.find("new("); hit != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(lp + hit);
          ctx.Emit("SVL-PRF-016", LintSeverity::kWarning, ln, col, 3,
                   "class allocation 'new()' inside hot loop; consider object reuse");
        }
      }
      pos = end + 3;
    }
  }

  // SVL-PRF-004: `#0` procedural zero delay.
  if (ctx.Enabled("SVL-PRF-004")) {
    size_t pos = 0;
    while ((pos = masked.find("#0", pos)) != std::string_view::npos) {
      const bool next_ok =
          (pos + 2 >= masked.size()) ||
          (!std::isdigit(static_cast<unsigned char>(masked[pos + 2])) && masked[pos + 2] != '.');
      if (next_ok && (pos == 0 || !IsIdentChar(masked[pos - 1]))) {
        // Skip clocking `output #0`.
        const size_t ls = masked.rfind('\n', pos);
        const std::string_view ln =
            masked.substr(ls == std::string_view::npos ? 0 : ls + 1,
                          pos - (ls == std::string_view::npos ? 0 : ls + 1));
        if (FindWord(ln, "output") == std::string_view::npos &&
            FindWord(ln, "input") == std::string_view::npos) {
          const auto [lno, col] = ctx.LineCol(pos);
          ctx.Emit("SVL-PRF-004", LintSeverity::kWarning, lno, col, 2,
                   "procedural '#0' causes Inactive-region delta thrashing");
        }
      }
      pos += 2;
    }
  }

  // SVL-PRF-005: eager `$sformatf` inside `uvm_report_info` (unshielded by verbosity macro).
  if (ctx.Enabled("SVL-PRF-005")) {
    size_t pos = 0;
    while ((pos = masked_keep_str.find("uvm_report_info(", pos)) != std::string_view::npos) {
      const size_t semi = masked_keep_str.find(';', pos);
      if (semi != std::string_view::npos &&
          masked_keep_str.substr(pos, semi - pos).find("$sformatf") != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(pos);
        ctx.Emit("SVL-PRF-005", LintSeverity::kWarning, ln, col, 15,
                 "eager $sformatf() inside uvm_report_info(); use `uvm_info macro to guard format");
      }
      pos += 16;
    }
  }

  // SVL-PRF-006: string-keyed associative array (`T map[string]`).
  if (ctx.Enabled("SVL-PRF-006")) {
    size_t pos = 0;
    while ((pos = masked.find("[string]", pos)) != std::string_view::npos) {
      const auto [ln, col] = ctx.LineCol(pos);
      ctx.Emit(
          "SVL-PRF-006", LintSeverity::kWarning, ln, col, 8,
          "associative array indexed by 'string' incurs high hashing overhead; prefer int/enum");
      pos += 8;
    }
  }

  // SVL-PRF-007: `q = {q, elem}` queue concatenation append.
  if (ctx.Enabled("SVL-PRF-007")) {
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view raw_ln = lines[i].first;
      const std::string_view t = Trim4(raw_ln);
      const size_t eq = t.find("= {");
      if (eq != std::string_view::npos) {
        const std::string lhs = ReadIdent4(t, 0);
        const std::string_view rhs = t.substr(eq + 3);
        if (!lhs.empty() && FindWord(rhs, lhs) != std::string_view::npos &&
            rhs.find(',') != std::string_view::npos &&
            FindWord(masked, lhs + "[$]") != std::string_view::npos) {
          std::optional<LintFix> fix;
          const size_t rb = rhs.find('}');
          const size_t cm = rhs.find(',');
          if (rb != std::string_view::npos && cm != std::string_view::npos && cm < rb &&
              rhs.find(',', cm + 1) > rb) {
            const std::string_view a = Trim4(rhs.substr(0, cm));
            const std::string_view b = Trim4(rhs.substr(cm + 1, rb - cm - 1));
            const size_t stmt_start =
                lines[i].second + static_cast<size_t>(t.data() - raw_ln.data());
            const size_t stmt_len = eq + 3 + rb + 1;
            if (a == lhs && !b.empty()) {
              fix = MakeFix("Replace concatenation with push_back()", stmt_start, stmt_len,
                            sv::Format("{}.push_back({})", lhs, b), FixSafety::kSafe);
            } else if (b == lhs && !a.empty()) {
              fix = MakeFix("Replace concatenation with push_front()", stmt_start, stmt_len,
                            sv::Format("{}.push_front({})", lhs, a), FixSafety::kSafe);
            }
          }
          ctx.Emit(
              "SVL-PRF-007", LintSeverity::kWarning, static_cast<uint32_t>(i + 1), 1,
              static_cast<uint32_t>(lhs.size()),
              sv::Format("queue '{}' appended via concatenation; use '{}.push_back()'", lhs, lhs),
              std::move(fix));
        }
      }
    }
  }

  // SVL-PRF-008: `q = q[1:$]` queue slice pop-first.
  if (ctx.Enabled("SVL-PRF-008")) {
    size_t pos = 0;
    while ((pos = masked.find("[1:$]", pos)) != std::string_view::npos) {
      const auto [ln, col] = ctx.LineCol(pos);
      std::optional<LintFix> fix;
      size_t ls = masked.rfind('\n', pos);
      ls = (ls == std::string_view::npos) ? 0 : ls + 1;
      const std::string_view prefix = masked.substr(ls, pos - ls);
      const std::string_view pt = Trim4(prefix);
      const size_t eq = pt.find('=');
      if (eq != std::string_view::npos) {
        const std::string lhs = ReadIdent4(pt, 0);
        const std::string rhs = ReadIdent4(Trim4(pt.substr(eq + 1)), 0);
        if (!lhs.empty() && lhs == rhs) {
          const size_t stmt_start = ls + static_cast<size_t>(pt.data() - prefix.data());
          const size_t stmt_end = pos + 5;
          fix = MakeFix(sv::Format("Replace queue slice with void'({}.pop_front())", lhs),
                        stmt_start, stmt_end - stmt_start, sv::Format("void'({}.pop_front())", lhs),
                        FixSafety::kSafe);
        }
      }
      ctx.Emit("SVL-PRF-008", LintSeverity::kWarning, ln, col, 5,
               "queue head removal via '[1:$]' copies entire queue; use 'pop_front()'",
               std::move(fix));
      pos += 5;
    }
  }

  // SVL-PRF-009: nonblocking assignment `<=` on class property.
  if (ctx.Enabled("SVL-PRF-009")) {
    for (const ClassInfo4& cls : ScanClasses4(masked, ctx)) {
      const std::string_view body = masked.substr(cls.start, cls.end - cls.start);
      const auto blines = SplitLinesWithOffsets(body);
      for (const auto& [bl, off] : blines) {
        const std::string_view t = Trim4(bl);
        const size_t nba = t.find("<=");
        if (nba != std::string_view::npos && FindWord(t, "if") == std::string_view::npos &&
            FindWord(t, "for") == std::string_view::npos &&
            FindWord(t, "while") == std::string_view::npos &&
            t.substr(0, nba).find("vif.") == std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(cls.start + off + nba);
          ctx.Emit("SVL-PRF-009", LintSeverity::kWarning, ln, col, 2,
                   "nonblocking assignment '<=' on class property; use blocking '='");
        }
      }
    }
  }

  // SVL-PRF-012: unbounded dynamic array in constraint (`rand T arr[];` without `.size()`
  // upper+lower bound).
  if (ctx.Enabled("SVL-PRF-012") && ctx.unit != nullptr) {
    auto check_cls = [&](const syntax::ClassDecl& cls) {
      if (!ctx.InPrimaryFile(cls.loc)) {
        return;
      }
      for (const auto& f : cls.fields) {
        if (f.rand_qual != syntax::AstRandQual::kNone && !f.unpacked_dims.empty() &&
            f.unpacked_dims[0].kind == syntax::RangeDim::Kind::kDynamic) {
          const std::string sz = f.name + ".size()";
          const size_t sz_pos = masked.find(sz);
          bool missing_bound = (sz_pos == std::string_view::npos);
          if (!missing_bound) {
            // Check whether both lower and upper bounds exist on `.size()`.
            bool has_lo = false;
            bool has_hi = false;
            size_t p = 0;
            while ((p = masked.find(sz, p)) != std::string_view::npos) {
              const size_t le = masked.find(';', p);
              const std::string_view stmt =
                  masked.substr(p, (le == std::string_view::npos ? masked.size() : le) - p);
              if (stmt.find("inside") != std::string_view::npos ||
                  stmt.find("==") != std::string_view::npos) {
                has_lo = true;
                has_hi = true;
              }
              if (stmt.find('>') != std::string_view::npos) {
                has_lo = true;
              }
              if (stmt.find('<') != std::string_view::npos) {
                has_hi = true;
              }
              p += sz.size();
            }
            missing_bound = !(has_lo && has_hi);
          }
          if (missing_bound) {
            ctx.Emit("SVL-PRF-012", LintSeverity::kError, f.loc.line, f.loc.column,
                     static_cast<uint32_t>(f.name.size()),
                     sv::Format("rand dynamic array '{}' lacks both lower and upper size bounds",
                                f.name));
          }
        }
      }
    };
    for (const auto& it : ctx.unit->unit_items) {
      if (const auto* c = std::get_if<syntax::ClassDecl>(&it.node); c != nullptr) {
        check_cls(*c);
      }
    }
  }

  // SVL-PRF-013: `fork` inside clocked `always_ff` / `always @(posedge ...)` loop.
  if (ctx.Enabled("SVL-PRF-013")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "always_ff", pos)) != std::string_view::npos) {
      const size_t endm = FindWord(masked, "endmodule", pos);
      const size_t next_a = FindWord(masked, "always", pos + 9);
      const size_t bound = std::min(endm, next_a);
      const std::string_view blk =
          masked.substr(pos, (bound == std::string_view::npos ? masked.size() : bound) - pos);
      if (const size_t fk = FindWord(blk, "fork"); fk != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(pos + fk);
        ctx.Emit("SVL-PRF-013", LintSeverity::kError, ln, col, 4,
                 "'fork' inside clocked always_ff spawns threads every clock cycle");
      }
      pos += 9;
    }
  }
}

// =============================================================================
// 2. Deadcode (17 rules): SVL-DED-001..017
// =============================================================================
void CheckDeadcodeRules(LintContext& ctx, std::string_view masked) {
  const auto lines = SplitLinesWithOffsets(masked);

  // SVL-DED-001: unused local variable inside a function/task.
  if (ctx.Enabled("SVL-DED-001")) {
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
      const auto blines = SplitLinesWithOffsets(body);
      for (size_t i = 1; i < blines.size(); ++i) {
        const std::string_view t = Trim4(blines[i].first);
        for (const std::string_view ty : {"int ", "bit ", "logic ", "byte ", "string ", "real "}) {
          if (t.starts_with(ty)) {
            const std::string vname = ReadIdent4(t, ty.size());
            if (!vname.empty() && vname != "unsigned" && vname != "signed" &&
                CountWordOccurrences(body, vname) == 1u) {
              const auto [ln, col] = ctx.LineCol(start + blines[i].second);
              ctx.Emit("SVL-DED-001", LintSeverity::kWarning, ln, col,
                       static_cast<uint32_t>(vname.size()),
                       sv::Format("local variable '{}' is declared but never used", vname));
            }
          }
        }
      }
      pos = end + 7;
    }
  }

  // SVL-DED-002: unreachable statement immediately after `return ...;`.
  if (ctx.Enabled("SVL-DED-002")) {
    for (size_t i = 0; i + 1 < lines.size(); ++i) {
      const std::string_view cur = Trim4(lines[i].first);
      if (cur.starts_with("return ") || cur == "return;") {
        for (size_t j = i + 1; j < lines.size(); ++j) {
          const std::string_view nxt = Trim4(lines[j].first);
          if (nxt.empty()) {
            continue;
          }
          if (!nxt.starts_with("end") && !nxt.starts_with("else") && !nxt.starts_with("default") &&
              nxt.find(':') == std::string_view::npos) {
            ctx.Emit("SVL-DED-002", LintSeverity::kWarning, static_cast<uint32_t>(j + 1), 1, 6,
                     "unreachable statement after 'return'");
          }
          break;
        }
      }
    }
  }

  // SVL-DED-003: accidental empty conditional `if (...);` (not intentional `if (...) ; else`).
  if (ctx.Enabled("SVL-DED-003")) {
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view t = Trim4(lines[i].first);
      if (t.starts_with("if") && (t.size() == 2 || !IsIdentChar(t[2]))) {
        const size_t lp = t.find('(');
        if (lp != std::string_view::npos) {
          int depth = 0;
          size_t rp = std::string_view::npos;
          for (size_t k = lp; k < t.size(); ++k) {
            if (t[k] == '(') {
              ++depth;
            } else if (t[k] == ')') {
              --depth;
              if (depth == 0) {
                rp = k;
                break;
              }
            }
          }
          if (rp != std::string_view::npos) {
            const std::string_view after = Trim4(t.substr(rp + 1));
            if (after.starts_with(';')) {
              const std::string_view rest = Trim4(after.substr(1));
              if (!rest.starts_with("else")) {
                ctx.Emit("SVL-DED-003", LintSeverity::kError, static_cast<uint32_t>(i + 1), 1, 2,
                         "accidental empty semicolon ';' immediately after 'if (...)'");
              }
            }
          }
        }
      }
    }
  }

  // SVL-DED-004: consecutive dead store (`x = expr1; x = expr2;` on adjacent lines).
  if (ctx.Enabled("SVL-DED-004")) {
    std::string prev_lhs;
    size_t prev_line = 0;
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view t = Trim4(lines[i].first);
      if (t.empty()) {
        continue;
      }
      const size_t eq = t.find(" = ");
      if (eq != std::string_view::npos && FindWord(t, "if") == std::string_view::npos &&
          FindWord(t, "for") == std::string_view::npos &&
          FindWord(t, "int") == std::string_view::npos &&
          FindWord(t, "localparam") == std::string_view::npos) {
        const std::string lhs = std::string(Trim4(t.substr(0, eq)));
        const std::string_view rhs = t.substr(eq + 3);
        if (!lhs.empty() && lhs == prev_lhs && FindWord(rhs, lhs) == std::string_view::npos) {
          ctx.Emit("SVL-DED-004", LintSeverity::kWarning, static_cast<uint32_t>(prev_line), 1,
                   static_cast<uint32_t>(lhs.size()),
                   sv::Format("consecutive dead store to '{}'; first value is overwritten", lhs));
        }
        prev_lhs = lhs;
        prev_line = i + 1;
      } else {
        prev_lhs.clear();
      }
    }
  }

  // SVL-DED-005 (unread class property) & SVL-DED-006 (unwritten class property).
  if ((ctx.Enabled("SVL-DED-005") || ctx.Enabled("SVL-DED-006")) && ctx.unit != nullptr) {
    // Collect AST classes from $unit, packages, and modules in the primary file.
    std::vector<const syntax::ClassDecl*> ast_classes;
    auto collect_items = [&](const std::vector<syntax::ModuleItem>& items) {
      for (const auto& it : items) {
        if (const auto* ac = std::get_if<syntax::ClassDecl>(&it.node);
            ac != nullptr && ctx.InPrimaryFile(ac->loc)) {
          ast_classes.push_back(ac);
        }
      }
    };
    collect_items(ctx.unit->unit_items);
    for (const auto& pkg : ctx.unit->packages) {
      collect_items(pkg.items);
    }
    for (const auto& mod : ctx.unit->modules) {
      collect_items(mod.items);
    }

    auto has_whole_receiver_call = [](std::string_view s, std::string_view name,
                                      std::string_view method_prefix) -> bool {
      size_t pos = 0;
      while ((pos = FindWord(s, name, pos)) != std::string_view::npos) {
        const size_t after = pos + name.size();
        if (s.substr(after).starts_with(method_prefix)) {
          // Ensure it is `name.method` or `this.name.method` (not `other.name.method`).
          if (pos == 0 || s[pos - 1] != '.' ||
              (pos >= 5 && s.substr(pos - 5, 5) == "this." &&
               (pos == 5 || !IsIdentChar(s[pos - 6])))) {
            return true;
          }
        }
        pos += name.size();
      }
      return false;
    };

    for (const ClassInfo4& cls : ScanClasses4(masked, ctx)) {
      const std::string_view body = masked.substr(cls.start, cls.end - cls.start);
      const auto blines = SplitLinesWithOffsets(body);

      // Lazily compute external `.prop` reads outside this class in the same file.
      bool external_reads_built = false;
      std::unordered_set<std::string> same_file_ext_reads;
      auto ensure_external_reads = [&]() {
        if (external_reads_built) {
          return;
        }
        external_reads_built = true;
        std::vector<std::string> ext;
        if (cls.start > 0) {
          CollectExternalMemberReads(masked.substr(0, cls.start), ext);
        }
        if (cls.end < masked.size()) {
          CollectExternalMemberReads(masked.substr(cls.end), ext);
        }
        same_file_ext_reads.insert(ext.begin(), ext.end());
      };

      for (const syntax::ClassDecl* ac : ast_classes) {
        if (ac->name != cls.name) {
          continue;
        }
        for (const auto& f : ac->fields) {
          if (f.rand_qual != syntax::AstRandQual::kNone) {
            continue;
          }
          bool has_write = false;
          bool has_read = false;

          auto scan_frag = [&](std::string_view frag) {
            frag = Trim4(frag);
            if (frag.empty() || FindWord(frag, f.name) == std::string_view::npos) {
              return;
            }
            const AssignOpMatch assign = FindAssignOp(frag);
            if (assign.Found()) {
              const std::string_view lhs = Trim4(frag.substr(0, assign.op_pos));
              const std::string_view rhs = frag.substr(assign.rhs_start);
              if (FindWord(rhs, f.name) != std::string_view::npos) {
                has_read = true;
              }
              // Walk `lhs` tracking paren/bracket depth: occurrences inside `(...)` (e.g.
              // `if (flag) x = 1`) or `[...]` (e.g. `arr[idx] = v`) are reads, not writes.
              int pdepth = 0;
              int bdepth = 0;
              for (size_t i = 0; i < lhs.size(); ++i) {
                const char c = lhs[i];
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
                if (lhs.substr(i).starts_with(f.name)) {
                  const bool left_ok = (i == 0) || !IsIdentChar(lhs[i - 1]);
                  const bool right_ok =
                      (i + f.name.size() >= lhs.size()) || !IsIdentChar(lhs[i + f.name.size()]);
                  if (left_ok && right_ok) {
                    if (pdepth > 0 || bdepth > 0) {
                      has_read = true;
                    } else {
                      has_write = true;
                      if (assign.is_compound) {
                        has_read = true;
                      }
                    }
                    i += f.name.size() - 1;
                  }
                }
              }
              return;
            }

            // No top-level assignment: check standalone `++`/`--` vs expression `++`/`--`.
            const std::string inc_post = f.name + "++";
            const std::string dec_post = f.name + "--";
            const std::string inc_pre = "++" + f.name;
            const std::string dec_pre = "--" + f.name;
            const bool has_inc_dec = (frag.find(inc_post) != std::string_view::npos ||
                                      frag.find(dec_post) != std::string_view::npos ||
                                      frag.find(inc_pre) != std::string_view::npos ||
                                      frag.find(dec_pre) != std::string_view::npos);
            if (has_inc_dec) {
              has_write = true;
              const bool bare_stmt =
                  (frag == inc_post || frag == dec_post || frag == inc_pre || frag == dec_pre ||
                   frag == ("this." + inc_post) || frag == ("this." + dec_post) ||
                   frag == ("++this." + f.name) || frag == ("--this." + f.name));
              if (!bare_stmt) {
                has_read = true;
              }
              return;
            }

            // Container mutators (`push_back`, `push_front`, `insert`, `delete`, `pop_back/front`).
            if (has_whole_receiver_call(frag, f.name, ".push_") ||
                has_whole_receiver_call(frag, f.name, ".insert(") ||
                has_whole_receiver_call(frag, f.name, ".delete(")) {
              has_write = true;
              // Check if `f.name` is also read inside the call arguments.
              if (const size_t lp = frag.find('(');
                  lp != std::string_view::npos &&
                  FindWord(frag.substr(lp + 1), f.name) != std::string_view::npos) {
                has_read = true;
              }
              return;
            }
            if (has_whole_receiver_call(frag, f.name, ".pop_")) {
              has_write = true;
              const bool discarded = frag.starts_with(f.name + ".pop_") ||
                                     frag.starts_with("this." + f.name + ".pop_") ||
                                     frag.starts_with("void'(" + f.name + ".pop_") ||
                                     frag.starts_with("void'(this." + f.name + ".pop_");
              if (!discarded) {
                has_read = true;
              }
              return;
            }

            // All other occurrences (comparisons `==`/`!=`/`<=`/`>=`, unary `!flag`/`~mask`,
            // indexed/assoc-array reads `arr[k]`, `return x + m_bias`, call args, etc.) are reads.
            has_read = true;
          };

          for (const auto& [bl, boff] : blines) {
            const uint32_t line_no = ctx.LineCol(cls.start + boff).first;
            if (line_no == f.loc.line) {
              continue;  // Declaration line.
            }
            if (FindWord(bl, f.name) == std::string_view::npos) {
              continue;
            }
            // Split line into `;`-separated statement fragments at paren/bracket depth 0.
            size_t seg_start = 0;
            int sp = 0;
            int sb = 0;
            for (size_t i = 0; i < bl.size(); ++i) {
              const char c = bl[i];
              if (c == '(') {
                ++sp;
              } else if (c == ')' && sp > 0) {
                --sp;
              } else if (c == '[') {
                ++sb;
              } else if (c == ']' && sb > 0) {
                --sb;
              } else if (c == ';' && sp == 0 && sb == 0) {
                scan_frag(bl.substr(seg_start, i - seg_start));
                seg_start = i + 1;
              }
            }
            if (seg_start < bl.size()) {
              scan_frag(bl.substr(seg_start));
            }
          }

          // Public (non-`local`, non-`protected`) properties may be read externally via `.prop`
          // in other classes in the same file or across sibling linted files.
          if (!has_read && !f.is_local && !f.is_protected) {
            if (std::ranges::find(ctx.options.external_member_reads, f.name) !=
                ctx.options.external_member_reads.end()) {
              has_read = true;
            } else {
              ensure_external_reads();
              if (same_file_ext_reads.contains(f.name)) {
                has_read = true;
              }
            }
          }

          if (ctx.Enabled("SVL-DED-005") && has_write && !has_read) {
            ctx.Emit("SVL-DED-005", LintSeverity::kWarning, f.loc.line, f.loc.column,
                     static_cast<uint32_t>(f.name.size()),
                     sv::Format("class property '{}' is written but never read", f.name));
          }
          if (ctx.Enabled("SVL-DED-006") && has_read && !has_write && f.init == nullptr &&
              f.type.kind != syntax::BaseTypeKind::kEvent) {
            ctx.Emit("SVL-DED-006", LintSeverity::kWarning, f.loc.line, f.loc.column,
                     static_cast<uint32_t>(f.name.size()),
                     sv::Format("class property '{}' is read but never written", f.name));
          }
        }
      }
    }
  }

  // SVL-DED-007: unused pure routine return value (`$sformatf(...)` / `$clog2(...)` called as bare
  // statement).
  if (ctx.Enabled("SVL-DED-007")) {
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view t = Trim4(lines[i].first);
      if ((t.starts_with("$sformatf(") || t.starts_with("$clog2(") || t.starts_with("$bits(") ||
           t.starts_with("$countones(") || t.starts_with("$signed(") ||
           t.starts_with("$unsigned(") || t.find(".size();") != std::string_view::npos) &&
          t.find('=') == std::string_view::npos &&
          FindWord(t, "return") == std::string_view::npos &&
          FindWord(t, "if") == std::string_view::npos) {
        ctx.Emit("SVL-DED-007", LintSeverity::kWarning, static_cast<uint32_t>(i + 1), 1, 6,
                 "return value of pure function call is discarded");
      }
    }
  }

  // SVL-DED-008: dead constant-false branch `if (0)` / `if (1'b0)`.
  if (ctx.Enabled("SVL-DED-008")) {
    for (const std::string_view pat : {"if (0)", "if(0)", "if (1'b0)", "if(1'b0)"}) {
      if (const size_t pos = masked.find(pat); pos != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(pos);
        ctx.Emit("SVL-DED-008", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(pat.size()),
                 "constant-false conditional branch is dead code");
      }
    }
  }

  // SVL-DED-009: empty `initial begin end` or `always* begin end`.
  if (ctx.Enabled("SVL-DED-009")) {
    for (const std::string_view kw : {"initial", "always_comb", "always_ff", "always"}) {
      size_t pos = 0;
      while ((pos = FindWord(masked, kw, pos)) != std::string_view::npos) {
        const size_t beg = FindWord(masked, "begin", pos);
        if (beg != std::string_view::npos && beg < pos + 40) {
          const std::string_view after_beg = TrimAll4(masked.substr(beg + 5));
          if (after_beg.starts_with("end") &&
              (after_beg.size() == 3 || !IsIdentChar(after_beg[3]))) {
            const auto [ln, col] = ctx.LineCol(pos);
            ctx.Emit("SVL-DED-009", LintSeverity::kWarning, ln, col,
                     static_cast<uint32_t>(kw.size()), sv::Format("empty '{}' process block", kw));
          }
        }
        pos += kw.size();
      }
    }
  }

  // SVL-DED-010: empty `fork join` / `fork join_any` / `fork join_none`.
  if (ctx.Enabled("SVL-DED-010")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "fork", pos)) != std::string_view::npos) {
      const std::string_view after = TrimAll4(masked.substr(pos + 4));
      if (after.starts_with("join")) {
        const auto [ln, col] = ctx.LineCol(pos);
        size_t jlen = 4;
        if (after.starts_with("join_none")) {
          jlen = 9;
        } else if (after.starts_with("join_any")) {
          jlen = 8;
        }
        const size_t join_end = static_cast<size_t>(after.data() - masked.data()) + jlen;
        ctx.Emit(
            "SVL-DED-010", LintSeverity::kWarning, ln, col, 4, "empty 'fork ... join' block",
            MakeFix("Remove empty fork...join block", pos, join_end - pos, "", FixSafety::kSafe));
      }
      pos += 4;
    }
  }

  // SVL-DED-011: empty non-virtual concrete task or function (skip `new`).
  if (ctx.Enabled("SVL-DED-011")) {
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
      const size_t semi = masked.find(';', start);
      const size_t end =
          FindWord(masked, is_fn ? "endfunction" : "endtask", start + (is_fn ? 8 : 4));
      if (semi == std::string_view::npos || end == std::string_view::npos) {
        break;
      }
      if (FindWord(pre, "virtual") == std::string_view::npos &&
          FindWord(pre, "extern") == std::string_view::npos &&
          FindWord(masked.substr(start, semi - start), "new") == std::string_view::npos) {
        const std::string_view body = TrimAll4(masked.substr(semi + 1, end - semi - 1));
        if (body.empty()) {
          const auto [ln, col] = ctx.LineCol(start);
          ctx.Emit("SVL-DED-011", LintSeverity::kWarning, ln, col, is_fn ? 8u : 4u,
                   "empty concrete function/task body");
        }
      }
      pos = end + 7;
    }
  }

  // SVL-DED-012: unreferenced `localparam` / `parameter`.
  if (ctx.Enabled("SVL-DED-012")) {
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view t = Trim4(lines[i].first);
      if (t.starts_with("localparam ")) {
        const size_t eq = t.find('=');
        if (eq != std::string_view::npos) {
          size_t e = eq;
          while (e > 0 && !IsIdentChar(t[e - 1])) {
            --e;
          }
          size_t b = e;
          while (b > 0 && IsIdentChar(t[b - 1])) {
            --b;
          }
          const std::string pname(t.substr(b, e - b));
          if (!pname.empty() && CountWordOccurrences(masked, pname) == 1u) {
            ctx.Emit("SVL-DED-012", LintSeverity::kWarning, static_cast<uint32_t>(i + 1),
                     static_cast<uint32_t>(b + 1), static_cast<uint32_t>(pname.size()),
                     sv::Format("localparam '{}' is declared but never referenced", pname));
          }
        }
      }
    }
  }

  // SVL-DED-013: unused formal argument in function/task body (non-virtual, non-`new`).
  if (ctx.Enabled("SVL-DED-013")) {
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
      const size_t lp = masked.find('(', start);
      const size_t rp =
          (lp != std::string_view::npos) ? masked.find(')', lp) : std::string_view::npos;
      const size_t end =
          FindWord(masked, is_fn ? "endfunction" : "endtask", start + (is_fn ? 8 : 4));
      if (lp == std::string_view::npos || rp == std::string_view::npos ||
          end == std::string_view::npos) {
        break;
      }
      if (FindWord(pre, "virtual") == std::string_view::npos &&
          FindWord(masked.substr(start, lp - start), "new") == std::string_view::npos) {
        const std::string_view plist = masked.substr(lp + 1, rp - lp - 1);
        const std::string_view body = masked.substr(rp + 1, end - rp - 1);
        size_t p = 0;
        while (p < plist.size()) {
          const size_t cm = plist.find(',', p);
          std::string_view seg =
              Trim4(cm == std::string_view::npos ? plist.substr(p) : plist.substr(p, cm - p));
          if (const size_t eq = seg.find('='); eq != std::string_view::npos) {
            seg = Trim4(seg.substr(0, eq));
          }
          size_t e = seg.size();
          while (e > 0 && IsIdentChar(seg[e - 1])) {
            --e;
          }
          const std::string aname(seg.substr(e));
          if (!aname.empty() && aname != "phase" && aname != "name" && aname != "parent" &&
              !aname.starts_with('_') && !aname.starts_with("unused") &&
              FindWord(body, aname) == std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(lp + 1 + p);
            ctx.Emit("SVL-DED-013", LintSeverity::kWarning, ln, col,
                     static_cast<uint32_t>(aname.size()),
                     sv::Format("argument '{}' is never used in routine body", aname));
          }
          if (cm == std::string_view::npos) {
            break;
          }
          p = cm + 1;
        }
      }
      pos = end + 7;
    }
  }

  // SVL-DED-014: unused `local function` / `local task` inside a class.
  if (ctx.Enabled("SVL-DED-014")) {
    for (const ClassInfo4& cls : ScanClasses4(masked, ctx)) {
      const std::string_view body = masked.substr(cls.start, cls.end - cls.start);
      size_t pos = 0;
      while ((pos = FindWord(body, "local", pos)) != std::string_view::npos) {
        const std::string next = ReadIdent4(body, pos + 5);
        if (next == "function" || next == "task") {
          const size_t lp = body.find('(', pos);
          if (lp != std::string_view::npos) {
            size_t e = lp;
            while (e > 0 && !IsIdentChar(body[e - 1])) {
              --e;
            }
            size_t b = e;
            while (b > 0 && IsIdentChar(body[b - 1])) {
              --b;
            }
            const std::string mname(body.substr(b, e - b));
            // Exclude the declaration itself (and optional `endfunction : mname`).
            uint32_t refs = CountWordOccurrences(body, mname);
            if (body.find(": " + mname) != std::string_view::npos && refs > 0) {
              --refs;
            }
            if (!mname.empty() && refs <= 1u) {
              const auto [ln, col] = ctx.LineCol(cls.start + b);
              ctx.Emit("SVL-DED-014", LintSeverity::kWarning, ln, col,
                       static_cast<uint32_t>(mname.size()),
                       sv::Format("local method '{}' is never called", mname));
            }
          }
        }
        pos += 5;
      }
    }
  }

  // SVL-DED-015: class parameter `#(int P = 1)` never overridden in any specialization in file.
  if (ctx.Enabled("SVL-DED-015") && ctx.unit != nullptr) {
    for (const auto& it : ctx.unit->unit_items) {
      const auto* cls = std::get_if<syntax::ClassDecl>(&it.node);
      if (cls == nullptr || !ctx.InPrimaryFile(cls->loc) || cls->params.empty()) {
        continue;
      }
      if (CountWordOccurrences(masked, cls->name) < 2u) {
        continue;
      }
      // Track which params are overridden across all `cls->name #(...)` specializations (excluding
      // the class declaration itself).
      std::vector<bool> overridden(cls->params.size(), false);
      bool saw_use = false;
      size_t pos = 0;
      while ((pos = FindWord(masked, cls->name, pos)) != std::string_view::npos) {
        // Skip class header (`class <name>`).
        const size_t ls = masked.rfind('\n', pos);
        const std::string_view pre =
            masked.substr(ls == std::string_view::npos ? 0 : ls + 1,
                          pos - (ls == std::string_view::npos ? 0 : ls + 1));
        pos += cls->name.size();
        if (FindWord(pre, "class") != std::string_view::npos) {
          continue;
        }
        saw_use = true;
        const std::string_view after = Trim4(masked.substr(pos));
        if (after.starts_with("#(")) {
          const size_t lp = after.find('(');
          int depth = 0;
          size_t rp = std::string_view::npos;
          for (size_t k = lp; k < after.size(); ++k) {
            if (after[k] == '(') {
              ++depth;
            } else if (after[k] == ')') {
              --depth;
              if (depth == 0) {
                rp = k;
                break;
              }
            }
          }
          if (rp != std::string_view::npos) {
            const std::string_view args = after.substr(lp + 1, rp - lp - 1);
            size_t p_idx = 0;
            size_t a = 0;
            while (a < args.size()) {
              const size_t cm = args.find(',', a);
              const std::string_view seg =
                  Trim4(cm == std::string_view::npos ? args.substr(a) : args.substr(a, cm - a));
              if (seg.starts_with('.')) {
                const std::string nm = ReadIdent4(seg, 1);
                for (size_t idx = 0; idx < cls->params.size(); ++idx) {
                  if (cls->params[idx].name == nm) {
                    overridden[idx] = true;
                  }
                }
              } else if (!seg.empty() && p_idx < cls->params.size()) {
                overridden[p_idx] = true;
              }
              ++p_idx;
              if (cm == std::string_view::npos) {
                break;
              }
              a = cm + 1;
            }
          }
        }
      }
      if (saw_use) {
        for (size_t idx = 0; idx < cls->params.size(); ++idx) {
          if (!overridden[idx]) {
            const auto& p = cls->params[idx];
            ctx.Emit(
                "SVL-DED-015", LintSeverity::kWarning, p.loc.line, p.loc.column,
                static_cast<uint32_t>(p.name.size()),
                sv::Format("class '{}' parameter '{}' is never overridden", cls->name, p.name));
          }
        }
      }
    }
  }

  // SVL-DED-016: unused `typedef`.
  if (ctx.Enabled("SVL-DED-016") && ctx.unit != nullptr) {
    auto check_tds = [&](const std::vector<syntax::ModuleItem>& items) {
      for (const auto& it : items) {
        if (const auto* td = std::get_if<syntax::TypedefDecl>(&it.node);
            td != nullptr && ctx.InPrimaryFile(td->loc)) {
          if (CountWordOccurrences(masked, td->name) <= 1u) {
            ctx.Emit("SVL-DED-016", LintSeverity::kWarning, td->loc.line, td->loc.column,
                     static_cast<uint32_t>(td->name.size()),
                     sv::Format("typedef '{}' is declared but never referenced", td->name));
          }
        }
      }
    };
    check_tds(ctx.unit->unit_items);
    for (const auto& mod : ctx.unit->modules) {
      check_tds(mod.items);
    }
  }

  // SVL-DED-017: unreferenced `` `define `` macro in file.
  if (ctx.Enabled("SVL-DED-017")) {
    const auto raw_lines = SplitLinesWithOffsets(ctx.content);
    for (size_t i = 0; i < raw_lines.size(); ++i) {
      const std::string_view t = Trim4(raw_lines[i].first);
      if (!t.starts_with("`define ")) {
        continue;
      }
      const std::string mname = ReadIdent4(t, 8);
      if (mname.empty() || mname.ends_with("_SVH") || mname.ends_with("_INCLUDED")) {
        continue;
      }
      const std::string use = "`" + mname;
      if (masked.find(use) == std::string_view::npos) {
        ctx.Emit("SVL-DED-017", LintSeverity::kWarning, static_cast<uint32_t>(i + 1), 9,
                 static_cast<uint32_t>(mname.size()),
                 sv::Format("macro '{}' is defined but never referenced", mname));
      }
    }
  }
}

// =============================================================================
// 3. Design (17 rules): SVL-MNT-009..017, 019, 020, 026, SVL-OOP-021, UVM-CMP-001..004
// =============================================================================
void CheckDesignRules(LintContext& ctx, std::string_view masked, std::string_view masked_keep_str) {
  const auto classes = ScanClasses4(masked, ctx);

  // Build inheritance map for SVL-MNT-012 (inheritance depth > 3 user levels).
  std::unordered_map<std::string, std::string> parent_of;
  for (const auto& c : classes) {
    if (!c.base.empty()) {
      parent_of[c.name] = c.base;
    }
  }
  if (ctx.Enabled("SVL-MNT-012")) {
    for (const auto& c : classes) {
      uint32_t depth = 0;
      std::string cur = c.base;
      std::unordered_set<std::string> seen;
      while (!cur.empty() && !cur.starts_with("uvm_") && seen.insert(cur).second) {
        ++depth;
        auto it = parent_of.find(cur);
        cur = (it != parent_of.end()) ? it->second : "";
      }
      if (depth >= 4u) {
        ctx.Emit("SVL-MNT-012", LintSeverity::kWarning, c.start_line, 1,
                 static_cast<uint32_t>(c.name.size()),
                 sv::Format("class '{}' has inheritance depth {} (> 3 user base levels)", c.name,
                            depth));
      }
    }
  }

  // SVL-MNT-011: class coupling (> 8 distinct user class types referenced as fields/args).
  if (ctx.Enabled("SVL-MNT-011")) {
    std::unordered_set<std::string> all_cls;
    for (const auto& c : classes) {
      all_cls.insert(c.name);
    }
    for (const auto& c : classes) {
      if (c.base == "uvm_env" || c.base == "uvm_test") {
        continue;
      }
      const std::string_view body = masked.substr(c.start, c.end - c.start);
      uint32_t deps = 0;
      for (const std::string& other : all_cls) {
        if (other != c.name && FindWord(body, other) != std::string_view::npos) {
          ++deps;
        }
      }
      if (deps >= 9u) {
        ctx.Emit("SVL-MNT-011", LintSeverity::kWarning, c.start_line, 1,
                 static_cast<uint32_t>(c.name.size()),
                 sv::Format("class '{}' couples to {} distinct classes (budget 8)", c.name, deps));
      }
    }
  }

  // SVL-MNT-009 (low cohesion / god class) & SVL-MNT-010 (disconnected field/method clusters).
  if ((ctx.Enabled("SVL-MNT-009") || ctx.Enabled("SVL-MNT-010")) && ctx.unit != nullptr) {
    for (const auto& it : ctx.unit->unit_items) {
      const auto* cls = std::get_if<syntax::ClassDecl>(&it.node);
      if (cls == nullptr || !ctx.InPrimaryFile(cls->loc)) {
        continue;
      }
      std::vector<std::string> fields;
      fields.reserve(cls->fields.size());
      for (const auto& f : cls->fields) {
        fields.push_back(f.name);
      }
      // Find raw class span for method bodies.
      const ClassInfo4* span = nullptr;
      for (const auto& ci : classes) {
        if (ci.name == cls->name) {
          span = &ci;
          break;
        }
      }
      if (span == nullptr || fields.size() < 4u) {
        continue;
      }
      const std::string_view body = masked.substr(span->start, span->end - span->start);
      // Extract non-constructor method bodies.
      std::vector<std::set<std::string>> meth_fields;
      size_t pos = 0;
      while (pos < body.size()) {
        const size_t pf = FindWord(body, "function", pos);
        const size_t pt = FindWord(body, "task", pos);
        const size_t st = std::min(pf, pt);
        if (st == std::string_view::npos) {
          break;
        }
        const bool is_fn = (st == pf);
        const size_t en = FindWord(body, is_fn ? "endfunction" : "endtask", st + (is_fn ? 8 : 4));
        if (en == std::string_view::npos) {
          break;
        }
        const std::string_view mbody = body.substr(st, en - st);
        const size_t semi = mbody.find(';');
        const bool is_new = (semi != std::string_view::npos &&
                             FindWord(mbody.substr(0, semi), "new") != std::string_view::npos);
        if (!is_new) {
          std::set<std::string> used;
          for (const std::string& f : fields) {
            if (FindWord(mbody, f) != std::string_view::npos) {
              used.insert(f);
            }
          }
          if (!used.empty()) {
            meth_fields.push_back(std::move(used));
          }
        }
        pos = en + 7;
      }
      if (meth_fields.size() >= 4u) {
        // Count connected components of methods sharing at least one field.
        std::vector<bool> vis(meth_fields.size(), false);
        uint32_t comps = 0;
        for (size_t i = 0; i < meth_fields.size(); ++i) {
          if (vis[i]) {
            continue;
          }
          ++comps;
          std::queue<size_t> q;
          q.push(i);
          vis[i] = true;
          while (!q.empty()) {
            const size_t u = q.front();
            q.pop();
            for (size_t v = 0; v < meth_fields.size(); ++v) {
              if (vis[v]) {
                continue;
              }
              bool shares = false;
              for (const auto& f : meth_fields[u]) {
                if (meth_fields[v].contains(f)) {
                  shares = true;
                  break;
                }
              }
              if (shares) {
                vis[v] = true;
                q.push(v);
              }
            }
          }
        }
        if (comps >= 2u) {
          if (ctx.Enabled("SVL-MNT-010")) {
            ctx.Emit("SVL-MNT-010", LintSeverity::kWarning, cls->loc.line, cls->loc.column,
                     static_cast<uint32_t>(cls->name.size()),
                     sv::Format("class '{}' splits into {} disconnected field/method clusters",
                                cls->name, comps));
          }
          if (ctx.Enabled("SVL-MNT-009") && (comps >= 3u || meth_fields.size() >= 6u)) {
            ctx.Emit("SVL-MNT-009", LintSeverity::kWarning, cls->loc.line, cls->loc.column,
                     static_cast<uint32_t>(cls->name.size()),
                     sv::Format("god class '{}' mixes unrelated responsibilities ({} clusters)",
                                cls->name, comps));
          }
        }
      }
    }
  }

  // SVL-MNT-013 (redundant super-only override), SVL-MNT-014 (empty override of non-empty base),
  // SVL-MNT-020 (fatal-stub override refusing parent behavior).
  if (ctx.Enabled("SVL-MNT-013") || ctx.Enabled("SVL-MNT-014") || ctx.Enabled("SVL-MNT-020")) {
    // Record base class non-empty virtual methods.
    std::unordered_map<std::string, std::unordered_map<std::string, bool>> base_nonempty;
    for (const auto& c : classes) {
      const std::string_view body = masked.substr(c.start, c.end - c.start);
      size_t pos = 0;
      while (pos < body.size()) {
        const size_t pf = FindWord(body, "function", pos);
        const size_t pt = FindWord(body, "task", pos);
        const size_t st = std::min(pf, pt);
        if (st == std::string_view::npos) {
          break;
        }
        const bool is_fn = (st == pf);
        const size_t semi = body.find(';', st);
        const size_t en = FindWord(body, is_fn ? "endfunction" : "endtask", st + (is_fn ? 8 : 4));
        if (semi == std::string_view::npos || en == std::string_view::npos) {
          break;
        }
        const size_t lp = body.find('(', st);
        if (lp != std::string_view::npos && lp < semi) {
          size_t e = lp;
          while (e > 0 && !IsIdentChar(body[e - 1])) {
            --e;
          }
          size_t b = e;
          while (b > 0 && IsIdentChar(body[b - 1])) {
            --b;
          }
          const std::string mname(body.substr(b, e - b));
          std::string_view mbody = TrimAll4(body.substr(semi + 1, en - semi - 1));
          base_nonempty[c.name][mname] = !mbody.empty();
          if (mname != "new" && !c.base.empty()) {
            // Strip optional outer `begin ... end` wrapper for SVL-MNT-013.
            std::string_view inner = mbody;
            if (inner.starts_with("begin") && (inner.size() == 5 || !IsIdentChar(inner[5])) &&
                inner.ends_with("end")) {
              inner = TrimAll4(inner.substr(5, inner.size() - 8));
            }
            // SVL-MNT-013: body contains ONLY `super.<mname>(...);` with unmodified args.
            if (ctx.Enabled("SVL-MNT-013") &&
                (inner.starts_with("super." + mname + "(") ||
                 inner.starts_with("return super." + mname + "(")) &&
                inner.find(';') == inner.rfind(';') && inner.find('/') == std::string_view::npos &&
                inner.find('*') == std::string_view::npos &&
                inner.find('+') == std::string_view::npos &&
                inner.find('-') == std::string_view::npos) {
              const auto [ln, col] = ctx.LineCol(c.start + st);
              ctx.Emit("SVL-MNT-013", LintSeverity::kInfo, ln, col,
                       static_cast<uint32_t>(mname.size()),
                       sv::Format("method '{}' only delegates to super.{}()", mname, mname));
            }
            // SVL-MNT-014: empty override when base method is non-empty.
            if (ctx.Enabled("SVL-MNT-014") && mbody.empty() && base_nonempty.contains(c.base) &&
                base_nonempty[c.base][mname]) {
              const auto [ln, col] = ctx.LineCol(c.start + st);
              ctx.Emit(
                  "SVL-MNT-014", LintSeverity::kWarning, ln, col,
                  static_cast<uint32_t>(mname.size()),
                  sv::Format("empty override of non-empty base method '{}::{}'", c.base, mname));
            }
            // SVL-MNT-020: fatal-stub override (`uvm_fatal` / `$fatal` as sole behavior).
            if (ctx.Enabled("SVL-MNT-020") &&
                (mbody.find("uvm_fatal") != std::string_view::npos ||
                 mbody.find("$fatal") != std::string_view::npos) &&
                FindWord(mbody, "if") == std::string_view::npos) {
              const auto [ln, col] = ctx.LineCol(c.start + st);
              ctx.Emit("SVL-MNT-020", LintSeverity::kWarning, ln, col,
                       static_cast<uint32_t>(mname.size()),
                       sv::Format("override '{}' unconditionally fatals (Liskov substitution "
                                  "violation)",
                                  mname));
            }
          }
        }
        pos = en + 7;
      }
    }
  }

  // SVL-MNT-015: mutable package-scope variable (non-const, non-param).
  if (ctx.Enabled("SVL-MNT-015") && ctx.unit != nullptr) {
    for (const auto& pkg : ctx.unit->packages) {
      if (!ctx.InPrimaryFile(pkg.loc)) {
        continue;
      }
      for (const auto& it : pkg.items) {
        if (const auto* vd = std::get_if<syntax::VarDecl>(&it.node);
            vd != nullptr && !vd->is_const) {
          ctx.Emit("SVL-MNT-015", LintSeverity::kWarning, vd->loc.line, vd->loc.column,
                   static_cast<uint32_t>(vd->name.size()),
                   sv::Format("mutable package variable '{}::{}' creates hidden global state",
                              pkg.name, vd->name));
        }
      }
    }
  }

  // SVL-MNT-016: same enum type switched on in >= 3 distinct classes.
  if (ctx.Enabled("SVL-MNT-016") && ctx.unit != nullptr) {
    std::unordered_set<std::string> enum_names;
    for (const auto& it : ctx.unit->unit_items) {
      if (const auto* td = std::get_if<syntax::TypedefDecl>(&it.node);
          td != nullptr && td->type.kind == syntax::BaseTypeKind::kEnum &&
          ctx.InPrimaryFile(td->loc)) {
        enum_names.insert(td->name);
      }
    }
    for (const std::string& en : enum_names) {
      uint32_t switch_classes = 0;
      uint32_t first_line = 1;
      for (const auto& c : classes) {
        const std::string_view body = masked.substr(c.start, c.end - c.start);
        if (FindWord(body, en) != std::string_view::npos &&
            FindWord(body, "case") != std::string_view::npos) {
          if (switch_classes == 0) {
            first_line = c.start_line;
          }
          ++switch_classes;
        }
      }
      if (switch_classes >= 3u) {
        ctx.Emit("SVL-MNT-016", LintSeverity::kWarning, first_line, 1,
                 static_cast<uint32_t>(en.size()),
                 sv::Format("enum '{}' is switched on across {} classes; consider polymorphism", en,
                            switch_classes));
      }
    }
  }

  // SVL-MNT-017: query method (`get_*`, `is_*`, `has_*`, excluding `get_next_*`) mutating state.
  if (ctx.Enabled("SVL-MNT-017")) {
    for (const auto& c : classes) {
      const std::string_view body = masked.substr(c.start, c.end - c.start);
      size_t pos = 0;
      while ((pos = FindWord(body, "function", pos)) != std::string_view::npos) {
        const size_t lp = body.find('(', pos);
        const size_t semi = body.find(';', pos);
        const size_t en = FindWord(body, "endfunction", pos + 8);
        if (lp == std::string_view::npos || semi == std::string_view::npos ||
            en == std::string_view::npos) {
          break;
        }
        size_t e = lp;
        while (e > 0 && !IsIdentChar(body[e - 1])) {
          --e;
        }
        size_t b = e;
        while (b > 0 && IsIdentChar(body[b - 1])) {
          --b;
        }
        const std::string mname(body.substr(b, e - b));
        if ((mname.starts_with("get_") || mname.starts_with("is_") || mname.starts_with("has_")) &&
            !mname.starts_with("get_next_")) {
          const std::string_view mbody = body.substr(semi + 1, en - semi - 1);
          if (mbody.find("++") != std::string_view::npos ||
              mbody.find("--") != std::string_view::npos ||
              mbody.find(".pop_") != std::string_view::npos ||
              mbody.find(".push_") != std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(c.start + b);
            ctx.Emit("SVL-MNT-017", LintSeverity::kWarning, ln, col,
                     static_cast<uint32_t>(mname.size()),
                     sv::Format("query method '{}' mutates object state (CQS violation)", mname));
          }
        }
        pos = en + 11;
      }
    }
  }

  // SVL-MNT-019: primitive obsession (`rand bit [N:0]` constrained to small discrete `inside {0, 1,
  // 2}` instead of `enum`).
  if (ctx.Enabled("SVL-MNT-019") && ctx.unit != nullptr) {
    for (const auto& it : ctx.unit->unit_items) {
      const auto* cls = std::get_if<syntax::ClassDecl>(&it.node);
      if (cls == nullptr || !ctx.InPrimaryFile(cls->loc)) {
        continue;
      }
      for (const auto& f : cls->fields) {
        if (f.rand_qual != syntax::AstRandQual::kNone &&
            (f.type.kind == syntax::BaseTypeKind::kBit ||
             f.type.kind == syntax::BaseTypeKind::kLogic) &&
            !f.type.packed_dims.empty()) {
          const std::string pat = f.name + " inside {";
          const size_t hit = masked.find(pat);
          if (hit != std::string_view::npos) {
            const size_t rb = masked.find('}', hit);
            if (rb != std::string_view::npos) {
              const std::string_view set_s = masked.substr(hit + pat.size(), rb - hit - pat.size());
              const size_t c1 = set_s.find(',');
              const size_t c2 =
                  (c1 != std::string_view::npos) ? set_s.find(',', c1 + 1) : std::string_view::npos;
              if (set_s.find('[') == std::string_view::npos && c2 != std::string_view::npos) {
                ctx.Emit("SVL-MNT-019", LintSeverity::kInfo, f.loc.line, f.loc.column,
                         static_cast<uint32_t>(f.name.size()),
                         sv::Format("bit vector '{}' represents discrete states; prefer an enum",
                                    f.name));
              }
            }
          }
        }
      }
    }
  }

  // SVL-MNT-026: data clumps (same >= 3 parameter names repeated across >= 3 methods).
  if (ctx.Enabled("SVL-MNT-026")) {
    std::map<std::set<std::string>, uint32_t> param_sets;
    size_t pos = 0;
    while (pos < masked.size()) {
      const size_t pf = FindWord(masked, "function", pos);
      const size_t pt = FindWord(masked, "task", pos);
      const size_t st = std::min(pf, pt);
      if (st == std::string_view::npos) {
        break;
      }
      const size_t lp = masked.find('(', st);
      const size_t rp =
          (lp != std::string_view::npos) ? masked.find(')', lp) : std::string_view::npos;
      const size_t semi = masked.find(';', st);
      if (lp != std::string_view::npos && rp != std::string_view::npos &&
          semi != std::string_view::npos && rp < semi) {
        const std::string_view plist = masked.substr(lp + 1, rp - lp - 1);
        std::set<std::string> names;
        size_t p = 0;
        while (p < plist.size()) {
          const size_t cm = plist.find(',', p);
          std::string_view seg =
              Trim4(cm == std::string_view::npos ? plist.substr(p) : plist.substr(p, cm - p));
          size_t e = seg.size();
          while (e > 0 && IsIdentChar(seg[e - 1])) {
            --e;
          }
          const std::string nm(seg.substr(e));
          if (!nm.empty()) {
            names.insert(nm);
          }
          if (cm == std::string_view::npos) {
            break;
          }
          p = cm + 1;
        }
        if (names.size() >= 3u) {
          if (++param_sets[names] == 3u) {
            const auto [ln, col] = ctx.LineCol(st);
            ctx.Emit("SVL-MNT-026", LintSeverity::kWarning, ln, col, 4,
                     "data clump: identical group of 3+ parameters repeated across methods; "
                     "extract a struct/transaction");
          }
        }
      }
      pos = st + 4;
    }
  }

  // SVL-OOP-021: dispatching behavior by comparing `get_type_name()` with a string literal.
  if (ctx.Enabled("SVL-OOP-021")) {
    size_t pos = 0;
    while ((pos = masked_keep_str.find("get_type_name()", pos)) != std::string_view::npos) {
      const size_t ls = masked_keep_str.rfind('\n', pos);
      const size_t le = masked_keep_str.find('\n', pos);
      const std::string_view ln =
          masked_keep_str.substr(ls == std::string_view::npos ? 0 : ls + 1,
                                 (le == std::string_view::npos ? masked_keep_str.size() : le) -
                                     (ls == std::string_view::npos ? 0 : ls + 1));
      if (ln.find("==") != std::string_view::npos || ln.find("!=") != std::string_view::npos ||
          FindWord(ln, "case") != std::string_view::npos) {
        const auto [lno, col] = ctx.LineCol(pos);
        ctx.Emit("SVL-OOP-021", LintSeverity::kWarning, lno, col, 15,
                 "string dispatch on get_type_name(); use virtual methods instead");
      }
      pos += 15;
    }
  }

  // UVM-CMP-001: layering violation (sequence referencing scoreboard, or monitor referencing env).
  if (ctx.Enabled("UVM-CMP-001")) {
    std::unordered_set<std::string> scbs;
    std::unordered_set<std::string> envs;
    for (const auto& c : classes) {
      if (c.base == "uvm_scoreboard") {
        scbs.insert(c.name);
      } else if (c.base == "uvm_env") {
        envs.insert(c.name);
      }
    }
    for (const auto& c : classes) {
      const std::string_view body = masked.substr(c.start, c.end - c.start);
      if (c.base == "uvm_sequence") {
        for (const auto& s : scbs) {
          if (FindWord(body, s) != std::string_view::npos) {
            ctx.Emit("UVM-CMP-001", LintSeverity::kError, c.start_line, 1,
                     static_cast<uint32_t>(c.name.size()),
                     sv::Format("sequence '{}' directly references scoreboard '{}'", c.name, s));
          }
        }
      } else if (c.base == "uvm_monitor" || c.base == "uvm_driver") {
        for (const auto& e : envs) {
          if (FindWord(body, e) != std::string_view::npos) {
            ctx.Emit("UVM-CMP-001", LintSeverity::kError, c.start_line, 1,
                     static_cast<uint32_t>(c.name.size()),
                     sv::Format("agent leaf '{}' directly references env '{}'", c.name, e));
          }
        }
      }
    }
  }

  // UVM-CMP-002: deep hierarchical dot-chain (`a.b[0].c.d`) reaching >= 3 levels down from test
  // (excluding connect_phase wiring and `.start(...)`).
  if (ctx.Enabled("UVM-CMP-002")) {
    for (const auto& c : classes) {
      if (c.base != "uvm_test") {
        continue;
      }
      const std::string_view body = masked.substr(c.start, c.end - c.start);
      const auto blines = SplitLinesWithOffsets(body);
      bool in_connect = false;
      for (const auto& [bl, off] : blines) {
        if (FindWord(bl, "connect_phase") != std::string_view::npos) {
          in_connect = true;
        } else if (FindWord(bl, "endfunction") != std::string_view::npos) {
          in_connect = false;
        }
        if (in_connect || bl.find(".start(") != std::string_view::npos ||
            bl.find(".connect(") != std::string_view::npos) {
          continue;
        }
        // Count chained `.ident` tokens, skipping `[index]` subscripts (e.g. `env.agt[0].drv.vif`).
        size_t i = 0;
        while (i < bl.size()) {
          if (IsIdentChar(bl[i])) {
            size_t j = i;
            uint32_t dots = 0;
            while (j < bl.size()) {
              if (IsIdentChar(bl[j])) {
                ++j;
              } else if (bl[j] == '.') {
                ++dots;
                ++j;
              } else if (bl[j] == '[') {
                const size_t rb = bl.find(']', j);
                if (rb == std::string_view::npos) {
                  break;
                }
                j = rb + 1;
              } else {
                break;
              }
            }
            if (dots >= 3u) {
              const auto [ln, col] = ctx.LineCol(c.start + off + i);
              ctx.Emit("UVM-CMP-002", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(j - i),
                       "Law of Demeter violation: test reaches 3+ hierarchy levels into env");
              break;
            }
            i = j;
          } else {
            ++i;
          }
        }
      }
    }
  }

  // UVM-CMP-003: same `.svh` file `` `include ``d into two different packages.
  if (ctx.Enabled("UVM-CMP-003")) {
    const auto raw_lines = SplitLinesWithOffsets(ctx.content);
    std::string cur_pkg;
    std::unordered_map<std::string, std::string> inc_owner;
    for (size_t i = 0; i < raw_lines.size(); ++i) {
      const std::string_view t = Trim4(raw_lines[i].first);
      if (t.starts_with("package ")) {
        cur_pkg = ReadIdent4(t, 8);
      } else if (t.starts_with("endpackage")) {
        cur_pkg.clear();
      } else if (!cur_pkg.empty() && t.starts_with("`include ")) {
        const size_t q1 = t.find('"');
        const size_t q2 =
            (q1 != std::string_view::npos) ? t.find('"', q1 + 1) : std::string_view::npos;
        if (q1 != std::string_view::npos && q2 != std::string_view::npos) {
          const std::string inc(t.substr(q1 + 1, q2 - q1 - 1));
          if (inc != "uvm_mock.svh" && inc != "uvm_macros.svh") {
            if (auto it = inc_owner.find(inc); it != inc_owner.end() && it->second != cur_pkg) {
              ctx.Emit("UVM-CMP-003", LintSeverity::kError, static_cast<uint32_t>(i + 1), 1, 8,
                       sv::Format("file '{}' is included in both '{}' and '{}' (duplicate types)",
                                  inc, it->second, cur_pkg));
            } else {
              inc_owner[inc] = cur_pkg;
            }
          }
        }
      }
    }
  }

  // UVM-CMP-004: `uvm_top.find(...)` / `find_all(...)` inside non-test component (outside
  // `end_of_elaboration_phase`).
  if (ctx.Enabled("UVM-CMP-004")) {
    for (const auto& c : classes) {
      if (c.base == "uvm_test") {
        continue;
      }
      const std::string_view body = masked.substr(c.start, c.end - c.start);
      for (const std::string_view pat : {"uvm_top.find(", "uvm_top.find_all(", "get_root().find"}) {
        if (const size_t hit = body.find(pat); hit != std::string_view::npos) {
          // Allow inside end_of_elaboration_phase.
          const size_t fn_pos = body.rfind("function", hit);
          const bool in_eoe = (fn_pos != std::string_view::npos &&
                               body.substr(fn_pos, hit - fn_pos).find("end_of_elaboration_phase") !=
                                   std::string_view::npos);
          if (!in_eoe) {
            const auto [ln, col] = ctx.LineCol(c.start + hit);
            ctx.Emit("UVM-CMP-004", LintSeverity::kWarning, ln, col,
                     static_cast<uint32_t>(pat.size()),
                     "component looks up peer via uvm_top.find(); wire via TLM/config_db instead");
          }
        }
      }
    }
  }
}

}  // namespace

void RunPerfDesignRules(LintContext& ctx) {
  const std::string masked = MaskComments(ctx.content, /*mask_strings=*/true);
  const std::string masked_keep_str = MaskComments(ctx.content, /*mask_strings=*/false);
  CheckPerformanceRules(ctx, masked, masked_keep_str);
  CheckDeadcodeRules(ctx, masked);
  CheckDesignRules(ctx, masked, masked_keep_str);
}

}  // namespace sv::lint::detail
