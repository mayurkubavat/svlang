// Copyright 2026 svlang contributors
// SPDX-License-Identifier: Apache-2.0
//
// Pure-C++23 lint rules — Correctness & Concurrency:
//   - correctness (22): SVL-COR-001..018, 022, 026, SVL-PRF-014..015
//   - concurrency (26): SVL-CON-003..014, 016..020, 022..023, 025..030, SVL-COR-024

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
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

std::string_view Trim5(std::string_view s) noexcept {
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

std::string_view TrimAll5(std::string_view s) noexcept {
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

std::string ReadIdent5(std::string_view s, size_t pos) {
  while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) {
    ++pos;
  }
  const size_t st = pos;
  while (pos < s.size() && IsIdentChar(s[pos])) {
    ++pos;
  }
  return std::string(s.substr(st, pos - st));
}

size_t FindMatchingParen5(std::string_view s, size_t lp) noexcept {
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

std::string CollapseWs5(std::string_view s) {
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

struct RoutineSpan5 {
  bool is_func = false;
  bool is_automatic = false;
  bool is_extern = false;
  std::string ret_type;
  std::string name;
  std::string params_raw;
  size_t header_start = 0;
  size_t body_start = 0;
  size_t body_end = 0;
};

std::vector<RoutineSpan5> ScanRoutines5(std::string_view masked) {
  std::vector<RoutineSpan5> out;
  size_t pos = 0;
  while (pos < masked.size()) {
    const size_t pf = FindWord(masked, "function", pos);
    const size_t pt = FindWord(masked, "task", pos);
    const size_t st = std::min(pf, pt);
    if (st == std::string_view::npos) {
      break;
    }
    const bool is_fn = (st == pf);
    const size_t ls = masked.rfind('\n', st);
    const std::string_view pre = masked.substr(ls == std::string_view::npos ? 0 : ls + 1,
                                               st - (ls == std::string_view::npos ? 0 : ls + 1));
    const size_t semi = masked.find(';', st);
    if (semi == std::string_view::npos) {
      break;
    }
    const bool is_ext = (FindWord(pre, "extern") != std::string_view::npos ||
                         FindWord(pre, "pure") != std::string_view::npos ||
                         FindWord(pre, "import") != std::string_view::npos);
    if (is_ext) {
      pos = semi + 1;
      continue;
    }
    const size_t en = FindWord(masked, is_fn ? "endfunction" : "endtask", semi + 1);
    if (en == std::string_view::npos) {
      pos = semi + 1;
      continue;
    }
    RoutineSpan5 r;
    r.is_func = is_fn;
    r.header_start = st;
    r.body_start = semi + 1;
    r.body_end = en;
    const std::string_view hdr = masked.substr(st + (is_fn ? 8 : 4), semi - st - (is_fn ? 8 : 4));
    r.is_automatic = (FindWord(hdr, "automatic") != std::string_view::npos);
    const size_t lp = hdr.find('(');
    const size_t rp =
        (lp != std::string_view::npos) ? FindMatchingParen5(hdr, lp) : std::string_view::npos;
    if (lp != std::string_view::npos && rp != std::string_view::npos) {
      r.params_raw = std::string(hdr.substr(lp + 1, rp - lp - 1));
      size_t e = lp;
      while (e > 0 && !IsIdentChar(hdr[e - 1])) {
        --e;
      }
      size_t b = e;
      while (b > 0 && IsIdentChar(hdr[b - 1])) {
        --b;
      }
      r.name = std::string(hdr.substr(b, e - b));
      r.ret_type = CollapseWs5(hdr.substr(0, b));
    } else {
      const std::string_view th = Trim5(hdr);
      size_t e = th.size();
      while (e > 0 && IsIdentChar(th[e - 1])) {
        --e;
      }
      r.name = std::string(th.substr(e));
      r.ret_type = CollapseWs5(th.substr(0, e));
    }
    out.push_back(std::move(r));
    pos = en + (is_fn ? 11 : 7);
  }
  return out;
}

struct ClassSpan5 {
  std::string name;
  std::string base;
  size_t start = 0;
  size_t end = 0;
};

std::vector<ClassSpan5> ScanClasses5(std::string_view masked) {
  std::vector<ClassSpan5> out;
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
    ClassSpan5 c;
    c.name = ReadIdent5(masked, pos + 5);
    c.start = pos;
    c.end = endc;
    const std::string_view hdr = masked.substr(pos, semi - pos);
    if (const size_t ex = FindWord(hdr, "extends"); ex != std::string_view::npos) {
      c.base = ReadIdent5(hdr, ex + 7);
    }
    out.push_back(std::move(c));
    pos = endc + 8;
  }
  return out;
}

// Find matching `end` for a `begin` at `beg_pos`.
size_t FindMatchingEnd5(std::string_view s, size_t beg_pos) noexcept {
  int depth = 0;
  size_t pos = beg_pos;
  while (pos < s.size()) {
    const size_t pb = FindWord(s, "begin", pos);
    const size_t pe = FindWord(s, "end", pos);
    const size_t nxt = std::min(pb, pe);
    if (nxt == std::string_view::npos) {
      return std::string_view::npos;
    }
    if (nxt == pb) {
      ++depth;
      pos = pb + 5;
    } else {
      --depth;
      if (depth == 0) {
        return pe;
      }
      pos = pe + 3;
    }
  }
  return std::string_view::npos;
}

// Find matching `join` / `join_any` / `join_none` for a `fork` at `fork_pos`.
struct ForkSpan5 {
  size_t fork_pos = 0;
  size_t join_pos = 0;
  std::string join_kind;
};

bool FindMatchingJoin5(std::string_view s, size_t fork_pos, ForkSpan5& out) {
  int depth = 0;
  size_t pos = fork_pos;
  while (pos < s.size()) {
    const size_t pf = FindWord(s, "fork", pos);
    const size_t pj = FindWord(s, "join", pos);
    const size_t pja = FindWord(s, "join_any", pos);
    const size_t pjn = FindWord(s, "join_none", pos);
    const size_t pjoin = std::min({pj, pja, pjn});
    const size_t nxt = std::min(pf, pjoin);
    if (nxt == std::string_view::npos) {
      return false;
    }
    if (nxt == pf) {
      // Ignore `wait fork` and `disable fork`.
      const size_t ls = s.rfind('\n', pf);
      const std::string_view pre =
          Trim5(s.substr(ls == std::string_view::npos ? 0 : ls + 1,
                         pf - (ls == std::string_view::npos ? 0 : ls + 1)));
      if (!pre.ends_with("wait") && !pre.ends_with("disable")) {
        ++depth;
      }
      pos = pf + 4;
    } else {
      std::string jk = "join";
      size_t jlen = 4;
      if (nxt == pjn) {
        jk = "join_none";
        jlen = 9;
      } else if (nxt == pja) {
        jk = "join_any";
        jlen = 8;
      }
      --depth;
      if (depth == 0) {
        out.fork_pos = fork_pos;
        out.join_pos = nxt;
        out.join_kind = std::move(jk);
        return true;
      }
      pos = nxt + jlen;
    }
  }
  return false;
}

int64_t TimescaleToFs5(std::string_view tok) noexcept {
  tok = Trim5(tok);
  int64_t num = 0;
  size_t i = 0;
  while (i < tok.size() && std::isdigit(static_cast<unsigned char>(tok[i])) != 0) {
    num = (num * 10) + (tok[i] - '0');
    ++i;
  }
  const std::string_view unit = Trim5(tok.substr(i));
  int64_t mult = 0;
  if (unit == "fs") {
    mult = 1;
  } else if (unit == "ps") {
    mult = 1000;
  } else if (unit == "ns") {
    mult = 1000000;
  } else if (unit == "us") {
    mult = 1000000000;
  } else if (unit == "ms") {
    mult = 1000000000000LL;
  } else if (unit == "s") {
    mult = 1000000000000000LL;
  }
  return num * mult;
}

// =============================================================================
// 1. Correctness (22 rules): SVL-COR-001..018, 022, 026, SVL-PRF-014..015
// =============================================================================
void CheckCorrectnessRules(LintContext& ctx, std::string_view masked,
                           std::string_view masked_keep_str) {
  const auto lines = SplitLinesWithOffsets(masked);
  const auto routines = ScanRoutines5(masked);
  const auto classes = ScanClasses5(masked);

  // SVL-COR-001 (tautological member compare) & SVL-COR-004 (simple self comparison).
  if (ctx.Enabled("SVL-COR-001") || ctx.Enabled("SVL-COR-004")) {
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view ln = lines[i].first;
      for (const std::string_view op : {"==", "!=", "===", "!=="}) {
        size_t pos = 0;
        while ((pos = ln.find(op, pos)) != std::string_view::npos) {
          // Ensure we didn't match `==` inside `===`.
          if (op.size() == 2 && ((pos > 0 && (ln[pos - 1] == '=' || ln[pos - 1] == '!')) ||
                                 (pos + 2 < ln.size() && ln[pos + 2] == '='))) {
            pos += op.size();
            continue;
          }
          size_t lb = pos;
          while (lb > 0 && (ln[lb - 1] == ' ' || ln[lb - 1] == '\t')) {
            --lb;
          }
          size_t ls = lb;
          while (ls > 0 && (IsIdentChar(ln[ls - 1]) || ln[ls - 1] == '.')) {
            --ls;
          }
          const std::string_view lhs = ln.substr(ls, lb - ls);
          size_t rs = pos + op.size();
          while (rs < ln.size() && (ln[rs] == ' ' || ln[rs] == '\t')) {
            ++rs;
          }
          size_t re = rs;
          while (re < ln.size() && (IsIdentChar(ln[re]) || ln[re] == '.')) {
            ++re;
          }
          const std::string_view rhs = ln.substr(rs, re - rs);
          if (!lhs.empty() && lhs == rhs && std::isdigit(static_cast<unsigned char>(lhs[0])) == 0) {
            if (lhs.find('.') != std::string_view::npos) {
              if (ctx.Enabled("SVL-COR-001")) {
                ctx.Emit("SVL-COR-001", LintSeverity::kError, static_cast<uint32_t>(i + 1),
                         static_cast<uint32_t>(ls + 1), static_cast<uint32_t>(re - ls),
                         sv::Format("tautological comparison '{}' {} '{}'", lhs, op, rhs));
              }
            } else {
              if (ctx.Enabled("SVL-COR-004")) {
                ctx.Emit("SVL-COR-004", LintSeverity::kWarning, static_cast<uint32_t>(i + 1),
                         static_cast<uint32_t>(ls + 1), static_cast<uint32_t>(re - ls),
                         sv::Format("variable '{}' compared to itself", lhs));
              }
            }
          }
          pos += op.size();
        }
      }
    }
  }

  // SVL-COR-002: non-short-circuit bitwise `&` / `|` combining relational comparisons in condition.
  if (ctx.Enabled("SVL-COR-002")) {
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view t = Trim5(lines[i].first);
      if (t.starts_with("if") || t.starts_with("while") || t.starts_with("else if")) {
        const size_t lp = t.find('(');
        const size_t rp =
            (lp != std::string_view::npos) ? FindMatchingParen5(t, lp) : std::string_view::npos;
        if (lp != std::string_view::npos && rp != std::string_view::npos) {
          const std::string_view cond = t.substr(lp + 1, rp - lp - 1);
          for (size_t k = 1; k + 1 < cond.size(); ++k) {
            if ((cond[k] == '&' && cond[k - 1] != '&' && cond[k + 1] != '&') ||
                (cond[k] == '|' && cond[k - 1] != '|' && cond[k + 1] != '|')) {
              const std::string_view left = cond.substr(0, k);
              const std::string_view right = cond.substr(k + 1);
              auto has_rel = [](std::string_view s) {
                return s.find("==") != std::string_view::npos ||
                       s.find("!=") != std::string_view::npos ||
                       s.find('<') != std::string_view::npos ||
                       s.find('>') != std::string_view::npos;
              };
              if (has_rel(left) && has_rel(right)) {
                const size_t op_abs =
                    lines[i].second + static_cast<size_t>(&cond[k] - lines[i].first.data());
                const std::string repl = (cond[k] == '&') ? "&&" : "||";
                ctx.Emit(
                    "SVL-COR-002", LintSeverity::kError, static_cast<uint32_t>(i + 1),
                    static_cast<uint32_t>(lp + 2 + k), 1,
                    "bitwise operator used where short-circuit logical '&&'/'||' is expected",
                    MakeFix(sv::Format("Replace bitwise '{}' with logical '{}'", cond[k], repl),
                            op_abs, 1, repl, FixSafety::kUnsafe));
                break;
              }
            }
          }
        }
      }
    }
  }

  // SVL-COR-003 (assignment in condition) & SVL-COR-006 (embedded assignment sub-expression).
  if (ctx.Enabled("SVL-COR-003") || ctx.Enabled("SVL-COR-006")) {
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view t = Trim5(lines[i].first);
      if (t.starts_with("for ") || t.starts_with("for(") || t.starts_with("function ") ||
          t.starts_with("task ")) {
        continue;
      }
      // SVL-COR-006: parenthesized `(ident = expr)` embedded inside another expression.
      if (ctx.Enabled("SVL-COR-006")) {
        size_t p = 0;
        while ((p = t.find('(', p)) != std::string_view::npos) {
          const size_t rp = FindMatchingParen5(t, p);
          if (rp != std::string_view::npos) {
            const std::string_view inner = Trim5(t.substr(p + 1, rp - p - 1));
            bool is_single_assign = false;
            for (size_t k = 1; k + 1 < inner.size(); ++k) {
              if (inner[k] == '=' && inner[k - 1] != '=' && inner[k - 1] != '!' &&
                  inner[k - 1] != '<' && inner[k - 1] != '>' && inner[k + 1] != '=') {
                is_single_assign = true;
                break;
              }
            }
            if (is_single_assign) {
              // Must be nested inside a larger expression (preceded by `(` or `=` or followed by
              // an operator).
              const std::string_view after = Trim5(t.substr(rp + 1));
              const bool nested =
                  (p > 0 &&
                   (t[p - 1] == '(' || t.substr(0, p).find('=') != std::string_view::npos)) ||
                  (!after.empty() &&
                   (after[0] == '>' || after[0] == '<' || after[0] == '+' || after[0] == '-' ||
                    after[0] == '*' || after[0] == '=' || after[0] == '!'));
              if (nested) {
                ctx.Emit("SVL-COR-006", LintSeverity::kWarning, static_cast<uint32_t>(i + 1),
                         static_cast<uint32_t>(p + 1), static_cast<uint32_t>(rp - p + 1),
                         "procedural assignment used as a sub-expression");
                break;
              }
            }
          }
          ++p;
        }
      }
      // SVL-COR-003: bare `if (a = b)` directly in condition.
      if (ctx.Enabled("SVL-COR-003") &&
          (t.starts_with("if") || t.starts_with("else if") || t.starts_with("while"))) {
        const size_t lp = t.find('(');
        const size_t rp =
            (lp != std::string_view::npos) ? FindMatchingParen5(t, lp) : std::string_view::npos;
        if (lp != std::string_view::npos && rp != std::string_view::npos) {
          const std::string_view cond = Trim5(t.substr(lp + 1, rp - lp - 1));
          int pdepth = 0;
          for (size_t k = 1; k + 1 < cond.size(); ++k) {
            if (cond[k] == '(') {
              ++pdepth;
            } else if (cond[k] == ')') {
              --pdepth;
            } else if (pdepth == 0 && cond[k] == '=' && cond[k - 1] != '=' && cond[k - 1] != '!' &&
                       cond[k - 1] != '<' && cond[k - 1] != '>' && cond[k + 1] != '=') {
              const size_t eq_abs =
                  lines[i].second + static_cast<size_t>(&cond[k] - lines[i].first.data());
              ctx.Emit("SVL-COR-003", LintSeverity::kError, static_cast<uint32_t>(i + 1),
                       static_cast<uint32_t>(lp + 2 + k), 1,
                       "assignment '=' used inside conditional expression; did you mean '=='?",
                       MakeFix("Replace assignment '=' with equality operator '=='", eq_abs, 1,
                               "==", FixSafety::kUnsafe));
              break;
            }
          }
        }
      }
    }
  }

  // SVL-COR-005: modifying `for` loop index variable inside the loop body.
  if (ctx.Enabled("SVL-COR-005")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "for", pos)) != std::string_view::npos) {
      const size_t lp = masked.find('(', pos + 3);
      const size_t rp =
          (lp != std::string_view::npos) ? FindMatchingParen5(masked, lp) : std::string_view::npos;
      if (lp != std::string_view::npos && rp != std::string_view::npos && lp < pos + 8) {
        const std::string_view hdr = masked.substr(lp + 1, rp - lp - 1);
        const size_t eq = hdr.find('=');
        if (eq != std::string_view::npos) {
          size_t e = eq;
          while (e > 0 && !IsIdentChar(hdr[e - 1])) {
            --e;
          }
          size_t b = e;
          while (b > 0 && IsIdentChar(hdr[b - 1])) {
            --b;
          }
          const std::string lvar(hdr.substr(b, e - b));
          const size_t beg = FindWord(masked, "begin", rp + 1);
          if (!lvar.empty() && beg != std::string_view::npos && beg < rp + 12) {
            const size_t en = FindMatchingEnd5(masked, beg);
            if (en != std::string_view::npos) {
              const std::string_view body = masked.substr(beg + 5, en - beg - 5);
              if (body.find(lvar + "++") != std::string_view::npos ||
                  body.find(lvar + "--") != std::string_view::npos ||
                  body.find("++" + lvar) != std::string_view::npos ||
                  body.find("--" + lvar) != std::string_view::npos ||
                  body.find(lvar + " +=") != std::string_view::npos ||
                  body.find(lvar + " -=") != std::string_view::npos) {
                const auto [ln, col] = ctx.LineCol(beg);
                ctx.Emit(
                    "SVL-COR-005", LintSeverity::kWarning, ln, col,
                    static_cast<uint32_t>(lvar.size()),
                    sv::Format("loop index variable '{}' modified inside for-loop body", lvar));
              }
            }
          }
        }
      }
      pos += 3;
    }
  }

  // SVL-COR-007: off-by-one queue index `q[q.size()]`.
  if (ctx.Enabled("SVL-COR-007")) {
    size_t pos = 0;
    while ((pos = masked.find(".size()]", pos)) != std::string_view::npos) {
      size_t lb = pos;
      while (lb > 0 && IsIdentChar(masked[lb - 1])) {
        --lb;
      }
      const std::string_view q2 = masked.substr(lb, pos - lb);
      if (lb > 0 && masked[lb - 1] == '[') {
        size_t q1e = lb - 1;
        size_t q1b = q1e;
        while (q1b > 0 && IsIdentChar(masked[q1b - 1])) {
          --q1b;
        }
        const std::string_view q1 = masked.substr(q1b, q1e - q1b);
        if (!q1.empty() && q1 == q2) {
          const auto [ln, col] = ctx.LineCol(q1b);
          ctx.Emit("SVL-COR-007", LintSeverity::kError, ln, col,
                   static_cast<uint32_t>(pos + 8 - q1b),
                   sv::Format("off-by-one queue index '{0}[{0}.size()]' is out of bounds", q1));
        }
      }
      pos += 8;
    }
  }

  // SVL-COR-008: identical non-trivial branches in `case` or `if/else`.
  if (ctx.Enabled("SVL-COR-008")) {
    // (a) Check `case ... endcase` arms with non-trivial `begin ... end` bodies.
    size_t pos = 0;
    while ((pos = FindWord(masked_keep_str, "case", pos)) != std::string_view::npos) {
      const size_t ec = FindWord(masked_keep_str, "endcase", pos + 4);
      if (ec == std::string_view::npos) {
        break;
      }
      const std::string_view cbody = masked_keep_str.substr(pos, ec - pos);
      std::unordered_set<std::string> seen_arms;
      size_t bp = 0;
      while ((bp = FindWord(cbody, "begin", bp)) != std::string_view::npos) {
        const size_t ep = FindMatchingEnd5(cbody, bp);
        if (ep == std::string_view::npos) {
          break;
        }
        const std::string norm = CollapseWs5(cbody.substr(bp + 5, ep - bp - 5));
        if (norm.size() >= 12 && !seen_arms.insert(norm).second) {
          const auto [ln, col] = ctx.LineCol(pos + bp);
          ctx.Emit("SVL-COR-008", LintSeverity::kWarning, ln, col, 5,
                   "duplicate branch body in case statement (likely copy-paste bug)");
        }
        bp = ep + 3;
      }
      pos = ec + 7;
    }
    // (b) Check `if (...) begin ... end else begin ... end` with >= 2 statements.
    pos = 0;
    while ((pos = FindWord(masked_keep_str, "else", pos)) != std::string_view::npos) {
      const std::string_view after = TrimAll5(masked_keep_str.substr(pos + 4));
      if (after.starts_with("begin") && (after.size() == 5 || !IsIdentChar(after[5]))) {
        const size_t eb = FindWord(masked_keep_str, "begin", pos + 4);
        const size_t ee = (eb != std::string_view::npos) ? FindMatchingEnd5(masked_keep_str, eb)
                                                         : std::string_view::npos;
        // Find immediately preceding `end` before `else`.
        size_t pe = pos;
        while (pe > 0 && (masked_keep_str[pe - 1] == ' ' || masked_keep_str[pe - 1] == '\t' ||
                          masked_keep_str[pe - 1] == '\n' || masked_keep_str[pe - 1] == '\r')) {
          --pe;
        }
        if (ee != std::string_view::npos && pe >= 3 && masked_keep_str.substr(pe - 3, 3) == "end") {
          // Walk backwards to matching `begin`.
          size_t tb = masked_keep_str.rfind("begin", pe - 3);
          if (tb != std::string_view::npos) {
            const std::string then_b = CollapseWs5(masked_keep_str.substr(tb + 5, pe - 3 - tb - 5));
            const std::string else_b = CollapseWs5(masked_keep_str.substr(eb + 5, ee - eb - 5));
            const auto semis = std::ranges::count(then_b, ';');
            if (semis >= 2 && then_b == else_b) {
              const auto [ln, col] = ctx.LineCol(pos);
              ctx.Emit("SVL-COR-008", LintSeverity::kWarning, ln, col, 4,
                       "identical 'if' and 'else' branches (likely copy-paste bug)");
            }
          }
        }
      }
      pos += 4;
    }
  }

  // SVL-COR-009: duplicate condition in `if / else if` chain (skip random calls).
  if (ctx.Enabled("SVL-COR-009")) {
    std::unordered_set<std::string> chain_conds;
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view t = Trim5(lines[i].first);
      if (t.starts_with("else if")) {
        const size_t lp = t.find('(');
        const size_t rp =
            (lp != std::string_view::npos) ? FindMatchingParen5(t, lp) : std::string_view::npos;
        if (lp != std::string_view::npos && rp != std::string_view::npos) {
          const std::string cond = CollapseWs5(t.substr(lp + 1, rp - lp - 1));
          if (cond.find("$urandom") == std::string::npos &&
              cond.find("$random") == std::string::npos && !chain_conds.insert(cond).second) {
            ctx.Emit("SVL-COR-009", LintSeverity::kError, static_cast<uint32_t>(i + 1),
                     static_cast<uint32_t>(lp + 2), static_cast<uint32_t>(rp - lp - 1),
                     sv::Format("duplicate condition '{}' in else-if chain is unreachable", cond));
          }
        }
      } else if (t.starts_with("if") && (t.size() == 2 || !IsIdentChar(t[2]))) {
        chain_conds.clear();
        const size_t lp = t.find('(');
        const size_t rp =
            (lp != std::string_view::npos) ? FindMatchingParen5(t, lp) : std::string_view::npos;
        if (lp != std::string_view::npos && rp != std::string_view::npos) {
          const std::string cond = CollapseWs5(t.substr(lp + 1, rp - lp - 1));
          if (cond.find("$urandom") == std::string::npos &&
              cond.find("$random") == std::string::npos) {
            chain_conds.insert(cond);
          }
        }
      } else if (!t.empty()) {
        chain_conds.clear();
      }
    }
  }

  // SVL-COR-010: unqualified self-assignment `x = x;` (skip `this.x = x;`).
  if (ctx.Enabled("SVL-COR-010")) {
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view t = Trim5(lines[i].first);
      const size_t eq = t.find('=');
      if (eq == std::string_view::npos || (eq + 1 < t.size() && t[eq + 1] == '=') ||
          (eq > 0 && (t[eq - 1] == '!' || t[eq - 1] == '<' || t[eq - 1] == '>'))) {
        continue;
      }
      const std::string_view lhs = Trim5(t.substr(0, eq));
      std::string_view rhs = Trim5(t.substr(eq + 1));
      if (rhs.ends_with(';')) {
        rhs.remove_suffix(1);
        rhs = Trim5(rhs);
      }
      if (!lhs.empty() && lhs == rhs && lhs.find('.') == std::string_view::npos &&
          lhs.find(' ') == std::string_view::npos && std::ranges::all_of(lhs, IsIdentChar)) {
        ctx.Emit(
            "SVL-COR-010", LintSeverity::kError, static_cast<uint32_t>(i + 1), 1,
            static_cast<uint32_t>(lhs.size()),
            sv::Format("self-assignment '{0} = {0}' has no effect; did you mean 'this.{0} = {0}'?",
                       lhs));
      }
    }
  }

  // SVL-COR-011: mismatched field pairing inside `do_copy` / `do_compare`.
  if (ctx.Enabled("SVL-COR-011") && ctx.unit != nullptr) {
    for (const auto& it : ctx.unit->unit_items) {
      const auto* cls = std::get_if<syntax::ClassDecl>(&it.node);
      if (cls == nullptr || !ctx.InPrimaryFile(cls->loc)) {
        continue;
      }
      std::unordered_set<std::string> field_set;
      for (const auto& f : cls->fields) {
        field_set.insert(f.name);
      }
      if (field_set.size() < 2u) {
        continue;
      }
      for (const auto& r : routines) {
        if (r.name != "do_copy" && r.name != "do_compare") {
          continue;
        }
        const std::string_view rbody = masked.substr(r.body_start, r.body_end - r.body_start);
        const auto rlines = SplitLinesWithOffsets(rbody);
        for (const auto& [rl, off] : rlines) {
          // Check `fieldA = obj.fieldB` and `fieldA == obj.fieldB`.
          size_t dp = 0;
          while ((dp = rl.find('.', dp)) != std::string_view::npos) {
            const std::string rhs_f = ReadIdent5(rl, dp + 1);
            if (field_set.contains(rhs_f)) {
              // Walk left across `obj` and `=` / `==` to find LHS field.
              size_t ob = dp;
              while (ob > 0 && IsIdentChar(rl[ob - 1])) {
                --ob;
              }
              const std::string_view before_obj = Trim5(rl.substr(0, ob));
              if (before_obj.ends_with("==") || before_obj.ends_with('=')) {
                const size_t oplen = before_obj.ends_with("==") ? 2u : 1u;
                std::string_view lhs_part = Trim5(before_obj.substr(0, before_obj.size() - oplen));
                size_t le = lhs_part.size();
                size_t lb = le;
                while (lb > 0 && IsIdentChar(lhs_part[lb - 1])) {
                  --lb;
                }
                const std::string lhs_f(lhs_part.substr(lb, le - lb));
                if (field_set.contains(lhs_f) && lhs_f != rhs_f) {
                  const auto [ln, col] = ctx.LineCol(r.body_start + off + dp);
                  ctx.Emit("SVL-COR-011", LintSeverity::kError, ln, col,
                           static_cast<uint32_t>(rhs_f.size() + 1),
                           sv::Format("mismatched field in {}: '{}' paired with '.{}'", r.name,
                                      lhs_f, rhs_f));
                }
              }
            }
            ++dp;
          }
        }
      }
    }
  }

  // SVL-COR-012 (integer division assigned/returned to real) & SVL-COR-013 (exact real == / !=).
  if (ctx.Enabled("SVL-COR-012") || ctx.Enabled("SVL-COR-013")) {
    std::unordered_set<std::string> real_vars;
    for (const auto& [ln, _] : lines) {
      const std::string_view t = Trim5(ln);
      if (t.starts_with("real ") || t.starts_with("shortreal ")) {
        const size_t sp = t.find(' ');
        const std::string v = ReadIdent5(t, sp + 1);
        if (!v.empty()) {
          real_vars.insert(v);
        }
      }
    }
    // Also collect `real` formal parameters from routine headers.
    for (const auto& r : routines) {
      size_t p = 0;
      while ((p = FindWord(r.params_raw, "real", p)) != std::string_view::npos) {
        const std::string v = ReadIdent5(r.params_raw, p + 4);
        if (!v.empty()) {
          real_vars.insert(v);
        }
        p += 4;
      }
      const std::string_view rbody = masked.substr(r.body_start, r.body_end - r.body_start);
      const auto rlines = SplitLinesWithOffsets(rbody);
      const bool ret_real = (r.ret_type == "real" || r.ret_type == "shortreal");
      for (const auto& [rl, off] : rlines) {
        const std::string_view t = Trim5(rl);
        // SVL-COR-012: `<real_var> = a / b;` or `return a / b;` in real function.
        if (ctx.Enabled("SVL-COR-012")) {
          const size_t sl = t.find(" / ");
          if (sl != std::string_view::npos && t.find("real'") == std::string_view::npos &&
              t.find('.') == std::string_view::npos) {
            bool to_real = (ret_real && t.starts_with("return "));
            if (!to_real) {
              const size_t eq = t.find('=');
              if (eq != std::string_view::npos && eq < sl) {
                const std::string lhs(Trim5(t.substr(0, eq)));
                to_real = real_vars.contains(lhs);
              }
            }
            if (to_real) {
              const auto [ln, col] = ctx.LineCol(r.body_start + off + sl + 1);
              ctx.Emit("SVL-COR-012", LintSeverity::kWarning, ln, col, 1,
                       "integer division truncates before conversion to 'real'; cast an operand "
                       "with real'()");
            }
          }
        }
        // SVL-COR-013: exact `==` or `!=` on real variables (allow comparison with 0.0 / 0).
        if (ctx.Enabled("SVL-COR-013")) {
          for (const std::string_view op : {"==", "!="}) {
            if (const size_t op_pos = t.find(op); op_pos != std::string_view::npos) {
              size_t le = op_pos;
              while (le > 0 && !IsIdentChar(t[le - 1])) {
                --le;
              }
              size_t lb = le;
              while (lb > 0 && IsIdentChar(t[lb - 1])) {
                --lb;
              }
              const std::string lhs(t.substr(lb, le - lb));
              const std::string_view rhs_raw = Trim5(t.substr(op_pos + 2));
              const std::string rhs = ReadIdent5(rhs_raw, 0);
              const bool rhs_zero = (rhs_raw.starts_with("0.0") || rhs_raw.starts_with("0;") ||
                                     rhs_raw.starts_with("0)"));
              if (!rhs_zero && (real_vars.contains(lhs) || real_vars.contains(rhs))) {
                const auto [ln, col] = ctx.LineCol(r.body_start + off + op_pos);
                ctx.Emit("SVL-COR-013", LintSeverity::kWarning, ln, col, 2,
                         "exact equality comparison on floating-point 'real' value; use tolerance");
              }
            }
          }
        }
      }
    }
  }

  // SVL-COR-014: swapped positional arguments at call site matching callee formal names.
  if (ctx.Enabled("SVL-COR-014")) {
    std::unordered_map<std::string, std::vector<std::string>> sigs;
    for (const auto& r : routines) {
      if (r.name.empty() || r.params_raw.empty()) {
        continue;
      }
      std::vector<std::string> formals;
      const std::string_view pr = r.params_raw;
      size_t p = 0;
      while (p < pr.size()) {
        const size_t cm = pr.find(',', p);
        std::string_view seg =
            Trim5(cm == std::string_view::npos ? pr.substr(p) : pr.substr(p, cm - p));
        if (const size_t eq = seg.find('='); eq != std::string_view::npos) {
          seg = Trim5(seg.substr(0, eq));
        }
        size_t e = seg.size();
        while (e > 0 && IsIdentChar(seg[e - 1])) {
          --e;
        }
        formals.emplace_back(seg.substr(e));
        if (cm == std::string_view::npos) {
          break;
        }
        p = cm + 1;
      }
      if (formals.size() >= 2u) {
        sigs[r.name] = std::move(formals);
      }
    }
    for (const auto& [mname, formals] : sigs) {
      const std::string call_pat = "." + mname + "(";
      size_t pos = 0;
      while ((pos = masked.find(call_pat, pos)) != std::string_view::npos) {
        const size_t lp = pos + call_pat.size() - 1;
        const size_t rp = FindMatchingParen5(masked, lp);
        if (rp != std::string_view::npos) {
          const std::string_view alist = masked.substr(lp + 1, rp - lp - 1);
          if (alist.find('.') == std::string_view::npos) {  // Skip named args `.a(x)`.
            std::vector<std::string> actuals;
            size_t p = 0;
            while (p < alist.size()) {
              const size_t cm = alist.find(',', p);
              actuals.emplace_back(
                  Trim5(cm == std::string_view::npos ? alist.substr(p) : alist.substr(p, cm - p)));
              if (cm == std::string_view::npos) {
                break;
              }
              p = cm + 1;
            }
            if (actuals.size() == formals.size()) {
              bool swapped = false;
              for (size_t i = 0; i < actuals.size() && !swapped; ++i) {
                for (size_t j = i + 1; j < actuals.size(); ++j) {
                  if (actuals[i] == formals[j] && actuals[j] == formals[i] &&
                      formals[i] != formals[j]) {
                    swapped = true;
                    break;
                  }
                }
              }
              if (swapped) {
                const auto [ln, col] = ctx.LineCol(pos + 1);
                ctx.Emit("SVL-COR-014", LintSeverity::kWarning, ln, col,
                         static_cast<uint32_t>(mname.size()),
                         sv::Format("call to '{}()' passes arguments in swapped order relative to "
                                    "formal parameter names",
                                    mname));
              }
            }
          }
        }
        pos += call_pat.size();
      }
    }
  }

  // SVL-COR-015: non-void function missing return on some control-flow path.
  if (ctx.Enabled("SVL-COR-015")) {
    for (const auto& r : routines) {
      if (!r.is_func || r.name == "new" || r.ret_type.empty() ||
          FindWord(r.ret_type, "void") != std::string_view::npos) {
        continue;
      }
      const std::string_view body =
          TrimAll5(masked.substr(r.body_start, r.body_end - r.body_start));
      if (body.empty() || FindWord(body, "return") == std::string_view::npos) {
        continue;
      }
      // Check if function ends with `if (...) begin ... return ... end` without `else` and no
      // trailing `return`.
      const bool has_else = (FindWord(body, "else") != std::string_view::npos);
      const size_t last_ret = body.rfind("return");
      const size_t last_end = body.rfind("end");
      const bool ends_with_ret = (last_ret != std::string_view::npos &&
                                  (last_end == std::string_view::npos || last_ret > last_end));
      if (!ends_with_ret && !has_else && FindWord(body, "if") != std::string_view::npos &&
          body.find(r.name + " =") == std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(r.header_start);
        ctx.Emit("SVL-COR-015", LintSeverity::kError, ln, col, static_cast<uint32_t>(r.name.size()),
                 sv::Format("non-void function '{}' may fall off end without returning a value",
                            r.name));
      }
    }
  }

  // SVL-COR-016: uninitialized automatic local scalar variable read before first write.
  if (ctx.Enabled("SVL-COR-016")) {
    for (const auto& r : routines) {
      const std::string_view body = masked.substr(r.body_start, r.body_end - r.body_start);
      const auto rlines = SplitLinesWithOffsets(body);
      for (size_t i = 0; i < rlines.size(); ++i) {
        const std::string_view t = Trim5(rlines[i].first);
        if (t.find('=') != std::string_view::npos || t.find('[') != std::string_view::npos ||
            !t.ends_with(';')) {
          continue;
        }
        for (const std::string_view ty : {"int ", "bit ", "logic ", "byte ", "real "}) {
          if (t.starts_with(ty)) {
            std::string v = ReadIdent5(t, ty.size());
            if (v == "unsigned" || v == "signed") {
              v = ReadIdent5(t, ty.size() + v.size() + 1);
            }
            if (v.empty()) {
              continue;
            }
            // Inspect first subsequent line mentioning `v`.
            for (size_t j = i + 1; j < rlines.size(); ++j) {
              const std::string_view nt = Trim5(rlines[j].first);
              if (FindWord(nt, v) == std::string_view::npos) {
                continue;
              }
              const size_t eq = nt.find('=');
              bool read_before_write = false;
              const auto is_out_arg_init = [&]() -> bool {
                // Recognize `v.randomize(...)`, `std::randomize(v)`, `$cast(v, ...)`,
                // `$value$plusargs(..., v)`, and bare identifier call arguments that may bind
                // `output`/`inout`/`ref` formals (matching Rust `cfg_dataflow.rs`).
                const size_t vpos = FindWord(nt, v);
                if (vpos == std::string_view::npos) {
                  return false;
                }
                const std::string_view after = Trim5(nt.substr(vpos + v.size()));
                if (after.starts_with(".randomize")) {
                  return true;
                }
                // Walk back past whitespace/commas to see if `v` sits directly as a bare call arg.
                size_t p = vpos;
                while (p > 0 && (nt[p - 1] == ' ' || nt[p - 1] == '\t')) {
                  --p;
                }
                const bool preceded_by_arg_sep = (p > 0 && (nt[p - 1] == '(' || nt[p - 1] == ','));
                const bool followed_by_arg_end =
                    (!after.empty() && (after[0] == ')' || after[0] == ','));
                if (preceded_by_arg_sep && followed_by_arg_end) {
                  // Ensure the enclosing '(' belongs to a call (`ident(...)` /
                  // `std::randomize(...)` / `$cast(...)`).
                  int depth = 0;
                  size_t open = p;
                  while (open > 0) {
                    --open;
                    if (nt[open] == ')') {
                      ++depth;
                    } else if (nt[open] == '(') {
                      if (depth == 0) {
                        break;
                      }
                      --depth;
                    }
                  }
                  if (open > 0 && nt[open] == '(') {
                    size_t cend = open;
                    while (cend > 0 && (nt[cend - 1] == ' ' || nt[cend - 1] == '\t')) {
                      --cend;
                    }
                    if (cend > 0 && (std::isalnum(static_cast<unsigned char>(nt[cend - 1])) != 0 ||
                                     nt[cend - 1] == '_')) {
                      return true;
                    }
                  }
                }
                return false;
              };
              if (is_out_arg_init()) {
                read_before_write = false;
              } else if (eq != std::string_view::npos &&
                         (eq + 1 >= nt.size() || nt[eq + 1] != '=')) {
                const std::string_view rhs = nt.substr(eq + 1);
                if (FindWord(rhs, v) != std::string_view::npos ||
                    (eq > 0 && (nt[eq - 1] == '+' || nt[eq - 1] == '-' || nt[eq - 1] == '*'))) {
                  read_before_write = true;
                }
              } else {
                read_before_write = true;
              }
              if (read_before_write) {
                const auto [ln, col] = ctx.LineCol(r.body_start + rlines[j].second);
                ctx.Emit("SVL-COR-016", LintSeverity::kWarning, ln, col,
                         static_cast<uint32_t>(v.size()),
                         sv::Format("local variable '{}' read before initialization", v));
              }
              break;
            }
          }
        }
      }
    }
  }

  // SVL-COR-017: `output` formal parameter never written inside routine body.
  if (ctx.Enabled("SVL-COR-017")) {
    for (const auto& r : routines) {
      if (FindWord(r.params_raw, "output") == std::string_view::npos) {
        continue;
      }
      const std::string_view body = masked.substr(r.body_start, r.body_end - r.body_start);
      const std::string_view pr = r.params_raw;
      size_t p = 0;
      bool cur_out = false;
      while (p < pr.size()) {
        const size_t cm = pr.find(',', p);
        const std::string_view seg =
            Trim5(cm == std::string_view::npos ? pr.substr(p) : pr.substr(p, cm - p));
        if (FindWord(seg, "output") != std::string_view::npos) {
          cur_out = true;
        } else if (FindWord(seg, "input") != std::string_view::npos ||
                   FindWord(seg, "inout") != std::string_view::npos ||
                   FindWord(seg, "ref") != std::string_view::npos) {
          cur_out = false;
        }
        if (cur_out) {
          size_t e = seg.size();
          while (e > 0 && IsIdentChar(seg[e - 1])) {
            --e;
          }
          const std::string pname(seg.substr(e));
          if (!pname.empty() && FindWord(body, pname) == std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(r.header_start);
            ctx.Emit("SVL-COR-017", LintSeverity::kError, ln, col,
                     static_cast<uint32_t>(pname.size()),
                     sv::Format("output argument '{}' of '{}' is never assigned", pname, r.name));
          }
        }
        if (cm == std::string_view::npos) {
          break;
        }
        p = cm + 1;
      }
    }
  }

  // SVL-COR-018: intra-assignment delay on blocking assignment (`= #`).
  if (ctx.Enabled("SVL-COR-018")) {
    size_t pos = 0;
    while ((pos = masked.find("= #", pos)) != std::string_view::npos) {
      if (pos == 0 ||
          (masked[pos - 1] != '<' && masked[pos - 1] != '=' && masked[pos - 1] != '!')) {
        const auto [ln, col] = ctx.LineCol(pos);
        ctx.Emit("SVL-COR-018", LintSeverity::kWarning, ln, col, 3,
                 "intra-assignment delay on blocking assignment ('= #'); avoid blocking delays");
      }
      pos += 3;
    }
  }

  // SVL-COR-022: non-blocking assignment `<=` inside a `function`.
  if (ctx.Enabled("SVL-COR-022")) {
    for (const auto& r : routines) {
      if (!r.is_func) {
        continue;
      }
      const std::string_view body = masked.substr(r.body_start, r.body_end - r.body_start);
      const auto rlines = SplitLinesWithOffsets(body);
      for (const auto& [rl, off] : rlines) {
        const std::string_view t = Trim5(rl);
        if (const size_t nba = t.find("<=");
            nba != std::string_view::npos && FindWord(t, "if") == std::string_view::npos &&
            FindWord(t, "while") == std::string_view::npos &&
            FindWord(t, "for") == std::string_view::npos &&
            FindWord(t, "return") == std::string_view::npos &&
            t.substr(0, nba).find("vif.") == std::string_view::npos &&
            t.substr(0, nba).find('(') == std::string_view::npos) {
          const size_t nba_abs =
              r.body_start + off + static_cast<size_t>(t.data() - rl.data()) + nba;
          const auto [ln, col] = ctx.LineCol(nba_abs);
          ctx.Emit("SVL-COR-022", LintSeverity::kError, ln, col, 2,
                   "non-blocking assignment '<=' is illegal inside a function",
                   MakeFix("Replace non-blocking assignment '<=' with blocking assignment '='",
                           nba_abs, 2, "=", FixSafety::kUnsafe));
        }
      }
    }
  }

  // SVL-COR-026: `` `timescale `` precision coarser than time unit.
  if (ctx.Enabled("SVL-COR-026")) {
    const auto raw_lines = SplitLinesWithOffsets(ctx.content);
    for (size_t i = 0; i < raw_lines.size(); ++i) {
      const std::string_view t = Trim5(raw_lines[i].first);
      if (t.starts_with("`timescale ")) {
        const std::string_view rest = Trim5(t.substr(11));
        const size_t sl = rest.find('/');
        if (sl != std::string_view::npos) {
          const int64_t unit_fs = TimescaleToFs5(rest.substr(0, sl));
          const int64_t prec_fs = TimescaleToFs5(rest.substr(sl + 1));
          if (unit_fs > 0 && prec_fs > unit_fs) {
            ctx.Emit("SVL-COR-026", LintSeverity::kError, static_cast<uint32_t>(i + 1), 1, 10,
                     "timescale precision is coarser than time unit");
          }
        }
      }
    }
  }

  // SVL-PRF-014: associative array read without `.exists()` guard.
  if (ctx.Enabled("SVL-PRF-014")) {
    std::unordered_set<std::string> assoc_vars;
    for (const auto& [ln, _] : lines) {
      const std::string_view t = Trim5(ln);
      const size_t lb = t.find('[');
      const size_t rb = (lb != std::string_view::npos) ? t.find(']', lb) : std::string_view::npos;
      if (lb != std::string_view::npos && rb != std::string_view::npos && t.ends_with(';')) {
        const std::string_view key = Trim5(t.substr(lb + 1, rb - lb - 1));
        if (!key.empty() && key != "$" && key.find(':') == std::string_view::npos &&
            std::isdigit(static_cast<unsigned char>(key[0])) == 0 &&
            (key == "int" || key == "string" || key == "bit" || key == "longint" || key == "*")) {
          size_t e = lb;
          while (e > 0 && !IsIdentChar(t[e - 1])) {
            --e;
          }
          size_t b = e;
          while (b > 0 && IsIdentChar(t[b - 1])) {
            --b;
          }
          const std::string aname(t.substr(b, e - b));
          if (!aname.empty()) {
            assoc_vars.insert(aname);
          }
        }
      }
    }
    if (!assoc_vars.empty()) {
      for (const auto& r : routines) {
        const std::string_view body = masked.substr(r.body_start, r.body_end - r.body_start);
        for (const std::string& a : assoc_vars) {
          if (body.find(a + ".exists(") != std::string_view::npos) {
            continue;
          }
          const size_t hit = body.find(a + "[");
          if (hit != std::string_view::npos) {
            // Ensure it's a read (not plain LHS `a[k] = val`).
            const size_t ls = body.rfind('\n', hit);
            const size_t le = body.find('\n', hit);
            const std::string_view lnv =
                Trim5(body.substr(ls == std::string_view::npos ? 0 : ls + 1,
                                  (le == std::string_view::npos ? body.size() : le) -
                                      (ls == std::string_view::npos ? 0 : ls + 1)));
            const size_t eq = lnv.find(" = ");
            const size_t ah = lnv.find(a + "[");
            const bool pure_write = (eq != std::string_view::npos && ah < eq &&
                                     FindWord(lnv, "if") == std::string_view::npos);
            if (!pure_write) {
              const auto [ln, col] = ctx.LineCol(r.body_start + hit);
              ctx.Emit("SVL-PRF-014", LintSeverity::kWarning, ln, col,
                       static_cast<uint32_t>(a.size()),
                       sv::Format("associative array '{}' read without .exists() guard", a));
            }
          }
        }
      }
    }
  }

  // SVL-PRF-015: immediate `[0]` dereference on array locator method result.
  if (ctx.Enabled("SVL-PRF-015")) {
    for (const std::string_view loc_fn :
         {".find(", ".find_index(", ".find_first(", ".find_last(", ".unique(", ".min(", ".max("}) {
      size_t pos = 0;
      while ((pos = masked.find(loc_fn, pos)) != std::string_view::npos) {
        const size_t semi = masked.find(';', pos);
        const std::string_view seg =
            masked.substr(pos, (semi == std::string_view::npos ? masked.size() : semi) - pos);
        if (seg.find(")[0]") != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(pos);
          ctx.Emit("SVL-PRF-015", LintSeverity::kError, ln, col,
                   static_cast<uint32_t>(loc_fn.size()),
                   "immediate '[0]' dereference on array locator result without empty-queue check");
        }
        pos += loc_fn.size();
      }
    }
  }
  (void)classes;
}

