// Copyright 2026 svlang contributors
// SPDX-License-Identifier: Apache-2.0
//
// Pure-C++23 lint rules — Coverage & OOP:
//   - coverage (19): SVL-COV-001..017, 020..021
//   - oop (27): SVL-MNT-021, SVL-OOP-001..020, SVL-STY-007, UVM-CMP-028, UVM-RAL-010,
//               UVM-SEQ-002..003, UVM-TLM-008

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <map>
#include <queue>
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

std::string_view Trim6(std::string_view s) noexcept {
  size_t i = 0;
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r')) {
    ++i;
  }
  s = s.substr(i);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
    s.remove_suffix(1);
  }
  return s;
}

std::string_view TrimAll6(std::string_view s) noexcept {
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

std::string ReadIdent6(std::string_view s, size_t pos) {
  while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) {
    ++pos;
  }
  const size_t st = pos;
  while (pos < s.size() && IsIdentChar(s[pos])) {
    ++pos;
  }
  return std::string(s.substr(st, pos - st));
}

size_t FindMatchingBrace6(std::string_view s, size_t lb) noexcept {
  if (lb >= s.size() || s[lb] != '{') {
    return std::string_view::npos;
  }
  int depth = 0;
  for (size_t i = lb; i < s.size(); ++i) {
    if (s[i] == '{') {
      ++depth;
    } else if (s[i] == '}') {
      --depth;
      if (depth == 0) {
        return i;
      }
    }
  }
  return std::string_view::npos;
}

size_t FindMatchingParen6(std::string_view s, size_t lp) noexcept {
  if (lp >= s.size() || s[lp] != '(') {
    return std::string_view::npos;
  }
  int depth = 0;
  for (size_t i = lp; i < s.size(); ++i) {
    if (s[i] == '(') {
      ++depth;
    } else if (s[i] == ')') {
      --depth;
      if (depth == 0) {
        return i;
      }
    }
  }
  return std::string_view::npos;
}

std::string CollapseWs6(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  bool prev_sp = true;
  for (const char c : s) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      if (!prev_sp) {
        out.push_back(' ');
        prev_sp = true;
      }
    } else {
      out.push_back(c);
      prev_sp = false;
    }
  }
  if (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  return out;
}

bool ParseInt6(std::string_view s, int64_t& out) noexcept {
  s = Trim6(s);
  if (s.empty()) {
    return false;
  }
  bool neg = false;
  size_t i = 0;
  if (s[0] == '-') {
    neg = true;
    i = 1;
  }
  if (i >= s.size() || std::isdigit(static_cast<unsigned char>(s[i])) == 0) {
    return false;
  }
  int64_t v = 0;
  while (i < s.size() && (std::isdigit(static_cast<unsigned char>(s[i])) != 0 || s[i] == '_')) {
    if (s[i] != '_') {
      v = (v * 10) + (s[i] - '0');
    }
    ++i;
  }
  if (i != s.size()) {
    return false;
  }
  out = neg ? -v : v;
  return true;
}

// Parse `{ v1, [a:b], ... }` into numeric `(lo, hi)` intervals.
std::vector<std::pair<int64_t, int64_t>> ParseBinIntervals6(std::string_view inside_braces) {
  std::vector<std::pair<int64_t, int64_t>> out;
  size_t p = 0;
  while (p < inside_braces.size()) {
    const size_t cm = inside_braces.find(',', p);
    const std::string_view seg = Trim6(
        cm == std::string_view::npos ? inside_braces.substr(p) : inside_braces.substr(p, cm - p));
    if (seg.starts_with('[') && seg.ends_with(']')) {
      const std::string_view body = seg.substr(1, seg.size() - 2);
      if (const size_t col = body.find(':'); col != std::string_view::npos) {
        int64_t lo = 0;
        int64_t hi = 0;
        if (ParseInt6(body.substr(0, col), lo) && ParseInt6(body.substr(col + 1), hi)) {
          out.emplace_back(lo, hi);
        }
      }
    } else {
      int64_t v = 0;
      if (ParseInt6(seg, v)) {
        out.emplace_back(v, v);
      }
    }
    if (cm == std::string_view::npos) {
      break;
    }
    p = cm + 1;
  }
  return out;
}

struct ClassInfo6 {
  std::string name;
  std::string base;
  bool is_virtual = false;
  size_t start = 0;
  size_t end = 0;
};

std::vector<ClassInfo6> ScanClasses6(std::string_view masked) {
  std::vector<ClassInfo6> out;
  size_t pos = 0;
  while ((pos = FindWord(masked, "class", pos)) != std::string_view::npos) {
    const size_t ls = masked.rfind('\n', pos);
    const std::string_view pre = masked.substr(ls == std::string_view::npos ? 0 : ls + 1,
                                               pos - (ls == std::string_view::npos ? 0 : ls + 1));
    if (FindWord(pre, "typedef") != std::string_view::npos) {
      pos += 5;
      continue;
    }
    const size_t semi = masked.find(';', pos);
    const size_t endc = FindWord(masked, "endclass", pos + 5);
    if (semi == std::string_view::npos || endc == std::string_view::npos) {
      pos += 5;
      continue;
    }
    ClassInfo6 c;
    c.name = ReadIdent6(masked, pos + 5);
    c.is_virtual = (FindWord(pre, "virtual") != std::string_view::npos);
    c.start = pos;
    c.end = endc;
    const std::string_view hdr = masked.substr(pos, semi - pos);
    if (const size_t ex = FindWord(hdr, "extends"); ex != std::string_view::npos) {
      c.base = ReadIdent6(hdr, ex + 7);
    }
    out.push_back(std::move(c));
    pos = endc + 8;
  }
  return out;
}

struct MethodInfo6 {
  bool is_func = false;
  bool is_virtual = false;
  bool is_pure = false;
  bool is_static = false;
  bool is_extern = false;
  bool is_protected_or_local = false;
  std::string name;
  std::string ret_type;
  std::string params_raw;
  std::vector<std::string> param_names;
  std::vector<std::string> param_defaults;
  size_t start = 0;
  size_t body_start = 0;
  size_t body_end = 0;
};

