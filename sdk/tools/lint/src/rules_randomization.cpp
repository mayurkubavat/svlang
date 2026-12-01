// Copyright 2026 svlang contributors
// SPDX-License-Identifier: Apache-2.0
//
// Pure-C++23 lint rules — Randomization:
//   - random (32): SVL-RND-002, 004..026, 030..037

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
#include <vector>

#include "lint_internal.hpp"
#include "sv/base/format.hpp"

namespace sv::lint::detail {

namespace {

std::string_view TrimR(std::string_view s) noexcept {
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

std::string_view TrimAllR(std::string_view s) noexcept {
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

std::string ReadIdentR(std::string_view s, size_t pos) {
  while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) {
    ++pos;
  }
  const size_t st = pos;
  while (pos < s.size() && IsIdentChar(s[pos])) {
    ++pos;
  }
  return std::string(s.substr(st, pos - st));
}

size_t FindMatchingBraceR(std::string_view s, size_t lb) noexcept {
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

size_t FindMatchingParenR(std::string_view s, size_t lp) noexcept {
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

std::string CollapseWsR(std::string_view s) {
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

bool ParseIntR(std::string_view s, int64_t& out) noexcept {
  s = TrimR(s);
  if (s.empty()) {
    return false;
  }
  // Handle simple SV sized decimal/hex literals like `16'd64` or `8'h1f` or plain decimal.
  if (const size_t q = s.find('\''); q != std::string_view::npos && q + 2 <= s.size()) {
    const char base = static_cast<char>(std::tolower(static_cast<unsigned char>(s[q + 1])));
    const std::string_view digits = s.substr(q + 2);
    if (digits.empty()) {
      return false;
    }
    int64_t v = 0;
    const int64_t rad = (base == 'h') ? 16 : ((base == 'b') ? 2 : 10);
    for (const char c : digits) {
      if (c == '_') {
        continue;
      }
      int d = -1;
      if (c >= '0' && c <= '9') {
        d = c - '0';
      } else if (rad == 16 && c >= 'a' && c <= 'f') {
        d = 10 + (c - 'a');
      } else if (rad == 16 && c >= 'A' && c <= 'F') {
        d = 10 + (c - 'A');
      } else {
        return false;
      }
      v = (v * rad) + d;
    }
    out = v;
    return true;
  }
  int64_t v = 0;
  for (const char c : s) {
    if (c == '_') {
      continue;
    }
    if (std::isdigit(static_cast<unsigned char>(c)) == 0) {
      return false;
    }
    v = (v * 10) + (c - '0');
  }
  out = v;
  return true;
}

struct RndClassInfo {
  std::string name;
  std::string base;
  size_t start = 0;
  size_t end = 0;
};

struct RndFieldInfo {
  std::string name;
  std::string type_name;
  bool is_rand = false;
  bool is_randc = false;
  uint32_t bit_width = 0;
  bool is_dyn_array = false;
  bool is_queue = false;
  int64_t fixed_unpacked_len = -1;
  uint32_t line = 1;
  uint32_t col = 1;
};

struct ConstraintBlockInfo {
  std::string name;
  bool is_static = false;
  size_t start = 0;
  size_t body_start = 0;
  size_t body_end = 0;
};

std::vector<RndClassInfo> ScanRndClasses(std::string_view masked) {
  std::vector<RndClassInfo> out;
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
    RndClassInfo c;
    c.name = ReadIdentR(masked, pos + 5);
    c.start = pos;
    c.end = endc;
    const std::string_view hdr = masked.substr(pos, semi - pos);
    if (const size_t ex = FindWord(hdr, "extends"); ex != std::string_view::npos) {
      c.base = ReadIdentR(hdr, ex + 7);
    }
    out.push_back(std::move(c));
    pos = endc + 8;
  }
  return out;
}

std::vector<ConstraintBlockInfo> ScanConstraints(std::string_view cbody) {
  std::vector<ConstraintBlockInfo> out;
  size_t pos = 0;
  while ((pos = FindWord(cbody, "constraint", pos)) != std::string_view::npos) {
    const size_t ls = cbody.rfind('\n', pos);
    const std::string_view pre = cbody.substr(ls == std::string_view::npos ? 0 : ls + 1,
                                              pos - (ls == std::string_view::npos ? 0 : ls + 1));
    const size_t lb = cbody.find('{', pos + 10);
    const size_t semi = cbody.find(';', pos + 10);
    if (lb == std::string_view::npos || (semi != std::string_view::npos && semi < lb)) {
      pos += 10;
      continue;
    }
    const size_t rb = FindMatchingBraceR(cbody, lb);
    if (rb == std::string_view::npos) {
      break;
    }
    ConstraintBlockInfo cb;
    cb.name = ReadIdentR(cbody, pos + 10);
    cb.is_static = (FindWord(pre, "static") != std::string_view::npos);
    cb.start = pos;
    cb.body_start = lb + 1;
    cb.body_end = rb;
    out.push_back(std::move(cb));
    pos = rb + 1;
  }
  return out;
}

std::vector<RndFieldInfo> ScanRndFields(std::string_view cbody, size_t base_off,
                                        const LintContext& ctx) {
  std::vector<RndFieldInfo> out;
  const auto lines = SplitLinesWithOffsets(cbody);
  int depth = 0;
  for (const auto& [ln, off] : lines) {
    const std::string_view t = TrimR(ln);
    if (FindWord(t, "function") != std::string_view::npos ||
        FindWord(t, "task") != std::string_view::npos ||
        FindWord(t, "constraint") != std::string_view::npos ||
        FindWord(t, "covergroup") != std::string_view::npos) {
      ++depth;
    }
    if (FindWord(t, "endfunction") != std::string_view::npos ||
        FindWord(t, "endtask") != std::string_view::npos ||
        FindWord(t, "endgroup") != std::string_view::npos ||
        (depth > 0 && t.find('}') != std::string_view::npos)) {
      if (depth > 0) {
        --depth;
      }
      continue;
    }
    if (depth > 0 || t.empty() || !t.ends_with(';') || t.starts_with("class ") ||
        t.starts_with("localparam ") || t.starts_with("parameter ") || t.starts_with("typedef ") ||
        t.starts_with('`')) {
      continue;
    }
    RndFieldInfo f;
    f.is_randc = (FindWord(t, "randc") != std::string_view::npos);
    f.is_rand = f.is_randc || (FindWord(t, "rand") != std::string_view::npos);
    // Find identifier before `;` or `[` (unpacked) or `=`.
    std::string_view decl = t.substr(0, t.size() - 1);
    if (const size_t eq = decl.find('='); eq != std::string_view::npos) {
      decl = TrimR(decl.substr(0, eq));
    }
    // Check trailing unpacked dimension `[...]`.
    if (decl.ends_with(']')) {
      const size_t ulb = decl.rfind('[');
      if (ulb != std::string_view::npos) {
        const std::string_view udim = TrimR(decl.substr(ulb + 1, decl.size() - ulb - 2));
        if (udim.empty()) {
          f.is_dyn_array = true;
        } else if (udim == "$") {
          f.is_queue = true;
        } else {
          int64_t n = 0;
          if (ParseIntR(udim, n)) {
            f.fixed_unpacked_len = n;
          }
        }
        decl = TrimR(decl.substr(0, ulb));
      }
    }
    // Extract variable name from tail of `decl`.
    size_t e = decl.size();
    while (e > 0 && IsIdentChar(decl[e - 1])) {
      --e;
    }
    f.name = std::string(decl.substr(e));
    if (f.name.empty()) {
      continue;
    }
    const std::string_view ty_part = TrimR(decl.substr(0, e));
    // Extract packed width if `[msb:lsb]` appears in type part.
    if (const size_t plb = ty_part.find('['); plb != std::string_view::npos) {
      if (const size_t prb = ty_part.find(']', plb); prb != std::string_view::npos) {
        const std::string_view rng = ty_part.substr(plb + 1, prb - plb - 1);
        if (const size_t col = rng.find(':'); col != std::string_view::npos) {
          int64_t msb = 0;
          int64_t lsb = 0;
          if (ParseIntR(rng.substr(0, col), msb) && ParseIntR(rng.substr(col + 1), lsb)) {
            f.bit_width = static_cast<uint32_t>(std::abs(msb - lsb) + 1);
          }
        }
      }
    } else if (FindWord(ty_part, "bit") != std::string_view::npos ||
               FindWord(ty_part, "logic") != std::string_view::npos) {
      f.bit_width = 1u;
    } else if (FindWord(ty_part, "byte") != std::string_view::npos) {
      f.bit_width = 8u;
    } else if (FindWord(ty_part, "int") != std::string_view::npos) {
      f.bit_width = 32u;
    }
    // Extract base type name (last word of `ty_part` before `[`).
    const std::string_view before_br = (ty_part.find('[') != std::string_view::npos)
                                           ? TrimR(ty_part.substr(0, ty_part.find('[')))
                                           : ty_part;
    size_t te = before_br.size();
    while (te > 0 && IsIdentChar(before_br[te - 1])) {
      --te;
    }
    f.type_name = std::string(before_br.substr(te));
    const auto [fln, fcol] = ctx.LineCol(base_off + off);
    f.line = fln;
    f.col = fcol;
    out.push_back(std::move(f));
  }
  return out;
}

}  // namespace

void RunRandomizationRules(LintContext& ctx) {
  const std::string masked_buf = MaskComments(ctx.content, /*mask_strings=*/true);
  const std::string_view masked = masked_buf;
  const auto classes = ScanRndClasses(masked);

  std::unordered_set<std::string> all_class_names;
  std::unordered_set<std::string> extended_bases;
  std::unordered_map<std::string, RndClassInfo> cls_by_name;
  for (const auto& c : classes) {
    all_class_names.insert(c.name);
    cls_by_name[c.name] = c;
    if (!c.base.empty()) {
      extended_bases.insert(c.base);
    }
  }

  // Pre-scan fields, constraints, soft variables, and constraint co-occurrence per class.
  std::unordered_map<std::string, std::vector<RndFieldInfo>> fields_by_cls;
  std::unordered_map<std::string, std::vector<ConstraintBlockInfo>> cbs_by_cls;
  std::unordered_map<std::string, std::unordered_set<std::string>> soft_vars_by_cls;
  std::unordered_map<std::string, std::unordered_map<std::string, std::unordered_set<std::string>>>
      cooccur_by_cls;

  for (const auto& c : classes) {
    const std::string_view cbody = masked.substr(c.start, c.end - c.start);
    fields_by_cls[c.name] = ScanRndFields(cbody, c.start, ctx);
    cbs_by_cls[c.name] = ScanConstraints(cbody);
  }

  // Build soft-var sets and co-occurrence edges per class (including inherited fields).
  for (const auto& c : classes) {
    const std::string_view cbody = masked.substr(c.start, c.end - c.start);
    std::unordered_set<std::string> all_rand_fields;
    {
      std::string cur = c.name;
      std::unordered_set<std::string> vis;
      while (!cur.empty() && vis.insert(cur).second) {
        for (const auto& f : fields_by_cls[cur]) {
          if (f.is_rand) {
            all_rand_fields.insert(f.name);
          }
        }
        auto it = cls_by_name.find(cur);
        cur = (it != cls_by_name.end()) ? it->second.base : "";
      }
    }
    for (const auto& cb : cbs_by_cls[c.name]) {
      const std::string_view b = cbody.substr(cb.body_start, cb.body_end - cb.body_start);
      // Track `soft <var>` declarations (skip `disable soft <var>`).
      size_t sp = 0;
      while ((sp = FindWord(b, "soft", sp)) != std::string_view::npos) {
        const size_t ls = b.rfind('\n', sp);
        const std::string_view pre =
            TrimR(b.substr(ls == std::string_view::npos ? 0 : ls + 1,
                           sp - (ls == std::string_view::npos ? 0 : ls + 1)));
        if (!pre.ends_with("disable")) {
          const std::string v = ReadIdentR(b, sp + 4);
          if (!v.empty()) {
            soft_vars_by_cls[c.name].insert(v);
          }
        }
        sp += 4;
      }
      // Co-occurrence across statements (excluding `solve ... before ...`).
      // Split at `;` or statement level — handle `if (...) stmt else stmt` by scanning lines/whole
      // non-solve blocks!
      std::vector<std::string> stmts;
      size_t s0 = 0;
      while (s0 < b.size()) {
        const size_t semi = b.find(';', s0);
        const std::string_view seg =
            TrimAllR(semi == std::string_view::npos ? b.substr(s0) : b.substr(s0, semi - s0));
        if (!seg.empty() && FindWord(seg, "solve") == std::string_view::npos) {
          stmts.emplace_back(seg);
        }
        if (semi == std::string_view::npos) {
          break;
        }
        s0 = semi + 1;
      }
      // Also link variables across `if (...) ... else ...` in the same constraint block.
      if (FindWord(b, "if") != std::string_view::npos) {
        stmts.emplace_back(b);
      }
      for (const std::string& st : stmts) {
        if (FindWord(st, "solve") != std::string_view::npos) {
          continue;
        }
        std::vector<std::string> hit;
        for (const std::string& rf : all_rand_fields) {
          if (FindWord(st, rf) != std::string_view::npos) {
            hit.push_back(rf);
          }
        }
        for (size_t i = 0; i < hit.size(); ++i) {
          for (size_t j = i + 1; j < hit.size(); ++j) {
            cooccur_by_cls[c.name][hit[i]].insert(hit[j]);
            cooccur_by_cls[c.name][hit[j]].insert(hit[i]);
          }
        }
      }
    }
  }

  // Per-class checks.
  for (const auto& c : classes) {
    const std::string_view cbody = masked.substr(c.start, c.end - c.start);
    const auto& fields = fields_by_cls[c.name];
    const auto& cbs = cbs_by_cls[c.name];

    // SVL-RND-002: `$urandom` / `$urandom_range` / `$random` inside class.
    if (ctx.Enabled("SVL-RND-002")) {
      for (const std::string_view fn : {"$urandom_range", "$urandom", "$random"}) {
        if (const size_t hit = cbody.find(fn); hit != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + hit);
          ctx.Emit(
              "SVL-RND-002", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(fn.size()),
              sv::Format("global RNG call '{}' inside class breaks per-object seed stability", fn));
          break;
        }
      }
    }

    // SVL-RND-037: `.srandom(<literal>)` inside non-`uvm_test` class.
    if (ctx.Enabled("SVL-RND-037") && c.base != "uvm_test") {
      size_t sp = 0;
      while ((sp = cbody.find(".srandom(", sp)) != std::string_view::npos) {
        const size_t lp = sp + 8;
        const size_t rp = FindMatchingParenR(cbody, lp);
        if (rp != std::string_view::npos) {
          int64_t lit = 0;
          if (ParseIntR(cbody.substr(lp + 1, rp - lp - 1), lit)) {
            const auto [ln, col] = ctx.LineCol(c.start + sp);
            ctx.Emit("SVL-RND-037", LintSeverity::kWarning, ln, col, 8,
                     "hardcoded literal seed in srandom() defeats regression seed diversity");
          }
        }
        sp += 9;
      }
    }

    // SVL-RND-012: `.rand_mode(0)` without matching `.rand_mode(1)` in class (skip pre_randomize
    // conditional guards).
    if (ctx.Enabled("SVL-RND-012")) {
      if (const size_t rm0 = cbody.find(".rand_mode(0)");
          rm0 != std::string_view::npos && cbody.find(".rand_mode(1)") == std::string_view::npos &&
          FindWord(cbody, "pre_randomize") == std::string_view::npos &&
          FindWord(cbody, "post_randomize") == std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(c.start + rm0);
        ctx.Emit("SVL-RND-012", LintSeverity::kWarning, ln, col, 13,
                 "rand_mode(0) called without restoring rand_mode(1)");
      }
    }

    // SVL-RND-017: `.randomize(` inside `function new(`.
    if (ctx.Enabled("SVL-RND-017")) {
      if (const size_t fn = FindWord(cbody, "function"); fn != std::string_view::npos) {
        size_t p = fn;
        while ((p = FindWord(cbody, "function", p)) != std::string_view::npos) {
          const size_t semi = cbody.find(';', p);
          const size_t en = FindWord(cbody, "endfunction", p + 8);
          if (semi == std::string_view::npos || en == std::string_view::npos) {
            break;
          }
          if (FindWord(cbody.substr(p, semi - p), "new") != std::string_view::npos) {
            const std::string_view nbody = cbody.substr(semi + 1, en - semi - 1);
            if (const size_t rh = nbody.find(".randomize("); rh != std::string_view::npos) {
              const auto [ln, col] = ctx.LineCol(c.start + semi + 1 + rh);
              ctx.Emit("SVL-RND-017", LintSeverity::kWarning, ln, col, 11,
                       "calling randomize() inside constructor breaks derived-class constraints");
            }
          }
          p = en + 11;
        }
      }
    }

    // SVL-RND-035: mutating `.rand_mode(0/1)` inside `post_randomize()`.
    if (ctx.Enabled("SVL-RND-035")) {
      if (const size_t pr = FindWord(cbody, "post_randomize"); pr != std::string_view::npos) {
        const size_t semi = cbody.find(';', pr);
        const size_t en = FindWord(cbody, "endfunction", pr);
        if (semi != std::string_view::npos && en != std::string_view::npos) {
          const std::string_view pbody = cbody.substr(semi + 1, en - semi - 1);
          size_t rp = 0;
          while ((rp = pbody.find(".rand_mode(", rp)) != std::string_view::npos) {
            const size_t close = FindMatchingParenR(pbody, rp + 10);
            if (close != std::string_view::npos &&
                !TrimR(pbody.substr(rp + 11, close - rp - 11)).empty()) {
              const auto [ln, col] = ctx.LineCol(c.start + semi + 1 + rp);
              ctx.Emit("SVL-RND-035", LintSeverity::kWarning, ln, col, 11,
                       "mutating rand_mode() inside post_randomize(); configure in pre_randomize");
            }
            rp += 11;
          }
        }
      }
    }

    // Field-level checks: SVL-RND-006 (wide randc >= 16 bits), SVL-RND-016 (narrow randc <= 2
    // bits), SVL-RND-019 (randc on dynamic/queue), SVL-RND-022 (unallocated rand object array).
    for (const auto& f : fields) {
      if (f.is_randc) {
        if (ctx.Enabled("SVL-RND-019") && (f.is_dyn_array || f.is_queue)) {
          ctx.Emit(
              "SVL-RND-019", LintSeverity::kError, f.line, f.col,
              static_cast<uint32_t>(f.name.size()),
              sv::Format("randc on dynamic array/queue '{}' is illegal or unsupported", f.name));
        } else if (ctx.Enabled("SVL-RND-006") && f.bit_width >= 16u) {
          ctx.Emit("SVL-RND-006", LintSeverity::kError, f.line, f.col,
                   static_cast<uint32_t>(f.name.size()),
                   sv::Format("randc on {}-bit field '{}' causes permutation memory explosion",
                              f.bit_width, f.name));
        } else if (ctx.Enabled("SVL-RND-016") && f.bit_width >= 1u && f.bit_width <= 2u) {
          ctx.Emit("SVL-RND-016", LintSeverity::kWarning, f.line, f.col,
                   static_cast<uint32_t>(f.name.size()),
                   sv::Format("randc on {}-bit field '{}' has trivially small permutation space",
                              f.bit_width, f.name));
        }
      }
      if (ctx.Enabled("SVL-RND-022") && f.is_rand && f.is_dyn_array &&
          all_class_names.contains(f.type_name)) {
        // Check for indexed element allocation `arr[idx] = ...` (not the `arr[]` declaration).
        bool allocated = false;
        const std::string prefix = f.name + "[";
        size_t ap = 0;
        while ((ap = cbody.find(prefix, ap)) != std::string_view::npos) {
          const size_t after = ap + prefix.size();
          if (after < cbody.size() && cbody[after] != ']') {
            allocated = true;
            break;
          }
          ap = after;
        }
        if (!allocated) {
          ctx.Emit("SVL-RND-022", LintSeverity::kError, f.line, f.col,
                   static_cast<uint32_t>(f.name.size()),
                   sv::Format("rand object array '{}' elements are never allocated before "
                              "randomize()",
                              f.name));
        }
      }
    }

    // Collect combined constraint text for class `c` and impure method names.
    std::string all_c_text;
    for (const auto& cb : cbs) {
      all_c_text += cbody.substr(cb.body_start, cb.body_end - cb.body_start);
      all_c_text.push_back('\n');
    }

    // SVL-RND-014: unconstrained `rand` variable when class has constraints.
    if (ctx.Enabled("SVL-RND-014") && !cbs.empty()) {
      for (const auto& f : fields) {
        if (f.is_rand && !f.is_randc && FindWord(all_c_text, f.name) == std::string_view::npos) {
          ctx.Emit("SVL-RND-014", LintSeverity::kInfo, f.line, f.col,
                   static_cast<uint32_t>(f.name.size()),
                   sv::Format("rand field '{}' is never referenced in any constraint", f.name));
        }
      }
    }

    // SVL-RND-005: non-rand field constrained in class constraint block.
    if (ctx.Enabled("SVL-RND-005") && !cbs.empty()) {
      for (const auto& f : fields) {
        if (!f.is_rand && (all_c_text.find(f.name + " inside") != std::string_view::npos ||
                           all_c_text.find(f.name + " ==") != std::string_view::npos ||
                           all_c_text.find(f.name + " <") != std::string_view::npos ||
                           all_c_text.find(f.name + " >") != std::string_view::npos)) {
          ctx.Emit("SVL-RND-005", LintSeverity::kError, f.line, f.col,
                   static_cast<uint32_t>(f.name.size()),
                   sv::Format("non-rand field '{}' is constrained as if randomizable", f.name));
        }
      }
    }

    // Collect impure methods in class `c` for SVL-RND-021.
    std::unordered_set<std::string> impure_methods;
    if (ctx.Enabled("SVL-RND-021")) {
      size_t fp = 0;
      while ((fp = FindWord(cbody, "function", fp)) != std::string_view::npos) {
        const size_t semi = cbody.find(';', fp);
        const size_t en = FindWord(cbody, "endfunction", fp + 8);
        if (semi == std::string_view::npos || en == std::string_view::npos) {
          break;
        }
        const size_t lp = cbody.find('(', fp);
        if (lp != std::string_view::npos && lp < semi) {
          size_t e = lp;
          while (e > 0 && !IsIdentChar(cbody[e - 1])) {
            --e;
          }
          size_t b = e;
          while (b > 0 && IsIdentChar(cbody[b - 1])) {
            --b;
          }
          const std::string mname(cbody.substr(b, e - b));
          const std::string_view mb = cbody.substr(semi + 1, en - semi - 1);
          if (mb.find("$display") != std::string_view::npos ||
              mb.find("$write") != std::string_view::npos ||
              mb.find("$info") != std::string_view::npos ||
              mb.find("$error") != std::string_view::npos) {
            impure_methods.insert(mname);
          }
        }
        fp = en + 11;
      }
    }

    // Track `solve a before b` edges, relational `<`/`<=` graph, soft vs hard vars per class.
    std::map<std::string, std::set<std::string>> solve_adj;
    struct RelEdge {
      std::string to;
      bool strict = false;
    };
    std::map<std::string, std::vector<RelEdge>> rel_adj;
    std::unordered_map<std::string, uint32_t> soft_count_here;
    std::unordered_set<std::string> hard_vars_here;

    // Collect inherited soft vars (from base classes) for SVL-RND-026 and SVL-RND-033.
    std::unordered_set<std::string> inherited_soft;
    {
      std::string cur = c.base;
      std::unordered_set<std::string> vis;
      while (!cur.empty() && vis.insert(cur).second) {
        for (const auto& sv : soft_vars_by_cls[cur]) {
          inherited_soft.insert(sv);
        }
        auto it = cls_by_name.find(cur);
        cur = (it != cls_by_name.end()) ? it->second.base : "";
      }
    }

    const bool is_extended_base = extended_bases.contains(c.name);

    for (const auto& cb : cbs) {
      const std::string_view b = cbody.substr(cb.body_start, cb.body_end - cb.body_start);
      const auto [cb_ln, cb_col] = ctx.LineCol(c.start + cb.start);

      // SVL-RND-008: static constraint.
      if (ctx.Enabled("SVL-RND-008") && cb.is_static) {
        const size_t ls = cbody.rfind('\n', cb.start);
        const size_t lstart = (ls == std::string_view::npos) ? 0 : ls + 1;
        const std::string_view pre = cbody.substr(lstart, cb.start - lstart);
        std::optional<LintFix> fix;
        if (const size_t sp = FindWord(pre, "static"); sp != std::string_view::npos) {
          size_t del_end = sp + 6;
          while (del_end < pre.size() && (pre[del_end] == ' ' || pre[del_end] == '\t')) {
            ++del_end;
          }
          fix = MakeFix("Remove 'static' keyword to make constraint instance-specific",
                        c.start + lstart + sp, del_end - sp, "", FixSafety::kUnsafe);
        }
        ctx.Emit("SVL-RND-008", LintSeverity::kWarning, cb_ln, cb_col, 10,
                 sv::Format("static constraint '{}' shares constraint_mode across all instances",
                            cb.name),
                 std::move(fix));
      }

      // SVL-RND-007: non-invertible `%` or `/` in constraint (exclude `:/` in `dist`).
      if (ctx.Enabled("SVL-RND-007")) {
        for (size_t k = 0; k < b.size(); ++k) {
          if (b[k] == '%' || (b[k] == '/' && (k == 0 || b[k - 1] != ':'))) {
            const auto [ln, col] = ctx.LineCol(c.start + cb.body_start + k);
            ctx.Emit("SVL-RND-007", LintSeverity::kWarning, ln, col, 1,
                     "non-invertible arithmetic operator ('%' or '/') inside constraint slows "
                     "solver");
            break;
          }
        }
      }

      // SVL-RND-021: constraint calls impure method.
      if (ctx.Enabled("SVL-RND-021")) {
        for (const std::string& im : impure_methods) {
          if (const size_t hit = b.find(im + "("); hit != std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(c.start + cb.body_start + hit);
            ctx.Emit("SVL-RND-021", LintSeverity::kError, ln, col, static_cast<uint32_t>(im.size()),
                     sv::Format("constraint calls non-pure function '{}()' with side effects", im));
          }
        }
      }

      // SVL-RND-032: `foreach (arr[i])` over rand dynamic array without `arr.size()` constraint.
      if (ctx.Enabled("SVL-RND-032")) {
        size_t fp = 0;
        while ((fp = FindWord(b, "foreach", fp)) != std::string_view::npos) {
          const size_t lp = b.find('(', fp);
          const size_t lb =
              (lp != std::string_view::npos) ? b.find('[', lp) : std::string_view::npos;
          if (lp != std::string_view::npos && lb != std::string_view::npos && lb < fp + 40) {
            const std::string arr = std::string(TrimR(b.substr(lp + 1, lb - lp - 1)));
            for (const auto& f : fields) {
              if (f.name == arr && f.is_rand && f.is_dyn_array &&
                  all_c_text.find(arr + ".size()") == std::string_view::npos) {
                const auto [ln, col] = ctx.LineCol(c.start + cb.body_start + fp);
                ctx.Emit("SVL-RND-032", LintSeverity::kWarning, ln, col, 7,
                         sv::Format("foreach constraint over dynamic array '{}' without .size() "
                                    "constraint",
                                    arr));
              }
            }
          }
          fp += 7;
        }
      }

      // SVL-RND-034: pigeonhole `unique { arr };` on fixed-size rand array where len > 2^width.
      if (ctx.Enabled("SVL-RND-034")) {
        size_t up = 0;
        while ((up = FindWord(b, "unique", up)) != std::string_view::npos) {
          const size_t lb = b.find('{', up);
          const size_t rb =
              (lb != std::string_view::npos) ? b.find('}', lb) : std::string_view::npos;
          if (lb != std::string_view::npos && rb != std::string_view::npos) {
            const std::string arr = std::string(TrimR(b.substr(lb + 1, rb - lb - 1)));
            for (const auto& f : fields) {
              if (f.name == arr && f.fixed_unpacked_len > 0 && f.bit_width > 0 &&
                  f.bit_width < 30u) {
                const auto domain = static_cast<int64_t>(1ULL << f.bit_width);
                if (f.fixed_unpacked_len > domain) {
                  const auto [ln, col] = ctx.LineCol(c.start + cb.body_start + up);
                  ctx.Emit("SVL-RND-034", LintSeverity::kError, ln, col, 6,
                           sv::Format("pigeonhole unsat: unique {{{}}} requires {} values from "
                                      "{}-bit domain ({})",
                                      arr, f.fixed_unpacked_len, f.bit_width, domain));
                }
              }
            }
          }
          up += 6;
        }
      }

      // Per-statement scan inside constraint block `cb`.
      std::unordered_set<std::string> seen_stmts;
      size_t s0 = 0;
      while (s0 < b.size()) {
        const size_t semi = b.find(';', s0);
        if (semi == std::string_view::npos) {
          break;
        }
        const std::string_view st = TrimAllR(b.substr(s0, semi - s0));
        const auto [sln, scol] = ctx.LineCol(c.start + cb.body_start + s0);
        if (!st.empty()) {
          // SVL-RND-010: duplicate constraint expression in same block.
          if (ctx.Enabled("SVL-RND-010")) {
            const std::string norm = CollapseWsR(st);
            if (!seen_stmts.insert(norm).second) {
              ctx.Emit("SVL-RND-010", LintSeverity::kWarning, sln, scol, 6,
                       sv::Format("duplicate constraint expression '{}'", norm),
                       MakeFix(sv::Format("Remove duplicate constraint expression '{}'", norm),
                               c.start + cb.body_start + s0, semi + 1 - s0, "", FixSafety::kSafe));
            }
          }

          // SVL-RND-033: `disable soft <var>` without matching soft constraint in hierarchy.
          if (st.starts_with("disable ") && FindWord(st, "soft") != std::string_view::npos) {
            const size_t sp = FindWord(st, "soft");
            const std::string v = ReadIdentR(st, sp + 4);
            if (ctx.Enabled("SVL-RND-033") && !v.empty() && !inherited_soft.contains(v) &&
                !soft_vars_by_cls[c.name].contains(v)) {
              ctx.Emit("SVL-RND-033", LintSeverity::kWarning, sln, scol, 12,
                       sv::Format("'disable soft {}' targets variable with no soft constraint in "
                                  "hierarchy",
                                  v));
            }
          } else if (st.starts_with("soft ")) {
            const std::string v = ReadIdentR(st, 5);
            if (!v.empty()) {
              ++soft_count_here[v];
              if (ctx.Enabled("SVL-RND-026") &&
                  (soft_count_here[v] >= 2u || inherited_soft.contains(v))) {
                ctx.Emit(
                    "SVL-RND-026", LintSeverity::kWarning, sln, scol, 4,
                    sv::Format("soft constraint on '{}' shadows an earlier soft constraint", v));
              }
            }
          } else if (st.starts_with("solve ")) {
            // `solve a before b`
            const size_t bf = FindWord(st, "before");
            if (bf != std::string_view::npos) {
              const std::string lhs = ReadIdentR(st, 6);
              const std::string rhs = ReadIdentR(st, bf + 6);
              if (!lhs.empty() && !rhs.empty()) {
                solve_adj[lhs].insert(rhs);
                // SVL-RND-025: check whether `lhs` and `rhs` are connected in co-occurrence graph
                // across `c` and its ancestors.
                if (ctx.Enabled("SVL-RND-025")) {
                  std::unordered_map<std::string, std::unordered_set<std::string>> merged;
                  std::string cur = c.name;
                  std::unordered_set<std::string> cvis;
                  while (!cur.empty() && cvis.insert(cur).second) {
                    for (const auto& [k, nbrs] : cooccur_by_cls[cur]) {
                      merged[k].insert(nbrs.begin(), nbrs.end());
                    }
                    auto it = cls_by_name.find(cur);
                    cur = (it != cls_by_name.end()) ? it->second.base : "";
                  }
                  std::queue<std::string> q;
                  std::unordered_set<std::string> seen_v;
                  q.push(lhs);
                  seen_v.insert(lhs);
                  bool connected = false;
                  while (!q.empty()) {
                    const std::string u = q.front();
                    q.pop();
                    if (u == rhs) {
                      connected = true;
                      break;
                    }
                    for (const std::string& nb : merged[u]) {
                      if (seen_v.insert(nb).second) {
                        q.push(nb);
                      }
                    }
                  }
                  if (!connected) {
                    ctx.Emit(
                        "SVL-RND-025", LintSeverity::kWarning, sln, scol, 5,
                        sv::Format("'solve {} before {}' orders unrelated variables", lhs, rhs));
                  }
                }
              }
            }
          } else {
            // Hard constraint statement: track hard constrained var for SVL-RND-036 and
            // SVL-RND-030.
            const std::string head_v = ReadIdentR(st, 0);
            if (!head_v.empty()) {
              for (const auto& f : fields) {
                if (f.name == head_v && f.is_rand) {
                  hard_vars_here.insert(head_v);
                  // SVL-RND-030: hardcoded literal bound in an extended base class (non-soft,
                  // non-randc).
                  if (ctx.Enabled("SVL-RND-030") && is_extended_base && !f.is_randc) {
                    const std::string_view rest = TrimR(st.substr(head_v.size()));
                    bool has_lit_bound = false;
                    if (rest.starts_with("<=") || rest.starts_with('<') || rest.starts_with(">=") ||
                        rest.starts_with('>')) {
                      const size_t op_len =
                          (rest.starts_with("<=") || rest.starts_with(">=")) ? 2u : 1u;
                      int64_t val = 0;
                      if (ParseIntR(rest.substr(op_len), val)) {
                        has_lit_bound = true;
                      }
                    } else if (rest.starts_with("inside")) {
                      if (const size_t lb = rest.find('['); lb != std::string_view::npos) {
                        if (const size_t col = rest.find(':', lb); col != std::string_view::npos) {
                          int64_t v = 0;
                          if (ParseIntR(rest.substr(lb + 1, col - lb - 1), v)) {
                            has_lit_bound = true;
                          }
                        }
                      }
                    }
                    if (has_lit_bound) {
                      ctx.Emit("SVL-RND-030", LintSeverity::kWarning, sln, scol,
                               static_cast<uint32_t>(head_v.size()),
                               sv::Format("hardcoded literal bound on '{}' in extended base class "
                                          "'{}'; use soft constraint or parameter",
                                          head_v, c.name));
                    }
                  }
                }
              }
            }

            // SVL-RND-018: multi-bit bare variable on LHS of `->` implication.
            if (ctx.Enabled("SVL-RND-018")) {
              if (const size_t arr = st.find("->"); arr != std::string_view::npos) {
                const std::string lhs = std::string(TrimR(st.substr(0, arr)));
                for (const auto& f : fields) {
                  if (f.name == lhs && f.bit_width > 1u) {
                    ctx.Emit("SVL-RND-018", LintSeverity::kWarning, sln, scol,
                             static_cast<uint32_t>(lhs.size()),
                             sv::Format("multi-bit {}-bit variable '{}' used as boolean antecedent "
                                        "in implication '->'",
                                        f.bit_width, lhs));
                  }
                }
              }
            }

            // SVL-RND-020: inverted numeric range `[hi:lo]` inside `inside { ... }`.
            if (ctx.Enabled("SVL-RND-020") && FindWord(st, "inside") != std::string_view::npos) {
              size_t lb = 0;
              while ((lb = st.find('[', lb)) != std::string_view::npos) {
                const size_t rb = st.find(']', lb);
                if (rb == std::string_view::npos) {
                  break;
                }
                const std::string_view rng = st.substr(lb + 1, rb - lb - 1);
                if (const size_t col = rng.find(':'); col != std::string_view::npos) {
                  int64_t lo = 0;
                  int64_t hi = 0;
                  if (ParseIntR(rng.substr(0, col), lo) && ParseIntR(rng.substr(col + 1), hi) &&
                      lo > hi) {
                    ctx.Emit(
                        "SVL-RND-020", LintSeverity::kError, sln, scol, 6,
                        sv::Format("inverted inside range [{}:{}] (low > high) is always empty", lo,
                                   hi));
                  }
                }
                lb = rb + 1;
              }
            }

            // SVL-RND-011 (all-zero dist weights) & SVL-RND-024 (wide range `:=` mixed with
            // singletons).
            if (FindWord(st, "dist") != std::string_view::npos) {
              const size_t lb = st.find('{');
              const size_t rb =
                  (lb != std::string_view::npos) ? st.find('}', lb) : std::string_view::npos;
              if (lb != std::string_view::npos && rb != std::string_view::npos) {
                const std::string_view body_d = st.substr(lb + 1, rb - lb - 1);
                bool any_weight = false;
                bool any_nonzero = false;
                bool has_singleton = false;
                bool has_wide_coloneq = false;
                size_t dp = 0;
                while (dp < body_d.size()) {
                  const size_t cm = body_d.find(',', dp);
                  const std::string_view seg =
                      TrimR(cm == std::string_view::npos ? body_d.substr(dp)
                                                         : body_d.substr(dp, cm - dp));
                  const size_t ce = seg.find(":=");
                  const size_t cs = seg.find(":/");
                  const size_t op = std::min(ce, cs);
                  if (op != std::string_view::npos) {
                    any_weight = true;
                    int64_t w = 0;
                    if (!ParseIntR(seg.substr(op + 2), w) || w != 0) {
                      any_nonzero = true;
                    }
                    const std::string_view item = TrimR(seg.substr(0, op));
                    if (item.starts_with('[') && item.ends_with(']')) {
                      if (op == ce) {  // `:=` on a range
                        const std::string_view rng = item.substr(1, item.size() - 2);
                        if (const size_t col = rng.find(':'); col != std::string_view::npos) {
                          int64_t lo = 0;
                          int64_t hi = 0;
                          if (ParseIntR(rng.substr(0, col), lo) &&
                              ParseIntR(rng.substr(col + 1), hi)) {
                            if ((hi - lo + 1) > 16) {
                              has_wide_coloneq = true;
                            }
                          } else {
                            // Symbolic upper bound (e.g. `[2:MAX_LEN] := 1`) -> treat as wide!
                            has_wide_coloneq = true;
                          }
                        }
                      }
                    } else if (!item.empty()) {
                      has_singleton = true;
                    }
                  }
                  if (cm == std::string_view::npos) {
                    break;
                  }
                  dp = cm + 1;
                }
                if (ctx.Enabled("SVL-RND-011") && any_weight && !any_nonzero) {
                  ctx.Emit("SVL-RND-011", LintSeverity::kError, sln, scol, 4,
                           "dist constraint has all-zero weights");
                }
                if (ctx.Enabled("SVL-RND-024") && has_singleton && has_wide_coloneq) {
                  ctx.Emit("SVL-RND-024", LintSeverity::kWarning, sln, scol, 4,
                           "dist mixes singleton ':=' with wide range ':='; use ':/' to divide "
                           "weight over range");
                }
              }
            }

            // Collect relational `<` / `<=` / `>` / `>=` edges for SVL-RND-031.
            if (ctx.Enabled("SVL-RND-031")) {
              auto add_rel = [&](std::string_view op, bool strict, bool flip) {
                const size_t p = st.find(op);
                if (p == std::string_view::npos) {
                  return false;
                }
                // Avoid matching `<` inside `<=` or `>` inside `>=` or `->`.
                if (op.size() == 1 &&
                    ((p + 1 < st.size() && st[p + 1] == '=') || (p > 0 && st[p - 1] == '-'))) {
                  return false;
                }
                const std::string a = std::string(TrimR(st.substr(0, p)));
                const std::string b_var = std::string(TrimR(st.substr(p + op.size())));
                if (!a.empty() && !b_var.empty() && std::ranges::all_of(a, IsIdentChar) &&
                    std::ranges::all_of(b_var, IsIdentChar) &&
                    std::isdigit(static_cast<unsigned char>(a[0])) == 0 &&
                    std::isdigit(static_cast<unsigned char>(b_var[0])) == 0) {
                  if (!flip) {
                    rel_adj[a].push_back(RelEdge{.to = b_var, .strict = strict});
                  } else {
                    rel_adj[b_var].push_back(RelEdge{.to = a, .strict = strict});
                  }
                  return true;
                }
                return false;
              };
              if (!add_rel("<=", false, false) && !add_rel(">=", false, true) &&
                  !add_rel("<", true, false)) {
                add_rel(">", true, true);
              }
            }
          }
        }
        s0 = semi + 1;
      }
    }

    // SVL-RND-036: soft + hard constraint on same variable within the SAME class.
    if (ctx.Enabled("SVL-RND-036")) {
      for (const auto& [v, cnt] : soft_count_here) {
        if (cnt > 0 && hard_vars_here.contains(v)) {
          const auto [ln, col] = ctx.LineCol(c.start);
          ctx.Emit("SVL-RND-036", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(v.size()),
                   sv::Format("class '{}' defines both soft and hard constraints on '{}' (hard "
                              "silently overrides soft)",
                              c.name, v));
        }
      }
    }

    // SVL-RND-009: cycle in `solve ... before ...` graph.
    if (ctx.Enabled("SVL-RND-009") && !solve_adj.empty()) {
      bool has_cycle = false;
      for (const auto& [start_v, _] : solve_adj) {
        std::queue<std::string> q;
        std::unordered_set<std::string> vis;
        for (const auto& nb : solve_adj[start_v]) {
          q.push(nb);
          vis.insert(nb);
        }
        while (!q.empty()) {
          const std::string u = q.front();
          q.pop();
          if (u == start_v) {
            has_cycle = true;
            break;
          }
          if (auto it = solve_adj.find(u); it != solve_adj.end()) {
            for (const auto& nb : it->second) {
              if (vis.insert(nb).second) {
                q.push(nb);
              }
            }
          }
        }
        if (has_cycle) {
          const auto [ln, col] = ctx.LineCol(c.start);
          ctx.Emit("SVL-RND-009", LintSeverity::kError, ln, col, 5,
                   sv::Format("cyclic solve...before ordering involving '{}' in class '{}'",
                              start_v, c.name));
          break;
        }
      }
    }

    // SVL-RND-031: strict relational cycle (`a < b <= c <= a`) in constraint graph.
    if (ctx.Enabled("SVL-RND-031") && !rel_adj.empty()) {
      bool found = false;
      for (const auto& [start_v, edges] : rel_adj) {
        // BFS tracking `(node, saw_strict)` to see if we return to `start_v` with `saw_strict`.
        std::queue<std::pair<std::string, bool>> q;
        std::set<std::pair<std::string, bool>> vis;
        for (const auto& e : edges) {
          q.emplace(e.to, e.strict);
          vis.emplace(e.to, e.strict);
        }
        while (!q.empty()) {
          const auto [u, st_flag] = q.front();
          q.pop();
          if (u == start_v && st_flag) {
            found = true;
            break;
          }
          if (auto it = rel_adj.find(u); it != rel_adj.end()) {
            for (const auto& e : it->second) {
              const bool ns = st_flag || e.strict;
              if (vis.emplace(e.to, ns).second) {
                q.emplace(e.to, ns);
              }
            }
          }
        }
        if (found) {
          const auto [ln, col] = ctx.LineCol(c.start);
          ctx.Emit("SVL-RND-031", LintSeverity::kError, ln, col,
                   static_cast<uint32_t>(start_v.size()),
                   sv::Format("unsatisfiable strict relational constraint cycle involving '{}'",
                              start_v));
          break;
        }
      }
    }
  }

  // File-wide random checks: SVL-RND-004, SVL-RND-013, SVL-RND-015, SVL-RND-023, SVL-RND-026
  // (inline soft).
  // Check `.randomize() with { ... }` occurrences.
  {
    size_t pos = 0;
    while ((pos = masked.find("randomize(", pos)) != std::string_view::npos) {
      const size_t rp = FindMatchingParenR(masked, pos + 9);
      if (rp != std::string_view::npos) {
        const std::string_view after = TrimAllR(masked.substr(rp + 1));
        if (after.starts_with("with")) {
          const size_t lb = masked.find('{', rp + 1);
          const size_t rb = (lb != std::string_view::npos) ? FindMatchingBraceR(masked, lb)
                                                           : std::string_view::npos;
          if (lb != std::string_view::npos && rb != std::string_view::npos && lb < rp + 20) {
            const std::string_view wbody = TrimAllR(masked.substr(lb + 1, rb - lb - 1));
            const auto [ln, col] = ctx.LineCol(pos);
            // SVL-RND-013: empty `randomize() with {}`.
            if (ctx.Enabled("SVL-RND-013") && wbody.empty()) {
              ctx.Emit("SVL-RND-013", LintSeverity::kWarning, ln, col, 9,
                       "empty inline constraint block 'randomize() with {}'",
                       MakeFix("Remove empty 'with { }' constraint block", rp + 1, rb - rp, "",
                               FixSafety::kSafe));
            }
            // SVL-RND-004: `ident == ident` inside `with { ... }` without `local::`.
            if (ctx.Enabled("SVL-RND-004") && wbody.find("local::") == std::string_view::npos) {
              if (const size_t eq = wbody.find("=="); eq != std::string_view::npos) {
                size_t le = eq;
                while (le > 0 && !IsIdentChar(wbody[le - 1])) {
                  --le;
                }
                size_t lb2 = le;
                while (lb2 > 0 && IsIdentChar(wbody[lb2 - 1])) {
                  --lb2;
                }
                const std::string lhs(wbody.substr(lb2, le - lb2));
                const std::string rhs = ReadIdentR(wbody, eq + 2);
                if (!lhs.empty() && lhs == rhs) {
                  ctx.Emit("SVL-RND-004", LintSeverity::kError, ln, col, 9,
                           sv::Format("inline constraint '{0} == {0}' shadows outer variable; use "
                                      "local::{0}",
                                      lhs));
                }
              }
            }
            // SVL-RND-026: inline `with { soft <var> ... }` shadowing soft constraint.
            if (ctx.Enabled("SVL-RND-026") && FindWord(wbody, "soft") != std::string_view::npos) {
              const size_t sp = FindWord(wbody, "soft");
              const std::string v = ReadIdentR(wbody, sp + 4);
              for (const auto& [_, svs] : soft_vars_by_cls) {
                if (svs.contains(v)) {
                  ctx.Emit(
                      "SVL-RND-026", LintSeverity::kWarning, ln, col, 4,
                      sv::Format("inline soft constraint on '{}' shadows class soft default", v));
                  break;
                }
              }
            }
          }
        }
      }
      pos += 10;
    }
  }

  // SVL-RND-015: same object handle calling `.randomize()` multiple times inside a `fork ... join`.
  if (ctx.Enabled("SVL-RND-015")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "fork", pos)) != std::string_view::npos) {
      const size_t j1 = FindWord(masked, "join", pos + 4);
      const size_t j2 = FindWord(masked, "join_any", pos + 4);
      const size_t j3 = FindWord(masked, "join_none", pos + 4);
      const size_t jpos = std::min({j1, j2, j3});
      if (jpos != std::string_view::npos) {
        const std::string_view fbody = masked.substr(pos + 4, jpos - pos - 4);
        std::unordered_map<std::string, uint32_t> obj_cnt;
        size_t rp = 0;
        while ((rp = fbody.find(".randomize(", rp)) != std::string_view::npos) {
          size_t ob = rp;
          while (ob > 0 && IsIdentChar(fbody[ob - 1])) {
            --ob;
          }
          const std::string obj(fbody.substr(ob, rp - ob));
          if (!obj.empty() && ++obj_cnt[obj] == 2u) {
            const auto [ln, col] = ctx.LineCol(pos + 4 + ob);
            ctx.Emit(
                "SVL-RND-015", LintSeverity::kError, ln, col, static_cast<uint32_t>(obj.size()),
                sv::Format("object '{}' randomized concurrently in parallel fork threads", obj));
          }
          rp += 11;
        }
      }
      pos += 4;
    }
  }

  // SVL-RND-023: `randomize(` directly inside `assert(...)` or `assume(...)`.
  if (ctx.Enabled("SVL-RND-023")) {
    for (const std::string_view kw : {"assert", "assume"}) {
      size_t pos = 0;
      while ((pos = FindWord(masked, kw, pos)) != std::string_view::npos) {
        const size_t lp = masked.find('(', pos + kw.size());
        const size_t rp = (lp != std::string_view::npos) ? FindMatchingParenR(masked, lp)
                                                         : std::string_view::npos;
        if (lp != std::string_view::npos && rp != std::string_view::npos && lp < pos + 12) {
          const std::string_view cond = masked.substr(lp + 1, rp - lp - 1);
          if (cond.find("randomize(") != std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(pos);
            ctx.Emit(
                "SVL-RND-023", LintSeverity::kError, ln, col, static_cast<uint32_t>(kw.size()),
                sv::Format("randomize() inside {}() is skipped when assertions are disabled", kw));
          }
        }
        pos += kw.size();
      }
    }
  }
}

}  // namespace sv::lint::detail