// =============================================================================
// 2. Concurrency (26 rules): SVL-CON-003..014, 016..020, 022..023, 025..030, SVL-COR-024
// =============================================================================
void CheckConcurrencyRules(LintContext& ctx, std::string_view masked) {
  const auto lines = SplitLinesWithOffsets(masked);
  const auto routines = ScanRoutines5(masked);
  const auto classes = ScanClasses5(masked);

  // SVL-CON-003: unbounded mailbox instantiation `mb = new();`.
  if (ctx.Enabled("SVL-CON-003")) {
    std::unordered_set<std::string> mboxes;
    for (const auto& [ln, _] : lines) {
      const std::string_view t = Trim5(ln);
      if (t.starts_with("mailbox")) {
        size_t semi = t.find(';');
        if (const size_t eq = t.find('='); eq != std::string_view::npos && eq < semi) {
          semi = eq;
        }
        if (semi != std::string_view::npos) {
          size_t e = semi;
          while (e > 0 && !IsIdentChar(t[e - 1])) {
            --e;
          }
          size_t b = e;
          while (b > 0 && IsIdentChar(t[b - 1])) {
            --b;
          }
          const std::string nm(t.substr(b, e - b));
          if (!nm.empty()) {
            mboxes.insert(nm);
          }
        }
      }
    }
    for (const std::string& mb : mboxes) {
      const std::string pat = mb + " = new()";
      if (const size_t pos = masked.find(pat); pos != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(pos);
        ctx.Emit("SVL-CON-003", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(pat.size()),
                 sv::Format("mailbox '{}' instantiated without depth bound", mb));
      }
    }
  }

  // SVL-CON-004: `try_get(...)` called as standalone statement ignoring return value.
  if (ctx.Enabled("SVL-CON-004")) {
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view t = Trim5(lines[i].first);
      if (t.find(".try_get(") != std::string_view::npos &&
          FindWord(t, "if") == std::string_view::npos &&
          FindWord(t, "while") == std::string_view::npos && t.find('=') == std::string_view::npos &&
          FindWord(t, "return") == std::string_view::npos) {
        ctx.Emit("SVL-CON-004", LintSeverity::kError, static_cast<uint32_t>(i + 1), 1, 7,
                 "semaphore try_get() return value ignored; may enter critical section unlocked");
      }
    }
  }

  // SVL-CON-005 (wait fork without fork) & SVL-CON-006 (disable fork without isolating scope).
  if (ctx.Enabled("SVL-CON-005") || ctx.Enabled("SVL-CON-006")) {
    for (const auto& r : routines) {
      const std::string_view body = masked.substr(r.body_start, r.body_end - r.body_start);
      // Check if body has any actual `fork` spawn (not `wait fork` / `disable fork`).
      bool has_spawn = false;
      size_t p = 0;
      while ((p = FindWord(body, "fork", p)) != std::string_view::npos) {
        const size_t ls = body.rfind('\n', p);
        const std::string_view pre =
            Trim5(body.substr(ls == std::string_view::npos ? 0 : ls + 1,
                              p - (ls == std::string_view::npos ? 0 : ls + 1)));
        if (!pre.ends_with("wait") && !pre.ends_with("disable")) {
          has_spawn = true;
          break;
        }
        p += 4;
      }
      if (ctx.Enabled("SVL-CON-005") && !has_spawn) {
        if (const size_t wf = body.find("wait fork"); wf != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(r.body_start + wf);
          ctx.Emit("SVL-CON-005", LintSeverity::kWarning, ln, col, 9,
                   "'wait fork' in routine that spawns no child threads");
        }
      }
      if (ctx.Enabled("SVL-CON-006") && !has_spawn) {
        if (const size_t df = body.find("disable fork"); df != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(r.body_start + df);
          ctx.Emit("SVL-CON-006", LintSeverity::kError, ln, col, 12,
                   "'disable fork' without an isolating 'fork ... join' guard scope");
        }
      }
    }
  }

  // SVL-CON-007: `wait(var)` inside loop where `var` is never modified anywhere in file.
  if (ctx.Enabled("SVL-CON-007")) {
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view t = Trim5(lines[i].first);
      if (t.starts_with("wait(") || t.starts_with("wait (")) {
        const size_t lp = t.find('(');
        const size_t rp = FindMatchingParen5(t, lp);
        if (lp != std::string_view::npos && rp != std::string_view::npos) {
          const std::string_view arg = Trim5(t.substr(lp + 1, rp - lp - 1));
          if (!arg.empty() && std::ranges::all_of(arg, IsIdentChar) &&
              std::isdigit(static_cast<unsigned char>(arg[0])) == 0) {
            const std::string v(arg);
            if (masked.find(v + " =") == std::string_view::npos &&
                masked.find(v + " <=") == std::string_view::npos &&
                masked.find(v + "++") == std::string_view::npos) {
              ctx.Emit("SVL-CON-007", LintSeverity::kWarning, static_cast<uint32_t>(i + 1), 1, 4,
                       sv::Format("wait({}) condition variable is never modified", v));
            }
          }
        }
      }
    }
  }

  // SVL-CON-008 & SVL-CON-028: `for` loop variable captured directly in `fork ... join_none/any`.
  if (ctx.Enabled("SVL-CON-008") || ctx.Enabled("SVL-CON-028")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "for", pos)) != std::string_view::npos) {
      const size_t lp = masked.find('(', pos + 3);
      const size_t rp =
          (lp != std::string_view::npos) ? FindMatchingParen5(masked, lp) : std::string_view::npos;
      if (lp != std::string_view::npos && rp != std::string_view::npos && lp < pos + 8) {
        const std::string_view hdr = masked.substr(lp + 1, rp - lp - 1);
        const size_t eq = hdr.find('=');
        const size_t beg = FindWord(masked, "begin", rp + 1);
        if (eq != std::string_view::npos && beg != std::string_view::npos && beg < rp + 12) {
          size_t e = eq;
          while (e > 0 && !IsIdentChar(hdr[e - 1])) {
            --e;
          }
          size_t b = e;
          while (b > 0 && IsIdentChar(hdr[b - 1])) {
            --b;
          }
          const std::string lvar(hdr.substr(b, e - b));
          const size_t en = FindMatchingEnd5(masked, beg);
          if (!lvar.empty() && en != std::string_view::npos) {
            const std::string_view lbody = masked.substr(beg + 5, en - beg - 5);
            const size_t fk = FindWord(lbody, "fork");
            ForkSpan5 fsp;
            if (fk != std::string_view::npos && FindMatchingJoin5(lbody, fk, fsp) &&
                (fsp.join_kind == "join_none" || fsp.join_kind == "join_any")) {
              const std::string_view fbody = lbody.substr(fk + 4, fsp.join_pos - fk - 4);
              // Ignore `automatic <type> k = <lvar>;` declarations (parent-thread snapshot copy).
              bool captured = false;
              for (const auto& [fl, _] : SplitLinesWithOffsets(fbody)) {
                const std::string_view ft = Trim5(fl);
                if (ft.starts_with("automatic ")) {
                  continue;
                }
                if (FindWord(ft, lvar) != std::string_view::npos) {
                  captured = true;
                  break;
                }
              }
              if (captured) {
                const auto [ln, col] = ctx.LineCol(beg + 5 + fk);
                if (ctx.Enabled("SVL-CON-008")) {
                  const size_t fk_abs = beg + 5 + fk;
                  size_t fls = masked.rfind('\n', fk_abs);
                  fls = (fls == std::string_view::npos) ? 0 : fls + 1;
                  size_t ind_end = fls;
                  while (ind_end < fk_abs &&
                         (ctx.content[ind_end] == ' ' || ctx.content[ind_end] == '\t')) {
                    ++ind_end;
                  }
                  const std::string indent(ctx.content.substr(fls, ind_end - fls));
                  const std::string copy_name = "__" + lvar;
                  std::vector<TextEdit> edits;
                  edits.push_back(TextEdit{
                      .byte_offset = static_cast<uint32_t>(fk_abs + 4),
                      .byte_length = 0,
                      .replacement =
                          sv::Format("\n{}  automatic int {} = {};", indent, copy_name, lvar),
                  });
                  for (const auto& [fl, foff] : SplitLinesWithOffsets(fbody)) {
                    const std::string_view ft = Trim5(fl);
                    if (ft.starts_with("automatic ")) {
                      continue;
                    }
                    size_t scan = 0;
                    size_t hit = std::string_view::npos;
                    while ((hit = FindWord(fl, lvar, scan)) != std::string_view::npos) {
                      edits.push_back(TextEdit{
                          .byte_offset = static_cast<uint32_t>(fk_abs + 4 + foff + hit),
                          .byte_length = static_cast<uint32_t>(lvar.size()),
                          .replacement = copy_name,
                      });
                      scan = hit + lvar.size();
                    }
                  }
                  ctx.Emit("SVL-CON-008", LintSeverity::kError, ln, col, 4,
                           sv::Format("loop index '{}' captured by reference in fork...{}", lvar,
                                      fsp.join_kind),
                           MakeMultiFix(
                               sv::Format("Bind loop variable '{}' in automatic local copy '{}'",
                                          lvar, copy_name),
                               std::move(edits), FixSafety::kUnsafe));
                }
                if (ctx.Enabled("SVL-CON-028")) {
                  ctx.Emit("SVL-CON-028", LintSeverity::kError, ln, col, 4,
                           sv::Format("loop variable '{}' shared across fork...{} threads; copy to "
                                      "an automatic local",
                                      lvar, fsp.join_kind));
                }
              }
            }
          }
        }
      }
      pos += 3;
    }
  }

  // SVL-CON-009: blocking event trigger `-> ev;` inside clocked `always @(posedge/negedge ...)` /
  // `always_ff`.
  if (ctx.Enabled("SVL-CON-009")) {
    for (const std::string_view kw : {"always_ff", "always"}) {
      size_t pos = 0;
      while ((pos = FindWord(masked, kw, pos)) != std::string_view::npos) {
        const size_t beg = FindWord(masked, "begin", pos);
        if (beg != std::string_view::npos && beg < pos + 60) {
          const std::string_view hdr = masked.substr(pos, beg - pos);
          if (kw == "always_ff" || hdr.find("posedge") != std::string_view::npos ||
              hdr.find("negedge") != std::string_view::npos) {
            const size_t en = FindMatchingEnd5(masked, beg);
            if (en != std::string_view::npos) {
              const std::string_view body = masked.substr(beg + 5, en - beg - 5);
              size_t tp = 0;
              while ((tp = body.find("->", tp)) != std::string_view::npos) {
                if (tp + 2 >= body.size() || body[tp + 2] != '>') {
                  const auto [ln, col] = ctx.LineCol(beg + 5 + tp);
                  ctx.Emit("SVL-CON-009", LintSeverity::kWarning, ln, col, 2,
                           "blocking event trigger '->' inside clocked block; prefer '->>'");
                }
                tp += 2;
              }
            }
          }
        }
        pos += kw.size();
      }
    }
  }

  // SVL-CON-010: `disable <named_block>;` inside a class method (skip `disable fork;`).
  if (ctx.Enabled("SVL-CON-010")) {
    for (const auto& c : classes) {
      const std::string_view body = masked.substr(c.start, c.end - c.start);
      size_t pos = 0;
      while ((pos = FindWord(body, "disable", pos)) != std::string_view::npos) {
        const std::string tgt = ReadIdent5(body, pos + 7);
        if (!tgt.empty() && tgt != "fork") {
          const auto [ln, col] = ctx.LineCol(c.start + pos);
          ctx.Emit("SVL-CON-010", LintSeverity::kError, ln, col,
                   static_cast<uint32_t>(7 + 1 + tgt.size()),
                   sv::Format("'disable {}' inside class kills all instances sharing the block; "
                              "use process handle or disable fork",
                              tgt));
        }
        pos += 7;
      }
    }
  }

  // SVL-CON-011: unguarded blocking handshake wait (`wait(vif.sig)` / `@(posedge vif.sig)`) inside
  // non-monitor class task without timeout.
  if (ctx.Enabled("SVL-CON-011")) {
    for (const auto& c : classes) {
      if (c.base == "uvm_monitor" || c.name.find("monitor") != std::string::npos) {
        continue;
      }
      const std::string_view cbody = masked.substr(c.start, c.end - c.start);
      for (const auto& r : ScanRoutines5(cbody)) {
        if (r.is_func || r.name.find("timeout") != std::string::npos) {
          continue;
        }
        const std::string_view body = cbody.substr(r.body_start, r.body_end - r.body_start);
        const bool has_join_any = (FindWord(body, "join_any") != std::string_view::npos);
        const auto rlines = SplitLinesWithOffsets(body);
        int fork_depth = 0;
        for (const auto& [rl, off] : rlines) {
          const std::string_view t = Trim5(rl);
          if (FindWord(t, "fork") != std::string_view::npos &&
              FindWord(t, "wait") == std::string_view::npos &&
              FindWord(t, "disable") == std::string_view::npos) {
            ++fork_depth;
          }
          if (FindWord(t, "join_any") != std::string_view::npos ||
              FindWord(t, "join") != std::string_view::npos ||
              FindWord(t, "join_none") != std::string_view::npos) {
            if (fork_depth > 0) {
              --fork_depth;
            }
          }
          if (fork_depth > 0 && has_join_any) {
            continue;
          }
          const bool is_vif_wait =
              ((t.starts_with("wait(") || t.starts_with("wait (")) &&
               t.find("vif.") != std::string_view::npos) ||
              (t.starts_with("@(") && (t.find("posedge vif.") != std::string_view::npos ||
                                       t.find("negedge vif.") != std::string_view::npos));
          if (is_vif_wait && t.find("rst") == std::string_view::npos &&
              t.find("reset") == std::string_view::npos &&
              t.find("clk") == std::string_view::npos &&
              t.find("clock") == std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(c.start + r.body_start + off);
            ctx.Emit(
                "SVL-CON-011", LintSeverity::kWarning, ln, col, 4,
                "unguarded blocking handshake wait on virtual interface signal without timeout");
          }
        }
      }
    }
  }

  // SVL-CON-012: `@(ev)` inside `fork ... join_none` racing with immediate `-> ev`.
  if (ctx.Enabled("SVL-CON-012")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "fork", pos)) != std::string_view::npos) {
      ForkSpan5 fsp;
      if (FindMatchingJoin5(masked, pos, fsp) && fsp.join_kind == "join_none") {
        const std::string_view fbody = masked.substr(pos + 4, fsp.join_pos - pos - 4);
        const size_t at = fbody.find("@(");
        if (at != std::string_view::npos) {
          const size_t rp = fbody.find(')', at + 2);
          if (rp != std::string_view::npos) {
            const std::string ev = std::string(Trim5(fbody.substr(at + 2, rp - at - 2)));
            if (!ev.empty() && std::ranges::all_of(ev, IsIdentChar)) {
              const std::string_view after = masked.substr(
                  fsp.join_pos + 9, std::min<size_t>(120, masked.size() - (fsp.join_pos + 9)));
              if (after.find("-> " + ev) != std::string_view::npos ||
                  after.find("->" + ev) != std::string_view::npos) {
                const auto [ln, col] = ctx.LineCol(pos + 4 + at);
                ctx.Emit("SVL-CON-012", LintSeverity::kError, ln, col,
                         static_cast<uint32_t>(ev.size() + 3),
                         sv::Format("event race: '@({})' in fork..join_none may miss immediate "
                                    "'-> {}'; use wait({}.triggered)",
                                    ev, ev, ev));
              }
            }
          }
        }
      }
      pos += 4;
    }
  }

  // SVL-CON-013: non-blocking assignment `<=` to a `string` or queue/dynamic-array variable.
  if (ctx.Enabled("SVL-CON-013")) {
    std::unordered_set<std::string> dyn_vars;
    for (const auto& [ln, _] : lines) {
      const std::string_view t = Trim5(ln);
      if (t.starts_with("string ")) {
        const std::string v = ReadIdent5(t, 7);
        if (!v.empty()) {
          dyn_vars.insert(v);
        }
      } else if (t.find("[$];") != std::string_view::npos ||
                 t.find("[];") != std::string_view::npos) {
        const size_t lb = t.find('[');
        size_t e = lb;
        while (e > 0 && !IsIdentChar(t[e - 1])) {
          --e;
        }
        size_t b = e;
        while (b > 0 && IsIdentChar(t[b - 1])) {
          --b;
        }
        const std::string v(t.substr(b, e - b));
        if (!v.empty()) {
          dyn_vars.insert(v);
        }
      }
    }
    for (const std::string& v : dyn_vars) {
      const std::string pat = v + " <=";
      size_t hit = 0;
      while ((hit = masked.find(pat, hit)) != std::string_view::npos) {
        if (hit == 0 || !IsIdentChar(masked[hit - 1])) {
          const auto [ln, col] = ctx.LineCol(hit);
          const size_t op_off = hit + v.size() + 1;
          ctx.Emit("SVL-CON-013", LintSeverity::kError, ln, col, static_cast<uint32_t>(pat.size()),
                   sv::Format("non-blocking assignment '<=' on dynamic/string variable '{}'", v),
                   MakeFix("Replace '<=' with blocking '='", op_off, 2, "=", FixSafety::kSafe));
        }
        hit += pat.size();
      }
    }
  }

  // SVL-CON-014: `ref` argument captured inside `fork ... join_none`.
  if (ctx.Enabled("SVL-CON-014")) {
    for (const auto& r : routines) {
      if (FindWord(r.params_raw, "ref") == std::string_view::npos) {
        continue;
      }
      std::vector<std::string> ref_args;
      const std::string_view pr = r.params_raw;
      size_t p = 0;
      while (p < pr.size()) {
        const size_t cm = pr.find(',', p);
        const std::string_view seg =
            Trim5(cm == std::string_view::npos ? pr.substr(p) : pr.substr(p, cm - p));
        if (FindWord(seg, "ref") != std::string_view::npos) {
          size_t e = seg.size();
          while (e > 0 && IsIdentChar(seg[e - 1])) {
            --e;
          }
          ref_args.emplace_back(seg.substr(e));
        }
        if (cm == std::string_view::npos) {
          break;
        }
        p = cm + 1;
      }
      const std::string_view body = masked.substr(r.body_start, r.body_end - r.body_start);
      size_t fp = 0;
      while ((fp = FindWord(body, "fork", fp)) != std::string_view::npos) {
        ForkSpan5 fsp;
        if (FindMatchingJoin5(body, fp, fsp) && fsp.join_kind == "join_none") {
          const std::string_view fbody = body.substr(fp + 4, fsp.join_pos - fp - 4);
          for (const std::string& ra : ref_args) {
            if (FindWord(fbody, ra) != std::string_view::npos) {
              const auto [ln, col] = ctx.LineCol(r.body_start + fp);
              ctx.Emit("SVL-CON-014", LintSeverity::kError, ln, col, 4,
                       sv::Format("ref argument '{}' captured inside fork...join_none (dangling "
                                  "reference)",
                                  ra));
            }
          }
        }
        fp += 4;
      }
    }
  }

  // SVL-CON-016: inverted semaphore lock acquisition order across parallel fork threads.
  if (ctx.Enabled("SVL-CON-016")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "fork", pos)) != std::string_view::npos) {
      ForkSpan5 fsp;
      if (FindMatchingJoin5(masked, pos, fsp)) {
        const std::string_view fbody = masked.substr(pos + 4, fsp.join_pos - pos - 4);
        std::set<std::pair<std::string, std::string>> edges;
        size_t bp = 0;
        while ((bp = FindWord(fbody, "begin", bp)) != std::string_view::npos) {
          const size_t ep = FindMatchingEnd5(fbody, bp);
          if (ep == std::string_view::npos) {
            break;
          }
          const std::string_view thr = fbody.substr(bp + 5, ep - bp - 5);
          std::vector<std::string> locks;
          size_t gp = 0;
          while ((gp = thr.find(".get(", gp)) != std::string_view::npos) {
            size_t lb = gp;
            while (lb > 0 && IsIdentChar(thr[lb - 1])) {
              --lb;
            }
            const std::string lname(thr.substr(lb, gp - lb));
            if (!lname.empty()) {
              for (const std::string& prev : locks) {
                if (prev != lname) {
                  if (edges.contains({lname, prev})) {
                    const auto [ln, col] = ctx.LineCol(pos + 4 + bp + 5 + lb);
                    ctx.Emit("SVL-CON-016", LintSeverity::kError, ln, col,
                             static_cast<uint32_t>(lname.size()),
                             sv::Format("inverted lock acquisition order ('{}' vs '{}') risks "
                                        "circular deadlock",
                                        prev, lname));
                  }
                  edges.insert({prev, lname});
                }
              }
              locks.push_back(lname);
            }
            gp += 5;
          }
          bp = ep + 3;
        }
      }
      pos += 4;
    }
  }

  // SVL-CON-017: busy-wait delay polling loop (`while (!flag) #1;` or `forever begin #N; if (flag)
  // break; end`).
  if (ctx.Enabled("SVL-CON-017")) {
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view t = Trim5(lines[i].first);
      if (t.starts_with("while") && t.find('#') != std::string_view::npos &&
          t.find('@') == std::string_view::npos && t.find("begin") == std::string_view::npos) {
        ctx.Emit("SVL-CON-017", LintSeverity::kWarning, static_cast<uint32_t>(i + 1), 1, 5,
                 "busy-wait polling loop with '#delay'; use wait() or event '@' instead");
      }
    }
    size_t pos = 0;
    while ((pos = FindWord(masked, "forever", pos)) != std::string_view::npos) {
      const size_t beg = FindWord(masked, "begin", pos + 7);
      if (beg != std::string_view::npos && beg < pos + 16) {
        const size_t en = FindMatchingEnd5(masked, beg);
        if (en != std::string_view::npos) {
          const std::string_view body = masked.substr(beg + 5, en - beg - 5);
          if (body.find('#') != std::string_view::npos &&
              FindWord(body, "break") != std::string_view::npos &&
              body.find('@') == std::string_view::npos &&
              body.find("++") == std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(pos);
            ctx.Emit("SVL-CON-017", LintSeverity::kWarning, ln, col, 7,
                     "busy-wait forever polling loop with '#delay' and 'break'; use wait()");
          }
        }
      }
      pos += 7;
    }
  }

  // SVL-CON-018: concurrent unsynchronized writes to shared class scalar properties in fork.
  if (ctx.Enabled("SVL-CON-018") && ctx.unit != nullptr) {
    for (const auto& c : classes) {
      std::unordered_set<std::string> scalar_fields;
      for (const auto& it : ctx.unit->unit_items) {
        const auto* ac = std::get_if<syntax::ClassDecl>(&it.node);
        if (ac != nullptr && ac->name == c.name && ctx.InPrimaryFile(ac->loc)) {
          for (const auto& f : ac->fields) {
            if (f.unpacked_dims.empty() && (f.type.kind == syntax::BaseTypeKind::kInt ||
                                            f.type.kind == syntax::BaseTypeKind::kBit ||
                                            f.type.kind == syntax::BaseTypeKind::kLogic ||
                                            f.type.kind == syntax::BaseTypeKind::kByte)) {
              scalar_fields.insert(f.name);
            }
          }
        }
      }
      if (scalar_fields.empty()) {
        continue;
      }
      const std::string_view cbody = masked.substr(c.start, c.end - c.start);
      for (const auto& r : ScanRoutines5(cbody)) {
        const std::string_view rbody = cbody.substr(r.body_start, r.body_end - r.body_start);
        size_t fp = 0;
        while ((fp = FindWord(rbody, "fork", fp)) != std::string_view::npos) {
          ForkSpan5 fsp;
          if (FindMatchingJoin5(rbody, fp, fsp)) {
            const std::string_view fbody = rbody.substr(fp + 4, fsp.join_pos - fp - 4);
            if (fbody.find(".get(") == std::string_view::npos) {
              // Count writes per field across lines/branches inside fork + after join_none.
              const std::string_view after = (fsp.join_kind == "join_none")
                                                 ? rbody.substr(fsp.join_pos + 9)
                                                 : std::string_view{};
              for (const std::string& f : scalar_fields) {
                auto count_writes = [&](std::string_view s) {
                  uint32_t w = 0;
                  size_t p = 0;
                  while ((p = FindWord(s, f, p)) != std::string_view::npos) {
                    const std::string_view rest = Trim5(s.substr(p + f.size()));
                    if (rest.starts_with("++") || rest.starts_with("--") ||
                        (rest.starts_with('=') && !rest.starts_with("=="))) {
                      ++w;
                    }
                    p += f.size();
                  }
                  return w;
                };
                const uint32_t in_fork = count_writes(fbody);
                const uint32_t in_after = count_writes(after);
                if (in_fork >= 2u || (in_fork >= 1u && in_after >= 1u)) {
                  const auto [ln, col] = ctx.LineCol(c.start + r.body_start + fp);
                  ctx.Emit("SVL-CON-018", LintSeverity::kWarning, ln, col, 4,
                           sv::Format("shared property '{}' modified concurrently across threads "
                                      "without synchronization",
                                      f));
                  break;
                }
              }
            }
          }
          fp += 4;
        }
      }
    }
  }

  // SVL-CON-019: `repeat (...)` loop in a `task` with no timing/blocking control.
  if (ctx.Enabled("SVL-CON-019")) {
    for (const auto& r : routines) {
      if (r.is_func) {
        continue;
      }
      const std::string_view body = masked.substr(r.body_start, r.body_end - r.body_start);
      size_t pos = 0;
      while ((pos = FindWord(body, "repeat", pos)) != std::string_view::npos) {
        const size_t lp = body.find('(', pos + 6);
        const size_t rp =
            (lp != std::string_view::npos) ? FindMatchingParen5(body, lp) : std::string_view::npos;
        const size_t beg = (rp != std::string_view::npos) ? FindWord(body, "begin", rp + 1)
                                                          : std::string_view::npos;
        if (beg != std::string_view::npos && beg < rp + 12) {
          const size_t en = FindMatchingEnd5(body, beg);
          if (en != std::string_view::npos) {
            const std::string_view rbody = body.substr(beg + 5, en - beg - 5);
            if (rbody.find('#') == std::string_view::npos &&
                rbody.find('@') == std::string_view::npos &&
                FindWord(rbody, "wait") == std::string_view::npos &&
                rbody.find('(') == std::string_view::npos) {
              const auto [ln, col] = ctx.LineCol(r.body_start + pos);
              ctx.Emit("SVL-CON-019", LintSeverity::kWarning, ln, col, 6,
                       "repeat loop inside task has no timing control; executes in zero time");
            }
          }
        }
        pos += 6;
      }
    }
  }

  // SVL-CON-020: zero-time `forever begin ... end` loop (no `#`, `@`, `wait`, `break`, `return`,
  // or task/method call).
  if (ctx.Enabled("SVL-CON-020")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "forever", pos)) != std::string_view::npos) {
      const size_t beg = FindWord(masked, "begin", pos + 7);
      if (beg != std::string_view::npos && beg < pos + 16) {
        const size_t en = FindMatchingEnd5(masked, beg);
        if (en != std::string_view::npos) {
          const std::string_view fbody = masked.substr(beg + 5, en - beg - 5);
          bool has_call = false;
          size_t cp = 0;
          while ((cp = fbody.find('(', cp)) != std::string_view::npos) {
            size_t e = cp;
            while (e > 0 && !IsIdentChar(fbody[e - 1])) {
              --e;
            }
            size_t b = e;
            while (b > 0 && IsIdentChar(fbody[b - 1])) {
              --b;
            }
            const std::string_view fn = fbody.substr(b, e - b);
            if (!fn.empty() && fn != "if" && fn != "while" && fn != "for" && fn != "case" &&
                fn != "repeat") {
              has_call = true;
              break;
            }
            ++cp;
          }
          if (fbody.find('#') == std::string_view::npos &&
              fbody.find('@') == std::string_view::npos &&
              FindWord(fbody, "wait") == std::string_view::npos &&
              FindWord(fbody, "break") == std::string_view::npos &&
              FindWord(fbody, "return") == std::string_view::npos && !has_call) {
            const auto [ln, col] = ctx.LineCol(pos);
            ctx.Emit("SVL-CON-020", LintSeverity::kError, ln, col, 7,
                     "zero-time 'forever' loop has no blocking wait/delay or exit (hangs sim)");
          }
        }
      }
      pos += 7;
    }
  }

  // SVL-CON-022: `wait(ev.triggered)` in `forever`/`while` loop without `#` or `@(` time advance.
  if (ctx.Enabled("SVL-CON-022")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "forever", pos)) != std::string_view::npos) {
      const size_t beg = FindWord(masked, "begin", pos + 7);
      if (beg != std::string_view::npos && beg < pos + 16) {
        const size_t en = FindMatchingEnd5(masked, beg);
        if (en != std::string_view::npos) {
          const std::string_view fbody = masked.substr(beg + 5, en - beg - 5);
          if (fbody.find(".triggered") != std::string_view::npos &&
              fbody.find('#') == std::string_view::npos &&
              fbody.find('@') == std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(pos);
            ctx.Emit("SVL-CON-022", LintSeverity::kError, ln, col, 7,
                     "wait(ev.triggered) inside loop without time advance causes zero-delay hang");
          }
        }
      }
      pos += 7;
    }
  }

  // SVL-CON-023: `fork` inside a `function`.
  if (ctx.Enabled("SVL-CON-023")) {
    for (const auto& r : routines) {
      if (!r.is_func) {
        continue;
      }
      const std::string_view body = masked.substr(r.body_start, r.body_end - r.body_start);
      if (const size_t fk = FindWord(body, "fork"); fk != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(r.body_start + fk);
        ctx.Emit("SVL-CON-023", LintSeverity::kWarning, ln, col, 4,
                 "spawning threads via 'fork' inside a function is fragile");
      }
    }
  }

  // SVL-CON-025: discarded return value of `.try_put(`.
  if (ctx.Enabled("SVL-CON-025")) {
    for (size_t i = 0; i < lines.size(); ++i) {
      const std::string_view t = Trim5(lines[i].first);
      if (t.find(".try_put(") != std::string_view::npos &&
          (t.find("void'(") != std::string_view::npos ||
           (t.find('=') == std::string_view::npos && FindWord(t, "if") == std::string_view::npos &&
            FindWord(t, "return") == std::string_view::npos))) {
        ctx.Emit("SVL-CON-025", LintSeverity::kError, static_cast<uint32_t>(i + 1), 1, 7,
                 "discarded return value of try_put() silently drops transactions on full FIFO");
      }
    }
  }

  // SVL-CON-026: blocking event trigger `-> ev;` inside a class task.
  if (ctx.Enabled("SVL-CON-026")) {
    for (const auto& c : classes) {
      const std::string_view cbody = masked.substr(c.start, c.end - c.start);
      size_t pos = 0;
      while ((pos = cbody.find("->", pos)) != std::string_view::npos) {
        if (pos + 2 >= cbody.size() || cbody[pos + 2] != '>') {
          const auto [ln, col] = ctx.LineCol(c.start + pos);
          ctx.Emit("SVL-CON-026", LintSeverity::kWarning, ln, col, 2,
                   "blocking event trigger '->' risks zero-delay race; prefer nonblocking '->>'",
                   MakeFix("Replace blocking event trigger '->' with non-blocking '->>'",
                           c.start + pos, 2, "->>", FixSafety::kUnsafe));
        }
        pos += 2;
      }
    }
  }

  // SVL-CON-027: lock/semaphore acquired and released in task, but early `return;` leaks lock.
  if (ctx.Enabled("SVL-CON-027")) {
    for (const auto& r : routines) {
      if (r.is_func) {
        continue;
      }
      const std::string_view body = masked.substr(r.body_start, r.body_end - r.body_start);
      const bool has_acq = (body.find(".get(") != std::string_view::npos ||
                            body.find(".try_get(") != std::string_view::npos ||
                            FindWord(body, "lock") != std::string_view::npos);
      const bool has_rel = (body.find(".put(") != std::string_view::npos ||
                            FindWord(body, "unlock") != std::string_view::npos);
      if (!has_acq || !has_rel) {
        continue;
      }
      const auto rlines = SplitLinesWithOffsets(body);
      bool held = false;
      for (size_t i = 0; i < rlines.size(); ++i) {
        const std::string_view t = Trim5(rlines[i].first);
        if (t.find(".try_get(") != std::string_view::npos) {
          held = true;
          continue;  // `if (!sem.try_get()) return;` is the failed-acquire early exit.
        }
        if (t.find(".get(") != std::string_view::npos ||
            (FindWord(t, "lock") != std::string_view::npos &&
             FindWord(t, "unlock") == std::string_view::npos)) {
          held = true;
          continue;
        }
        if (t.find(".put(") != std::string_view::npos ||
            FindWord(t, "unlock") != std::string_view::npos) {
          // If the next non-empty line is `return;`, this release covers that return.
          if (i + 1 < rlines.size() &&
              FindWord(Trim5(rlines[i + 1].first), "return") != std::string_view::npos) {
            ++i;
            continue;
          }
          held = false;
          continue;
        }
        if (held && FindWord(t, "return") != std::string_view::npos &&
            t.find(".put(") == std::string_view::npos &&
            FindWord(t, "unlock") == std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(r.body_start + rlines[i].second);
          ctx.Emit("SVL-CON-027", LintSeverity::kError, ln, col, 6,
                   "early 'return' exits routine while semaphore/lock is still held");
        }
      }
    }
  }

  // SVL-CON-029: static-lifetime `task` (missing `automatic`) in module/package declaring locals.
  if (ctx.Enabled("SVL-CON-029")) {
    // Check routines that are NOT inside any class span.
    for (const auto& r : routines) {
      if (r.is_func || r.is_automatic) {
        continue;
      }
      bool in_class = false;
      for (const auto& c : classes) {
        if (r.header_start >= c.start && r.header_start <= c.end) {
          in_class = true;
          break;
        }
      }
      if (in_class) {
        continue;
      }
      const std::string_view body = masked.substr(r.body_start, r.body_end - r.body_start);
      bool has_local = false;
      for (const auto& [rl, _] : SplitLinesWithOffsets(body)) {
        const std::string_view t = Trim5(rl);
        for (const std::string_view ty : {"int ", "bit ", "logic ", "byte ", "string ", "real "}) {
          if (t.starts_with(ty)) {
            has_local = true;
            break;
          }
        }
      }
      if (has_local) {
        const auto [ln, col] = ctx.LineCol(r.header_start);
        ctx.Emit("SVL-CON-029", LintSeverity::kError, ln, col, 4,
                 sv::Format("non-class task '{}' defaults to static lifetime; add 'task automatic'",
                            r.name));
      }
    }
  }

  // SVL-CON-030: unbounded `fork ... join_none` inside `forever` / `while (1)` without semaphore
  // throttling.
  if (ctx.Enabled("SVL-CON-030")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "forever", pos)) != std::string_view::npos) {
      const size_t beg = FindWord(masked, "begin", pos + 7);
      if (beg != std::string_view::npos && beg < pos + 16) {
        const size_t en = FindMatchingEnd5(masked, beg);
        if (en != std::string_view::npos) {
          const std::string_view fbody = masked.substr(beg + 5, en - beg - 5);
          const size_t fk = FindWord(fbody, "fork");
          if (fk != std::string_view::npos &&
              FindWord(fbody, "join_none") != std::string_view::npos) {
            // Check if a semaphore variable's `.get(` throttles spawns inside the loop.
            bool throttled = false;
            for (const auto& [ln, _] : lines) {
              const std::string_view t = Trim5(ln);
              if (t.starts_with("semaphore ")) {
                const std::string sname = ReadIdent5(t, 10);
                if (!sname.empty() && fbody.find(sname + ".get(") != std::string_view::npos) {
                  throttled = true;
                  break;
                }
              }
            }
            if (!throttled) {
              const auto [ln, col] = ctx.LineCol(beg + 5 + fk);
              ctx.Emit("SVL-CON-030", LintSeverity::kWarning, ln, col, 4,
                       "unbounded fork...join_none inside forever loop without concurrency limit");
            }
          }
        }
      }
      pos += 7;
    }
  }

  // SVL-COR-024: `$fopen` without matching `$fclose`.
  if (ctx.Enabled("SVL-COR-024")) {
    if (const size_t fo = masked.find("$fopen(");
        fo != std::string_view::npos && masked.find("$fclose(") == std::string_view::npos) {
      const auto [ln, col] = ctx.LineCol(fo);
      ctx.Emit("SVL-COR-024", LintSeverity::kWarning, ln, col, 6,
               "file handle opened with $fopen() is never closed with $fclose()");
    }
  }
}

}  // namespace

void RunCorrectnessConcurrencyRules(LintContext& ctx) {
  const std::string masked = MaskComments(ctx.content, /*mask_strings=*/true);
  const std::string masked_keep_str = MaskComments(ctx.content, /*mask_strings=*/false);
  CheckCorrectnessRules(ctx, masked, masked_keep_str);
  CheckConcurrencyRules(ctx, masked);
}

}  // namespace sv::lint::detail