std::vector<MethodInfo6> ScanMethods6(std::string_view body) {
  std::vector<MethodInfo6> out;
  size_t pos = 0;
  while (pos < body.size()) {
    const size_t pf = FindWord(body, "function", pos);
    const size_t pt = FindWord(body, "task", pos);
    const size_t st = std::min(pf, pt);
    if (st == std::string_view::npos) {
      break;
    }
    const bool is_fn = (st == pf);
    const size_t ls = body.rfind('\n', st);
    const std::string_view pre = body.substr(ls == std::string_view::npos ? 0 : ls + 1,
                                             st - (ls == std::string_view::npos ? 0 : ls + 1));
    const size_t semi = body.find(';', st);
    if (semi == std::string_view::npos) {
      break;
    }
    MethodInfo6 m;
    m.is_func = is_fn;
    m.is_virtual = (FindWord(pre, "virtual") != std::string_view::npos);
    m.is_pure = (FindWord(pre, "pure") != std::string_view::npos);
    m.is_static = (FindWord(pre, "static") != std::string_view::npos);
    m.is_extern = (FindWord(pre, "extern") != std::string_view::npos);
    m.is_protected_or_local = (FindWord(pre, "protected") != std::string_view::npos ||
                               FindWord(pre, "local") != std::string_view::npos);
    m.start = st;
    const std::string_view hdr = body.substr(st + (is_fn ? 8 : 4), semi - st - (is_fn ? 8 : 4));
    const size_t lp = hdr.find('(');
    const size_t rp =
        (lp != std::string_view::npos) ? FindMatchingParen6(hdr, lp) : std::string_view::npos;
    if (lp != std::string_view::npos && rp != std::string_view::npos) {
      m.params_raw = std::string(hdr.substr(lp + 1, rp - lp - 1));
      size_t e = lp;
      while (e > 0 && !IsIdentChar(hdr[e - 1])) {
        --e;
      }
      size_t b = e;
      while (b > 0 && IsIdentChar(hdr[b - 1])) {
        --b;
      }
      m.name = std::string(hdr.substr(b, e - b));
      m.ret_type = CollapseWs6(hdr.substr(0, b));
      // Parse parameter names and optional defaults.
      const std::string_view pl = Trim6(m.params_raw);
      if (!pl.empty()) {
        size_t p = 0;
        while (p < pl.size()) {
          const size_t cm = pl.find(',', p);
          std::string_view seg =
              Trim6(cm == std::string_view::npos ? pl.substr(p) : pl.substr(p, cm - p));
          std::string def;
          if (const size_t eq = seg.find('='); eq != std::string_view::npos) {
            def = CollapseWs6(seg.substr(eq + 1));
            seg = Trim6(seg.substr(0, eq));
          }
          size_t pe = seg.size();
          while (pe > 0 && IsIdentChar(seg[pe - 1])) {
            --pe;
          }
          m.param_names.emplace_back(seg.substr(pe));
          m.param_defaults.push_back(std::move(def));
          if (cm == std::string_view::npos) {
            break;
          }
          p = cm + 1;
        }
      }
    } else {
      const std::string_view th = Trim6(hdr);
      size_t e = th.size();
      while (e > 0 && IsIdentChar(th[e - 1])) {
        --e;
      }
      m.name = std::string(th.substr(e));
      m.ret_type = CollapseWs6(th.substr(0, e));
    }
    if (m.is_pure || m.is_extern) {
      m.body_start = semi;
      m.body_end = semi;
      out.push_back(std::move(m));
      pos = semi + 1;
      continue;
    }
    const size_t en = FindWord(body, is_fn ? "endfunction" : "endtask", semi + 1);
    if (en == std::string_view::npos) {
      pos = semi + 1;
      continue;
    }
    m.body_start = semi + 1;
    m.body_end = en;
    out.push_back(std::move(m));
    pos = en + (is_fn ? 11 : 7);
  }
  return out;
}

// =============================================================================
// 1. Coverage (19 rules): SVL-COV-001..017, 020..021
// =============================================================================
void CheckCoverageRules(LintContext& ctx, std::string_view masked) {
  const auto classes = ScanClasses6(masked);

  // Collect declared vector bit widths for signals (`bit [msb:lsb] name;`).
  std::unordered_map<std::string, uint32_t> signal_widths;
  for (const auto& [ln, _] : SplitLinesWithOffsets(masked)) {
    const std::string_view t = Trim6(ln);
    const size_t lb = t.find('[');
    const size_t rb = (lb != std::string_view::npos) ? t.find(']', lb) : std::string_view::npos;
    if (lb != std::string_view::npos && rb != std::string_view::npos && t.ends_with(';')) {
      const std::string_view range = t.substr(lb + 1, rb - lb - 1);
      if (const size_t col = range.find(':'); col != std::string_view::npos) {
        int64_t msb = 0;
        int64_t lsb = 0;
        if (ParseInt6(range.substr(0, col), msb) && ParseInt6(range.substr(col + 1), lsb)) {
          const auto width = static_cast<uint32_t>(std::abs(msb - lsb) + 1);
          const std::string vname = ReadIdent6(t, rb + 1);
          if (!vname.empty()) {
            signal_widths[vname] = width;
          }
        }
      }
    }
  }

  size_t pos = 0;
  while ((pos = FindWord(masked, "covergroup", pos)) != std::string_view::npos) {
    const size_t endg = FindWord(masked, "endgroup", pos + 10);
    const size_t semi = masked.find(';', pos + 10);
    if (endg == std::string_view::npos || semi == std::string_view::npos || semi > endg) {
      pos += 10;
      continue;
    }
    const std::string cg_name = ReadIdent6(masked, pos + 10);
    const std::string_view hdr = masked.substr(pos, semi - pos);
    const std::string_view cg_body = masked.substr(semi + 1, endg - semi - 1);
    const auto [cg_ln, cg_col] = ctx.LineCol(pos);

    // Find enclosing class (if any).
    const ClassInfo6* owner = nullptr;
    for (const auto& c : classes) {
      if (pos >= c.start && endg <= c.end) {
        owner = &c;
        break;
      }
    }

    // SVL-COV-001: unreferenced/uninstantiated covergroup (missing `cg_name = new`).
    if (ctx.Enabled("SVL-COV-001") && !cg_name.empty()) {
      const std::string_view scope =
          (owner != nullptr) ? masked.substr(owner->start, owner->end - owner->start) : masked;
      if (scope.find(cg_name + " = new") == std::string_view::npos &&
          scope.find(cg_name + "=new") == std::string_view::npos) {
        ctx.Emit(
            "SVL-COV-001", LintSeverity::kWarning, cg_ln, cg_col,
            static_cast<uint32_t>(cg_name.size()),
            sv::Format("covergroup '{}' is declared but never instantiated with new()", cg_name));
      }
    }

    // SVL-COV-007: empty covergroup (zero coverpoints and zero crosses).
    if (ctx.Enabled("SVL-COV-007") && FindWord(cg_body, "coverpoint") == std::string_view::npos &&
        FindWord(cg_body, "cross") == std::string_view::npos) {
      ctx.Emit("SVL-COV-007", LintSeverity::kWarning, cg_ln, cg_col, 10,
               sv::Format("covergroup '{}' contains no coverpoints or crosses", cg_name));
    }

    // SVL-COV-015: clocked covergroup `@(posedge/negedge ...)` without `iff` guard.
    if (ctx.Enabled("SVL-COV-015") && hdr.find("@(") != std::string_view::npos &&
        FindWord(hdr, "iff") == std::string_view::npos &&
        FindWord(cg_body, "iff") == std::string_view::npos) {
      ctx.Emit("SVL-COV-015", LintSeverity::kWarning, cg_ln, cg_col, 10,
               sv::Format("clocked covergroup '{}' lacks 'iff' reset/valid guard", cg_name));
    }

    // SVL-COV-020: covergroup inside `uvm_subscriber` omits `option.per_instance = 1`.
    if (ctx.Enabled("SVL-COV-020") && owner != nullptr && owner->base == "uvm_subscriber" &&
        cg_body.find("option.per_instance") == std::string_view::npos) {
      ctx.Emit("SVL-COV-020", LintSeverity::kWarning, cg_ln, cg_col, 10,
               sv::Format("covergroup '{}' in uvm_subscriber should set 'option.per_instance = 1'",
                          cg_name));
    }

    // SVL-COV-021: explicit `option.per_instance = 0`.
    if (ctx.Enabled("SVL-COV-021")) {
      if (const size_t pi = cg_body.find("option.per_instance"); pi != std::string_view::npos) {
        const size_t eq = cg_body.find('=', pi);
        if (eq != std::string_view::npos && Trim6(cg_body.substr(eq + 1)).starts_with('0')) {
          const auto [ln, col] = ctx.LineCol(semi + 1 + pi);
          ctx.Emit("SVL-COV-021", LintSeverity::kWarning, ln, col, 19,
                   "option.per_instance = 0 merges all instances and hides per-instance holes");
        }
      }
    }

    // SVL-COV-002: `type_option.weight = 0`.
    if (ctx.Enabled("SVL-COV-002")) {
      size_t tp = 0;
      while ((tp = cg_body.find("type_option.weight", tp)) != std::string_view::npos) {
        const size_t eq = cg_body.find('=', tp);
        if (eq != std::string_view::npos && Trim6(cg_body.substr(eq + 1)).starts_with('0')) {
          const auto [ln, col] = ctx.LineCol(semi + 1 + tp);
          ctx.Emit("SVL-COV-002", LintSeverity::kWarning, ln, col, 18,
                   "type_option.weight = 0 disables coverage contribution");
        }
        tp += 18;
      }
    }

    // SVL-COV-014: `option.weight = 0` (distinct from `type_option.weight`).
    if (ctx.Enabled("SVL-COV-014")) {
      size_t op = 0;
      while ((op = cg_body.find("option.weight", op)) != std::string_view::npos) {
        if (op == 0 || cg_body[op - 1] != '_') {
          const size_t eq = cg_body.find('=', op);
          if (eq != std::string_view::npos && Trim6(cg_body.substr(eq + 1)).starts_with('0')) {
            const auto [ln, col] = ctx.LineCol(semi + 1 + op);
            ctx.Emit("SVL-COV-014", LintSeverity::kWarning, ln, col, 13,
                     "option.weight = 0 excludes covergroup/coverpoint from score");
          }
        }
        op += 13;
      }
    }

    // SVL-COV-011: `option.at_least = 0` or negative.
    if (ctx.Enabled("SVL-COV-011")) {
      size_t ap = 0;
      while ((ap = cg_body.find("at_least", ap)) != std::string_view::npos) {
        const size_t eq = cg_body.find('=', ap);
        if (eq != std::string_view::npos) {
          const std::string_view rhs = Trim6(cg_body.substr(eq + 1));
          if (rhs.starts_with('0') || rhs.starts_with('-')) {
            const auto [ln, col] = ctx.LineCol(semi + 1 + ap);
            const auto rhs_off = static_cast<size_t>(rhs.data() - cg_body.data());
            const size_t rhs_semi = cg_body.find(';', rhs_off);
            std::optional<LintFix> fix;
            if (rhs_semi != std::string_view::npos && rhs_semi > rhs_off) {
              const std::string_view val = Trim6(cg_body.substr(rhs_off, rhs_semi - rhs_off));
              fix = MakeFix("Set at_least to 1", semi + 1 + rhs_off, val.size(), "1",
                            FixSafety::kDisplayOnly);
            }
            ctx.Emit("SVL-COV-011", LintSeverity::kError, ln, col, 8,
                     "option.at_least must be >= 1", std::move(fix));
          }
        }
        ap += 8;
      }
    }

    const bool has_auto_bin_max = (cg_body.find("auto_bin_max") != std::string_view::npos);

    // Inspect coverpoints inside covergroup.
    size_t cp = 0;
    while ((cp = FindWord(cg_body, "coverpoint", cp)) != std::string_view::npos) {
      const std::string expr_id = ReadIdent6(cg_body, cp + 10);
      const size_t next_semi = cg_body.find(';', cp + 10);
      const size_t next_lb = cg_body.find('{', cp + 10);
      const bool has_block = (next_lb != std::string_view::npos &&
                              (next_semi == std::string_view::npos || next_lb < next_semi));
      if (!has_block) {
        // SVL-COV-012: wide coverpoint (> 8 bits) without explicit bins or auto_bin_max.
        if (ctx.Enabled("SVL-COV-012") && !has_auto_bin_max) {
          if (auto it = signal_widths.find(expr_id); it != signal_widths.end() && it->second > 8u) {
            const auto [ln, col] = ctx.LineCol(semi + 1 + cp);
            ctx.Emit("SVL-COV-012", LintSeverity::kWarning, ln, col, 10,
                     sv::Format("wide {}-bit coverpoint '{}' has no explicit bins or auto_bin_max",
                                it->second, expr_id));
          }
        }
        cp += 10;
        continue;
      }
      const size_t rb = FindMatchingBrace6(cg_body, next_lb);
      if (rb == std::string_view::npos) {
        cp += 10;
        continue;
      }
      const std::string_view cp_body = cg_body.substr(next_lb + 1, rb - next_lb - 1);
      std::vector<std::pair<int64_t, int64_t>> reg_ivs;
      std::vector<std::pair<int64_t, int64_t>> ign_ivs;
      std::vector<std::pair<int64_t, int64_t>> ill_ivs;
      const auto cplines = SplitLinesWithOffsets(cp_body);
      for (const auto& [cl, coff] : cplines) {
        const std::string_view t = Trim6(cl);
        // SVL-COV-005: unbounded transition repetition `[*...$]`
        if (ctx.Enabled("SVL-COV-005") && t.find("[*") != std::string_view::npos &&
            t.find("$]") != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(semi + 1 + next_lb + 1 + coff);
          ctx.Emit("SVL-COV-005", LintSeverity::kWarning, ln, col, 4,
                   "unbounded transition bin repetition '[*..$]'");
        }
        // SVL-COV-009: non-ignoring `bins <name> = default;`
        if (ctx.Enabled("SVL-COV-009") && t.starts_with("bins ") &&
            FindWord(t, "default") != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(semi + 1 + next_lb + 1 + coff);
          ctx.Emit("SVL-COV-009", LintSeverity::kWarning, ln, col, 4,
                   "non-ignoring 'default' bin masks uncategorized values; prefer illegal/ignore");
        }
        const size_t blb = t.find('{');
        const size_t brb =
            (blb != std::string_view::npos) ? t.find('}', blb) : std::string_view::npos;
        if (blb != std::string_view::npos && brb != std::string_view::npos) {
          const auto ivs = ParseBinIntervals6(t.substr(blb + 1, brb - blb - 1));
          // SVL-COV-016: overlapping ranges within the same bin declaration.
          if (ctx.Enabled("SVL-COV-016") && ivs.size() >= 2u) {
            bool ov = false;
            for (size_t i = 0; i < ivs.size() && !ov; ++i) {
              for (size_t j = i + 1; j < ivs.size(); ++j) {
                if (ivs[i].first <= ivs[j].second && ivs[j].first <= ivs[i].second) {
                  ov = true;
                  break;
                }
              }
            }
            if (ov) {
              const auto [ln, col] = ctx.LineCol(semi + 1 + next_lb + 1 + coff);
              ctx.Emit("SVL-COV-016", LintSeverity::kWarning, ln, col, 4,
                       "overlapping value ranges inside coverpoint bin declaration");
            }
          }
          // SVL-COV-017: unreachable bin exceeding signal bit-width domain.
          if (ctx.Enabled("SVL-COV-017")) {
            if (auto it = signal_widths.find(expr_id);
                it != signal_widths.end() && it->second < 63u) {
              const auto max_val = static_cast<int64_t>((1ULL << it->second) - 1ULL);
              for (const auto& [lo, hi] : ivs) {
                if (lo > max_val || hi > max_val) {
                  const auto [ln, col] = ctx.LineCol(semi + 1 + next_lb + 1 + coff);
                  ctx.Emit("SVL-COV-017", LintSeverity::kWarning, ln, col, 4,
                           sv::Format("bin range [{}:{}] exceeds {}-bit domain [0:{}] of '{}'", lo,
                                      hi, it->second, max_val, expr_id));
                  break;
                }
              }
            }
          }
          if (t.starts_with("illegal_bins ")) {
            ill_ivs.insert(ill_ivs.end(), ivs.begin(), ivs.end());
          } else if (t.starts_with("ignore_bins ")) {
            ign_ivs.insert(ign_ivs.end(), ivs.begin(), ivs.end());
          } else if (t.starts_with("bins ")) {
            reg_ivs.insert(reg_ivs.end(), ivs.begin(), ivs.end());
          }
        }
      }
      auto overlaps_any = [](const auto& a, const auto& b) {
        for (const auto& x : a) {
          for (const auto& y : b) {
            if (x.first <= y.second && y.first <= x.second) {
              return true;
            }
          }
        }
        return false;
      };
      // SVL-COV-004: illegal_bins overlaps regular bins.
      if (ctx.Enabled("SVL-COV-004") && overlaps_any(reg_ivs, ill_ivs)) {
        const auto [ln, col] = ctx.LineCol(semi + 1 + cp);
        ctx.Emit("SVL-COV-004", LintSeverity::kError, ln, col, 10,
                 "illegal_bins overlaps values already covered by regular bins");
      }
      // SVL-COV-013: ignore_bins overlaps illegal_bins.
      if (ctx.Enabled("SVL-COV-013") && overlaps_any(ign_ivs, ill_ivs)) {
        const auto [ln, col] = ctx.LineCol(semi + 1 + cp);
        ctx.Emit("SVL-COV-013", LintSeverity::kWarning, ln, col, 10,
                 "ignore_bins overlaps values declared in illegal_bins");
      }
      cp = rb + 1;
    }

    // Inspect crosses inside covergroup.
    size_t cr = 0;
    while ((cr = FindWord(cg_body, "cross", cr)) != std::string_view::npos) {
      const size_t next_semi = cg_body.find(';', cr + 5);
      const size_t next_lb = cg_body.find('{', cr + 5);
      const size_t hdr_end = std::min(next_semi, next_lb);
      if (hdr_end == std::string_view::npos) {
        break;
      }
      const std::string_view targets_raw = Trim6(cg_body.substr(cr + 5, hdr_end - cr - 5));
      std::vector<std::string> targets;
      size_t tp = 0;
      while (tp < targets_raw.size()) {
        const size_t cm = targets_raw.find(',', tp);
        const std::string item = ReadIdent6(
            cm == std::string_view::npos ? targets_raw.substr(tp) : targets_raw.substr(tp, cm - tp),
            0);
        if (!item.empty()) {
          targets.push_back(item);
        }
        if (cm == std::string_view::npos) {
          break;
        }
        tp = cm + 1;
      }
      const auto [ln, col] = ctx.LineCol(semi + 1 + cr);
      // SVL-COV-008: degenerate cross with < 2 coverpoints.
      if (ctx.Enabled("SVL-COV-008") && targets.size() < 2u) {
        ctx.Emit("SVL-COV-008", LintSeverity::kError, ln, col, 5,
                 "cross specifies fewer than 2 coverpoints");
      }
      // SVL-COV-003: cross contains duplicate coverpoint.
      if (ctx.Enabled("SVL-COV-003")) {
        std::unordered_set<std::string> uniq;
        for (const std::string& tg : targets) {
          if (!uniq.insert(tg).second) {
            ctx.Emit("SVL-COV-003", LintSeverity::kWarning, ln, col, 5,
                     sv::Format("cross repeats coverpoint '{}'", tg));
            break;
          }
        }
      }
      const bool has_block = (next_lb != std::string_view::npos &&
                              (next_semi == std::string_view::npos || next_lb < next_semi));
      std::string_view cr_body;
      size_t cr_end = hdr_end + 1;
      if (has_block) {
        const size_t rb = FindMatchingBrace6(cg_body, next_lb);
        if (rb != std::string_view::npos) {
          cr_body = cg_body.substr(next_lb + 1, rb - next_lb - 1);
          cr_end = rb + 1;
        }
      }
      // SVL-COV-006: >= 3-way cross without ignore_bins.
      if (ctx.Enabled("SVL-COV-006") && targets.size() >= 3u &&
          FindWord(cr_body, "ignore_bins") == std::string_view::npos) {
        ctx.Emit(
            "SVL-COV-006", LintSeverity::kWarning, ln, col, 5,
            sv::Format("{}-way cross without ignore_bins risks bin explosion", targets.size()));
      }
      // SVL-COV-010: cross ignores entire coverpoint via `ignore_bins ... = binsof(cp);` with no
      // intersect or regular bins.
      if (ctx.Enabled("SVL-COV-010") &&
          FindWord(cr_body, "ignore_bins") != std::string_view::npos &&
          FindWord(cr_body, "bins") == std::string_view::npos &&
          cr_body.find("binsof(") != std::string_view::npos &&
          FindWord(cr_body, "intersect") == std::string_view::npos &&
          cr_body.find("&&") == std::string_view::npos) {
        ctx.Emit("SVL-COV-010", LintSeverity::kWarning, ln, col, 5,
                 "cross ignore_bins excludes all bins via unrestricted binsof()");
      }
      cr = cr_end;
    }

    pos = endg + 8;
  }
}

// =============================================================================
// 2. OOP (27 rules): SVL-MNT-021, SVL-OOP-001..020, SVL-STY-007,
//                    UVM-CMP-028, UVM-RAL-010, UVM-SEQ-002..003, UVM-TLM-008
// =============================================================================
void CheckOopRules(LintContext& ctx, std::string_view masked, std::string_view masked_keep_str) {
  const auto classes = ScanClasses6(masked);

  // Build maps of class metadata, methods, fields, and constraints.
  std::unordered_map<std::string, ClassInfo6> cls_by_name;
  std::unordered_map<std::string, std::vector<MethodInfo6>> methods_by_cls;
  std::unordered_set<std::string> virtual_classes;
  std::unordered_set<std::string> all_class_names;
  for (const auto& c : classes) {
    cls_by_name[c.name] = c;
    all_class_names.insert(c.name);
    if (c.is_virtual) {
      virtual_classes.insert(c.name);
    }
    methods_by_cls[c.name] = ScanMethods6(masked.substr(c.start, c.end - c.start));
  }

  // Build AST field info per class (name, is_local, is_static, is_const, type_name).
  struct FieldInfo6 {
    std::string name;
    std::string type_name;
    bool is_local = false;
    bool is_static = false;
    bool is_const = false;
    uint32_t line = 1;
    uint32_t col = 1;
  };
  std::unordered_map<std::string, std::vector<FieldInfo6>> fields_by_cls;
  if (ctx.unit != nullptr) {
    for (const auto& it : ctx.unit->unit_items) {
      const auto* ac = std::get_if<syntax::ClassDecl>(&it.node);
      if (ac == nullptr || !ctx.InPrimaryFile(ac->loc)) {
        continue;
      }
      auto& vec = fields_by_cls[ac->name];
      for (const auto& f : ac->fields) {
        FieldInfo6 fi;
        fi.name = f.name;
        fi.type_name = f.type.type_name;
        fi.is_static = f.is_static;
        fi.is_const = f.is_const;
        fi.line = f.loc.line;
        fi.col = f.loc.column;
        vec.push_back(std::move(fi));
      }
    }
  }
  // Enrich `is_local` from source lines inside each class (before first method/constraint).
  for (const auto& c : classes) {
    const std::string_view cbody = masked.substr(c.start, c.end - c.start);
    for (const auto& [cl, _] : SplitLinesWithOffsets(cbody)) {
      const std::string_view t = Trim6(cl);
      if (t.starts_with("local ") && FindWord(t, "function") == std::string_view::npos &&
          FindWord(t, "task") == std::string_view::npos) {
        for (auto& fi : fields_by_cls[c.name]) {
          if (FindWord(t, fi.name) != std::string_view::npos) {
            fi.is_local = true;
          }
        }
      }
    }
  }

  // Collect interface names declared in file for SVL-OOP-007.
  std::unordered_set<std::string> iface_names;
  size_t ipos = 0;
  while ((ipos = FindWord(masked, "interface", ipos)) != std::string_view::npos) {
    const std::string nm = ReadIdent6(masked, ipos + 9);
    if (!nm.empty() && nm != "class") {
      iface_names.insert(nm);
    }
    ipos += 9;
  }

  // SVL-MNT-021: duplicate non-trivial method bodies across classes.
  if (ctx.Enabled("SVL-MNT-021")) {
    std::unordered_map<std::string, std::string> seen_bodies;
    for (const auto& c : classes) {
      const std::string_view cbody = masked.substr(c.start, c.end - c.start);
      for (const auto& m : methods_by_cls[c.name]) {
        if (m.name == "new" || m.is_pure || m.is_extern) {
          continue;
        }
        const std::string norm = CollapseWs6(cbody.substr(m.body_start, m.body_end - m.body_start));
        const auto semis = std::ranges::count(norm, ';');
        if (semis >= 2 && norm.size() >= 40u) {
          if (auto it = seen_bodies.find(norm); it != seen_bodies.end()) {
            const auto [ln, col] = ctx.LineCol(c.start + m.start);
            ctx.Emit(
                "SVL-MNT-021", LintSeverity::kWarning, ln, col,
                static_cast<uint32_t>(m.name.size()),
                sv::Format("method '{}::{}' duplicates body of '{}'", c.name, m.name, it->second));
          } else {
            seen_bodies[norm] = c.name + "::" + m.name;
          }
        }
      }
    }
  }

  // Per-class checks.
  for (const auto& c : classes) {
    const std::string_view cbody = masked.substr(c.start, c.end - c.start);
    const auto& methods = methods_by_cls[c.name];
    const auto& fields = fields_by_cls[c.name];

    // Collect inherited non-local field names.
    std::unordered_set<std::string> base_fields;
    std::unordered_set<std::string> own_fields;
    for (const auto& f : fields) {
      own_fields.insert(f.name);
    }
    {
      std::string cur = c.base;
      std::unordered_set<std::string> vis;
      while (!cur.empty() && vis.insert(cur).second) {
        if (auto it = fields_by_cls.find(cur); it != fields_by_cls.end()) {
          for (const auto& bf : it->second) {
            if (!bf.is_local) {
              base_fields.insert(bf.name);
            }
          }
        }
        auto ci = cls_by_name.find(cur);
        cur = (ci != cls_by_name.end()) ? ci->second.base : "";
      }
    }

    // Collect virtual methods declared in this class.
    std::unordered_set<std::string> virt_methods;
    for (const auto& m : methods) {
      if (m.is_virtual) {
        virt_methods.insert(m.name);
      }
    }

    // Check if class has restricted constructor (`protected/local function new`).
    bool restricted_ctor = false;
    for (const auto& m : methods) {
      if (m.name == "new" && m.is_protected_or_local) {
        restricted_ctor = true;
      }
    }

    // Field-level checks: SVL-OOP-004 (field shadows base), SVL-OOP-007 (non-virtual interface),
    // UVM-CMP-028 (non-const static in uvm_component), UVM-SEQ-003 (p_sequencer).
    for (const auto& f : fields) {
      if (ctx.Enabled("SVL-OOP-004") && base_fields.contains(f.name)) {
        ctx.Emit("SVL-OOP-004", LintSeverity::kWarning, f.line, f.col,
                 static_cast<uint32_t>(f.name.size()),
                 sv::Format("property '{}::{}' shadows inherited base property", c.name, f.name));
      }
      if (ctx.Enabled("UVM-CMP-028") && f.is_static && !f.is_const && !restricted_ctor &&
          (c.base == "uvm_component" || c.base == "uvm_monitor" || c.base == "uvm_driver" ||
           c.base == "uvm_agent" || c.base == "uvm_scoreboard" || c.base == "uvm_env")) {
        ctx.Emit("UVM-CMP-028", LintSeverity::kWarning, f.line, f.col,
                 static_cast<uint32_t>(f.name.size()),
                 sv::Format("non-const static member '{}' in uvm_component breaks multi-instance "
                            "isolation",
                            f.name));
      }
      if (ctx.Enabled("UVM-SEQ-003") && f.name == "p_sequencer" &&
          (c.base == "uvm_sequence" || c.base.find("seq") != std::string::npos)) {
        ctx.Emit("UVM-SEQ-003", LintSeverity::kWarning, f.line, f.col, 11,
                 "p_sequencer couples sequence to specific sequencer class");
      }
    }

    // SVL-OOP-007: non-virtual interface member declaration inside class.
    if (ctx.Enabled("SVL-OOP-007")) {
      for (const auto& [cl, coff] : SplitLinesWithOffsets(cbody)) {
        const std::string_view t = Trim6(cl);
        if (t.starts_with("virtual ") || t.starts_with("class ") || t.starts_with("function ") ||
            t.starts_with("task ")) {
          continue;
        }
        const std::string ty = ReadIdent6(t, 0);
        if (!ty.empty() && (ty.ends_with("_if") || iface_names.contains(ty)) && t.ends_with(';')) {
          const size_t ty_abs = c.start + coff + static_cast<size_t>(t.data() - cl.data());
          const auto [ln, col] = ctx.LineCol(ty_abs);
          ctx.Emit("SVL-OOP-007", LintSeverity::kError, ln, col, static_cast<uint32_t>(ty.size()),
                   sv::Format("interface handle '{}' in class '{}' must be declared 'virtual'", ty,
                              c.name),
                   MakeFix("Insert 'virtual' keyword to declare a virtual interface handle", ty_abs,
                           0, "virtual ", FixSafety::kUnsafe));
        }
      }
    }

    // SVL-OOP-006: shallow copy `= new this;` inside class with object handle fields.
    if (ctx.Enabled("SVL-OOP-006")) {
      if (const size_t nt = cbody.find("new this"); nt != std::string_view::npos) {
        bool has_obj_field = false;
        for (const auto& f : fields) {
          if (!f.type_name.empty() && all_class_names.contains(f.type_name)) {
            has_obj_field = true;
            break;
          }
        }
        if (!has_obj_field) {
          for (const std::string& other_c : all_class_names) {
            if (other_c != c.name && FindWord(cbody, other_c) != std::string_view::npos) {
              has_obj_field = true;
              break;
            }
          }
        }
        if (has_obj_field) {
          const auto [ln, col] = ctx.LineCol(c.start + nt);
          ctx.Emit("SVL-OOP-006", LintSeverity::kWarning, ln, col, 8,
                   "shallow copy 'new this' aliases internal object handle fields");
        }
      }
    }

    // SVL-OOP-018: derived class unconditionally disables inherited constraint via
    // `.constraint_mode(0)`.
    if (ctx.Enabled("SVL-OOP-018") && !c.base.empty() && !c.base.starts_with("uvm_")) {
      if (const size_t cm = cbody.find(".constraint_mode(0)"); cm != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(c.start + cm);
        ctx.Emit("SVL-OOP-018", LintSeverity::kWarning, ln, col, 19,
                 "derived class unconditionally disables inherited constraint (LSP violation)");
      }
    }

    // SVL-OOP-020: `foreach (arr[idx])` shadowing a class field.
    if (ctx.Enabled("SVL-OOP-020")) {
      size_t fp = 0;
      while ((fp = FindWord(cbody, "foreach", fp)) != std::string_view::npos) {
        const size_t lb = cbody.find('[', fp);
        const size_t rb =
            (lb != std::string_view::npos) ? cbody.find(']', lb) : std::string_view::npos;
        if (lb != std::string_view::npos && rb != std::string_view::npos && lb < fp + 40) {
          const std::string idx = std::string(Trim6(cbody.substr(lb + 1, rb - lb - 1)));
          if (own_fields.contains(idx) || base_fields.contains(idx)) {
            const auto [ln, col] = ctx.LineCol(c.start + lb + 1);
            ctx.Emit("SVL-OOP-020", LintSeverity::kWarning, ln, col,
                     static_cast<uint32_t>(idx.size()),
                     sv::Format("foreach loop index '{}' shadows class property", idx));
          }
        }
        fp += 7;
      }
    }

    // Base methods map for override checks (SVL-OOP-001, 013, 014, 016).
    const std::vector<MethodInfo6>* base_methods = nullptr;
    if (!c.base.empty()) {
      if (auto it = methods_by_cls.find(c.base); it != methods_by_cls.end()) {
        base_methods = &it->second;
      }
    }

    // Method-level checks inside class `c`.
    for (const auto& m : methods) {
      const std::string_view mbody = cbody.substr(m.body_start, m.body_end - m.body_start);
      const auto [m_ln, m_col] = ctx.LineCol(c.start + m.start);

      // SVL-OOP-003 (missing super.new) & SVL-OOP-012 (super.new not first statement).
      if (m.name == "new" && !c.base.empty()) {
        const size_t sn = mbody.find("super.new");
        if (ctx.Enabled("SVL-OOP-003") && sn == std::string_view::npos) {
          ctx.Emit("SVL-OOP-003", LintSeverity::kError, m_ln, m_col, 3,
                   sv::Format("derived class '{}' constructor omits super.new()", c.name));
        }
        if (ctx.Enabled("SVL-OOP-012") && sn != std::string_view::npos) {
          const std::string_view before = TrimAll6(mbody.substr(0, sn));
          if (before.find(';') != std::string_view::npos) {
            const auto [sln, scol] = ctx.LineCol(c.start + m.body_start + sn);
            ctx.Emit("SVL-OOP-012", LintSeverity::kError, sln, scol, 9,
                     "procedural statement executed before super.new() in constructor");
          }
        }
      }

      // SVL-OOP-005 (direct virtual call in ctor) & SVL-OOP-015 (transitive virtual call in ctor).
      if (m.name == "new" && (ctx.Enabled("SVL-OOP-005") || ctx.Enabled("SVL-OOP-015"))) {
        for (const std::string& vm : virt_methods) {
          if (vm == "new") {
            continue;
          }
          if (const size_t hit = mbody.find(vm + "("); hit != std::string_view::npos) {
            if (ctx.Enabled("SVL-OOP-005")) {
              const auto [ln, col] = ctx.LineCol(c.start + m.body_start + hit);
              ctx.Emit("SVL-OOP-005", LintSeverity::kWarning, ln, col,
                       static_cast<uint32_t>(vm.size()),
                       sv::Format("constructor directly invokes virtual method '{}()'", vm));
            }
          }
        }
        if (ctx.Enabled("SVL-OOP-015")) {
          // BFS from methods called directly by `new` to see if any non-virtual helper reaches a
          // virtual method.
          std::queue<std::string> q;
          std::unordered_set<std::string> visited;
          for (const auto& helper : methods) {
            if (helper.name != "new" && !helper.is_virtual &&
                mbody.find(helper.name + "(") != std::string_view::npos) {
              q.push(helper.name);
              visited.insert(helper.name);
            }
          }
          bool found_trans = false;
          while (!q.empty() && !found_trans) {
            const std::string cur = q.front();
            q.pop();
            for (const auto& hm : methods) {
              if (hm.name != cur) {
                continue;
              }
              const std::string_view hbody =
                  cbody.substr(hm.body_start, hm.body_end - hm.body_start);
              for (const std::string& vm : virt_methods) {
                if (vm != "new" && hbody.find(vm + "(") != std::string_view::npos) {
                  ctx.Emit("SVL-OOP-015", LintSeverity::kWarning, m_ln, m_col, 3,
                           sv::Format("constructor transitively invokes virtual method '{}()' via "
                                      "'{}()'",
                                      vm, cur));
                  found_trans = true;
                  break;
                }
              }
              if (found_trans) {
                break;
              }
              for (const auto& next : methods) {
                if (next.name != "new" && !next.is_virtual && !visited.contains(next.name) &&
                    hbody.find(next.name + "(") != std::string_view::npos) {
                  visited.insert(next.name);
                  q.push(next.name);
                }
              }
            }
          }
        }
      }

      // SVL-OOP-004: non-static method parameter or local variable shadows own/inherited non-local
      // class property.
      if (ctx.Enabled("SVL-OOP-004") && !m.is_static && m.name != "new") {
        for (const std::string& pn : m.param_names) {
          if (own_fields.contains(pn) || base_fields.contains(pn)) {
            ctx.Emit("SVL-OOP-004", LintSeverity::kWarning, m_ln, m_col,
                     static_cast<uint32_t>(pn.size()),
                     sv::Format("parameter '{}' of '{}::{}' shadows class property", pn, c.name,
                                m.name));
          }
        }
        for (const auto& [ml, moff] : SplitLinesWithOffsets(mbody)) {
          const std::string_view t = Trim6(ml);
          for (const std::string_view ty :
               {"int ", "bit ", "logic ", "byte ", "string ", "real "}) {
            if (t.starts_with(ty)) {
              const std::string vn = ReadIdent6(t, ty.size());
              if (own_fields.contains(vn) || base_fields.contains(vn)) {
                const auto [ln, col] = ctx.LineCol(c.start + m.body_start + moff);
                ctx.Emit("SVL-OOP-004", LintSeverity::kWarning, ln, col,
                         static_cast<uint32_t>(vn.size()),
                         sv::Format("local variable '{}' shadows class property", vn));
              }
            }
          }
        }
      }

      // SVL-OOP-008: empty virtual method body inside `virtual class` without `pure virtual`.
      if (ctx.Enabled("SVL-OOP-008") && c.is_virtual && m.is_virtual && !m.is_pure &&
          !m.is_extern && TrimAll6(mbody).empty()) {
        ctx.Emit("SVL-OOP-008", LintSeverity::kWarning, m_ln, m_col,
                 static_cast<uint32_t>(m.name.size()),
                 sv::Format("empty virtual method '{}' in abstract class '{}' should be 'pure "
                            "virtual'",
                            m.name, c.name));
      }

      // Base-method override checks: SVL-OOP-001, SVL-OOP-013, SVL-OOP-014, SVL-OOP-016.
      if (base_methods != nullptr && m.name != "new") {
        for (const auto& bm : *base_methods) {
          if (bm.name != m.name) {
            continue;
          }
          if (ctx.Enabled("SVL-OOP-001") && !bm.is_virtual) {
            ctx.Emit("SVL-OOP-001", LintSeverity::kWarning, m_ln, m_col,
                     static_cast<uint32_t>(m.name.size()),
                     sv::Format("method '{}::{}' hides non-virtual base method '{}::{}'", c.name,
                                m.name, c.base, bm.name));
          }
          if (ctx.Enabled("SVL-OOP-013") && bm.is_virtual &&
              bm.param_names.size() != m.param_names.size()) {
            ctx.Emit("SVL-OOP-013", LintSeverity::kError, m_ln, m_col,
                     static_cast<uint32_t>(m.name.size()),
                     sv::Format("override '{}::{}' has {} params vs base {} params", c.name, m.name,
                                m.param_names.size(), bm.param_names.size()));
          }
          if (ctx.Enabled("SVL-OOP-014") && bm.is_virtual &&
              bm.param_defaults.size() == m.param_defaults.size()) {
            for (size_t k = 0; k < bm.param_defaults.size(); ++k) {
              if (!bm.param_defaults[k].empty() && !m.param_defaults[k].empty() &&
                  bm.param_defaults[k] != m.param_defaults[k]) {
                ctx.Emit("SVL-OOP-014", LintSeverity::kWarning, m_ln, m_col,
                         static_cast<uint32_t>(m.name.size()),
                         sv::Format("override '{}::{}' changes default arg from '{}' to '{}'",
                                    c.name, m.name, bm.param_defaults[k], m.param_defaults[k]));
                break;
              }
            }
          }
          if (ctx.Enabled("SVL-OOP-016") &&
              (m.name == "do_copy" || m.name == "do_compare" || m.name == "do_pack" ||
               m.name == "do_unpack") &&
              mbody.find("super." + m.name + "(") == std::string_view::npos) {
            ctx.Emit("SVL-OOP-016", LintSeverity::kError, m_ln, m_col,
                     static_cast<uint32_t>(m.name.size()),
                     sv::Format("derived {}() in '{}' omits super.{}()", m.name, c.name, m.name));
          }
          break;
        }
      }

      // SVL-OOP-017: getter `get_*()` returning mutable internal class-handle member.
      if (ctx.Enabled("SVL-OOP-017") && m.is_func && m.name.starts_with("get_") &&
          all_class_names.contains(m.ret_type)) {
        for (const auto& f : fields) {
          if (mbody.find("return " + f.name + ";") != std::string_view::npos) {
            ctx.Emit(
                "SVL-OOP-017", LintSeverity::kWarning, m_ln, m_col,
                static_cast<uint32_t>(m.name.size()),
                sv::Format("getter '{}()' returns mutable internal handle '{}'", m.name, f.name));
            break;
          }
        }
      }

      // SVL-OOP-019: cascading `$cast` type-inspection ladder (>= 3 `$cast` in routine).
      if (ctx.Enabled("SVL-OOP-019")) {
        uint32_t cast_cnt = 0;
        size_t cp = 0;
        while ((cp = mbody.find("$cast(", cp)) != std::string_view::npos) {
          ++cast_cnt;
          cp += 6;
        }
        if (cast_cnt >= 3u) {
          ctx.Emit("SVL-OOP-019", LintSeverity::kWarning, m_ln, m_col,
                   static_cast<uint32_t>(m.name.size()),
                   sv::Format("cascading $cast type ladder ({} casts) in '{}'; prefer virtual "
                              "dispatch",
                              cast_cnt, m.name));
        }
      }

      // SVL-STY-007: long inline method (>= 7 lines) inside class instead of `extern`.
      if (ctx.Enabled("SVL-STY-007") && m.name != "new" && !m.is_extern && !m.is_pure) {
        const auto [end_ln, _] = ctx.LineCol(c.start + m.body_end);
        if (end_ln >= m_ln && (end_ln - m_ln + 1) >= 7u) {
          ctx.Emit("SVL-STY-007", LintSeverity::kInfo, m_ln, m_col,
                   static_cast<uint32_t>(m.name.size()),
                   sv::Format("inline method '{}::{}' spans {} lines; declare 'extern' and define "
                              "out-of-line",
                              c.name, m.name, end_ln - m_ln + 1));
        }
      }

      // UVM-SEQ-002: `pre_body` / `post_body` defined on a `uvm_sequence`.
      if (ctx.Enabled("UVM-SEQ-002") && (m.name == "pre_body" || m.name == "post_body") &&
          c.base == "uvm_sequence") {
        ctx.Emit("UVM-SEQ-002", LintSeverity::kWarning, m_ln, m_col,
                 static_cast<uint32_t>(m.name.size()),
                 sv::Format("uvm_sequence '{}' defines {}(), which is skipped by `uvm_do macros",
                            c.name, m.name));
      }

      // UVM-TLM-008: `write(T t)` mutating broadcast transaction object `t.<field> = ...`.
      if (ctx.Enabled("UVM-TLM-008") && m.name == "write" && m.param_names.size() == 1u) {
        const std::string& arg = m.param_names[0];
        const std::string prefix = arg + ".";
        for (const auto& [ml, moff] : SplitLinesWithOffsets(mbody)) {
          const std::string_view t = Trim6(ml);
          const size_t hit = t.find(prefix);
          const size_t eq = t.find('=');
          if (hit != std::string_view::npos && eq != std::string_view::npos && hit < eq &&
              (eq + 1 >= t.size() || t[eq + 1] != '=')) {
            const auto [ln, col] = ctx.LineCol(c.start + m.body_start + moff + hit);
            ctx.Emit(
                "UVM-TLM-008", LintSeverity::kError, ln, col, static_cast<uint32_t>(prefix.size()),
                sv::Format("subscriber write() mutates broadcast transaction '{}' in-place", arg));
          }
        }
      }
    }
  }

  // File-wide OOP checks: SVL-OOP-002, SVL-OOP-009, SVL-OOP-010, SVL-OOP-011, UVM-RAL-010.
  if (ctx.Enabled("SVL-OOP-002")) {
    size_t pos = 0;
    while ((pos = masked.find("void'($cast(", pos)) != std::string_view::npos) {
      const auto [ln, col] = ctx.LineCol(pos);
      ctx.Emit("SVL-OOP-002", LintSeverity::kError, ln, col, 11,
               "unchecked $cast() wrapped in void'(); check return value");
      pos += 11;
    }
  }

  if (ctx.Enabled("SVL-OOP-009")) {
    for (const std::string& cname : all_class_names) {
      const std::string pat = cname + "'(";
      if (const size_t hit = masked.find(pat); hit != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(hit);
        ctx.Emit("SVL-OOP-009", LintSeverity::kError, ln, col, static_cast<uint32_t>(pat.size()),
                 sv::Format("static cast {}'(...) on class handle is illegal; use $cast()", cname));
      }
    }
  }

  if (ctx.Enabled("SVL-OOP-010")) {
    for (size_t i = 0; i < SplitLinesWithOffsets(masked).size(); ++i) {
      // Handled in loop below to avoid double split.
      (void)i;
      break;
    }
    const auto lines = SplitLinesWithOffsets(masked);
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view t = Trim6(lines[i].first);
      if (FindWord(t, "for") != std::string_view::npos ||
          FindWord(t, "if") != std::string_view::npos ||
          FindWord(t, "parameter") != std::string_view::npos ||
          FindWord(t, "localparam") != std::string_view::npos) {
        continue;
      }
      uint32_t assign_cnt = 0;
      for (size_t k = 1; k + 1 < t.size(); ++k) {
        if (t[k] == '=' && t[k - 1] != '=' && t[k - 1] != '!' && t[k - 1] != '<' &&
            t[k - 1] != '>' && t[k + 1] != '=') {
          ++assign_cnt;
        }
      }
      if (assign_cnt >= 2u) {
        ctx.Emit("SVL-OOP-010", LintSeverity::kWarning, static_cast<uint32_t>(i + 1), 1, 4,
                 "chained handle assignment ('a = b = c') creates subtle aliasing");
      }
    }
  }

  if (ctx.Enabled("SVL-OOP-011") && !virtual_classes.empty()) {
    // Collect variables typed as a virtual class and flag `var = new(`.
    for (const std::string& vc : virtual_classes) {
      size_t p = 0;
      while ((p = FindWord(masked, vc, p)) != std::string_view::npos) {
        const size_t ls = masked.rfind('\n', p);
        const std::string_view pre = masked.substr(ls == std::string_view::npos ? 0 : ls + 1,
                                                   p - (ls == std::string_view::npos ? 0 : ls + 1));
        if (FindWord(pre, "class") == std::string_view::npos &&
            FindWord(pre, "extends") == std::string_view::npos) {
          const std::string vname = ReadIdent6(masked, p + vc.size());
          if (!vname.empty()) {
            const std::string pat = vname + " = new(";
            if (const size_t hit = masked.find(pat); hit != std::string_view::npos) {
              const auto [ln, col] = ctx.LineCol(hit);
              ctx.Emit("SVL-OOP-011", LintSeverity::kError, ln, col,
                       static_cast<uint32_t>(pat.size()),
                       sv::Format("direct instantiation of abstract (virtual) class '{}'", vc));
            }
          }
        }
        p += vc.size();
      }
    }
  }

  if (ctx.Enabled("UVM-RAL-010")) {
    for (const std::string_view prop : {".m_value =", ".m_mirrored =", ".m_desired ="}) {
      if (const size_t hit = masked.find(prop); hit != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(hit);
        ctx.Emit("UVM-RAL-010", LintSeverity::kError, ln, col, static_cast<uint32_t>(prop.size()),
                 "direct assignment to internal RAL mirror property bypasses predict()/set()");
      }
    }
  }
  (void)masked_keep_str;
}

}  // namespace

void RunCoverageOopRules(LintContext& ctx) {
  const std::string masked = MaskComments(ctx.content, /*mask_strings=*/true);
  const std::string masked_keep_str = MaskComments(ctx.content, /*mask_strings=*/false);
  CheckCoverageRules(ctx, masked);
  CheckOopRules(ctx, masked, masked_keep_str);
}

}  // namespace sv::lint::detail
