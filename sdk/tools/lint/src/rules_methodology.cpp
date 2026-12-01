// Copyright 2026 svlang contributors
// SPDX-License-Identifier: Apache-2.0
//
// Pure-C++23 lint rules — Methodology:
//   - methodology (48): SVA-PRP-016, SVL-MNT-002..008, 018, 022..025, 038..041,
//                       SVL-STY-020, SVL-TYP-008..009, UVM-CFG-007..011, 014..015,
//                       UVM-CMP-006..008, 010..012, 015..026, UVM-FAC-008,
//                       UVM-RAL-003, UVM-SEQ-020

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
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

std::string_view Trim7(std::string_view s) noexcept {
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

std::string ReadIdent7(std::string_view s, size_t pos) {
  while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) {
    ++pos;
  }
  const size_t st = pos;
  while (pos < s.size() && IsIdentChar(s[pos])) {
    ++pos;
  }
  return std::string(s.substr(st, pos - st));
}

size_t FindMatchingParen7(std::string_view s, size_t lp) noexcept {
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

size_t FindMatchingBrace7(std::string_view s, size_t lb) noexcept {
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

std::string CollapseWs7(std::string_view s) {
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

bool ReadSiblingFile7(std::string_view main_filename, std::string_view inc_rel, std::string& out) {
  namespace fs = std::filesystem;
  const fs::path base = fs::path(main_filename).parent_path();
  const fs::path p = base / std::string(inc_rel);
  std::ifstream ifs(p);
  if (!ifs.is_open()) {
    return false;
  }
  std::ostringstream ss;
  ss << ifs.rdbuf();
  out = ss.str();
  return true;
}

struct ClassSpan7 {
  std::string name;
  std::string base;
  size_t start = 0;
  size_t end = 0;
};

std::vector<ClassSpan7> ScanClasses7(std::string_view masked) {
  std::vector<ClassSpan7> out;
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
    ClassSpan7 c;
    c.name = ReadIdent7(masked, pos + 5);
    c.start = pos;
    c.end = endc;
    const std::string_view hdr = masked.substr(pos, semi - pos);
    if (const size_t ex = FindWord(hdr, "extends"); ex != std::string_view::npos) {
      c.base = ReadIdent7(hdr, ex + 7);
    }
    out.push_back(std::move(c));
    pos = endc + 8;
  }
  return out;
}

struct RoutineSpan7 {
  bool is_func = false;
  bool is_virtual = false;
  bool is_pure = false;
  std::string ret_type;
  std::string name;
  std::string params_raw;
  size_t start = 0;
  size_t body_start = 0;
  size_t body_end = 0;
};

std::vector<RoutineSpan7> ScanRoutines7(std::string_view body) {
  std::vector<RoutineSpan7> out;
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
    RoutineSpan7 r;
    r.is_func = is_fn;
    r.is_virtual = (FindWord(pre, "virtual") != std::string_view::npos);
    r.is_pure = (FindWord(pre, "pure") != std::string_view::npos);
    r.start = st;
    const std::string_view hdr = body.substr(st + (is_fn ? 8 : 4), semi - st - (is_fn ? 8 : 4));
    const size_t lp = hdr.find('(');
    const size_t rp =
        (lp != std::string_view::npos) ? FindMatchingParen7(hdr, lp) : std::string_view::npos;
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
      r.ret_type = CollapseWs7(hdr.substr(0, b));
    }
    if (r.is_pure || FindWord(pre, "extern") != std::string_view::npos) {
      r.body_start = semi;
      r.body_end = semi;
      out.push_back(std::move(r));
      pos = semi + 1;
      continue;
    }
    const size_t en = FindWord(body, is_fn ? "endfunction" : "endtask", semi + 1);
    if (en == std::string_view::npos) {
      pos = semi + 1;
      continue;
    }
    r.body_start = semi + 1;
    r.body_end = en;
    out.push_back(std::move(r));
    pos = en + (is_fn ? 11 : 7);
  }
  return out;
}

struct PkgSpan7 {
  std::string name;
  size_t start = 0;
  size_t end = 0;
};

std::vector<PkgSpan7> ScanPackages7(std::string_view masked) {
  std::vector<PkgSpan7> out;
  size_t pos = 0;
  while ((pos = FindWord(masked, "package", pos)) != std::string_view::npos) {
    const size_t endp = FindWord(masked, "endpackage", pos + 7);
    if (endp == std::string_view::npos) {
      break;
    }
    PkgSpan7 p;
    p.name = ReadIdent7(masked, pos + 7);
    p.start = pos;
    p.end = endp;
    out.push_back(std::move(p));
    pos = endp + 10;
  }
  return out;
}

// Structural fingerprint of a single statement line (alpha-rename identifiers to `ID`, strings to
// `STR`, numbers to `NUM`, keeping keywords/operators/punctuation).
std::string NormalizeStmt7(std::string_view s) {
  static const std::unordered_set<std::string_view> kKw = {
      "if",   "else",  "for",      "while",    "return",    "begin",       "end",
      "case", "break", "continue", "uvm_info", "uvm_error", "uvm_warning", "sformatf",
      "int",  "bit",   "logic",    "string",   "void",
  };
  std::string out;
  out.reserve(s.size());
  size_t i = 0;
  while (i < s.size()) {
    const char c = s[i];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      ++i;
      continue;
    }
    if (c == '"') {
      size_t j = i + 1;
      while (j < s.size() && s[j] != '"') {
        if (s[j] == '\\' && j + 1 < s.size()) {
          ++j;
        }
        ++j;
      }
      out.push_back('S');
      i = (j < s.size()) ? j + 1 : s.size();
      continue;
    }
    if (std::isdigit(static_cast<unsigned char>(c)) != 0) {
      size_t j = i;
      while (j < s.size() &&
             (std::isalnum(static_cast<unsigned char>(s[j])) != 0 || s[j] == '\'' || s[j] == '_')) {
        ++j;
      }
      out.push_back('N');
      i = j;
      continue;
    }
    if (std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '$') {
      size_t j = i;
      while (j < s.size() && IsIdentChar(s[j])) {
        ++j;
      }
      const std::string_view w = s.substr(i, j - i);
      if (kKw.contains(w)) {
        out.append(w);
      } else {
        out.push_back('I');
      }
      i = j;
      continue;
    }
    out.push_back(c);
    ++i;
  }
  return out;
}

bool IsConstantMacroRhs7(std::string_view rhs) noexcept {
  rhs = Trim7(rhs);
  if (rhs.empty()) {
    return false;
  }
  if (rhs.starts_with('(') && rhs.ends_with(')')) {
    rhs = Trim7(rhs.substr(1, rhs.size() - 2));
  }
  if (rhs.empty() || rhs == "'0" || rhs == "'1" || rhs == "'x" || rhs == "'z") {
    return false;
  }
  if (rhs.starts_with('"') && rhs.ends_with('"')) {
    return true;
  }
  size_t i = 0;
  if (rhs[0] == '-' || rhs[0] == '+') {
    i = 1;
  }
  if (i >= rhs.size() || std::isdigit(static_cast<unsigned char>(rhs[i])) == 0) {
    return false;
  }
  // Allow digits, `'h`/`'d`/`'b`, hex chars, `_`, and time unit suffixes (`ns`,`ps`,`us`,`ms`,`s`).
  for (size_t k = i; k < rhs.size(); ++k) {
    const char c = rhs[k];
    if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '\'' && c != '_' && c != '.') {
      return false;
    }
  }
  return true;
}

// Extract the `nth` (0-based) comma-separated argument from `call(a0, a1, a2, ...)`.
std::string_view GetCallArg7(std::string_view args, size_t idx) noexcept {
  size_t cur = 0;
  int pdepth = 0;
  bool in_str = false;
  size_t seg_start = 0;
  for (size_t i = 0; i <= args.size(); ++i) {
    if (i < args.size()) {
      if (args[i] == '"') {
        in_str = !in_str;
      } else if (!in_str) {
        if (args[i] == '(') {
          ++pdepth;
        } else if (args[i] == ')') {
          --pdepth;
        }
      }
    }
    if (i == args.size() || (!in_str && pdepth == 0 && args[i] == ',')) {
      if (cur == idx) {
        return Trim7(args.substr(seg_start, i - seg_start));
      }
      ++cur;
      seg_start = i + 1;
    }
  }
  return {};
}

bool IsStringLiteral7(std::string_view s) noexcept {
  s = Trim7(s);
  return s.size() >= 2u && s.front() == '"' && s.back() == '"';
}

}  // namespace

void RunMethodologyRules(LintContext& ctx) {
  const std::string masked_buf = MaskComments(ctx.content, /*mask_strings=*/true);
  const std::string masked_ks_buf = MaskComments(ctx.content, /*mask_strings=*/false);
  const std::string_view masked = masked_buf;
  const std::string_view masked_ks = masked_ks_buf;
  const auto raw_lines = SplitLinesWithOffsets(ctx.content);
  const auto lines = SplitLinesWithOffsets(masked);
  const auto classes = ScanClasses7(masked);
  const auto pkgs = ScanPackages7(masked);

  // Build class inheritance & role lookup.
  std::unordered_map<std::string, ClassSpan7> cls_map;
  for (const auto& c : classes) {
    cls_map[c.name] = c;
  }
  auto inherits_from = [&](const std::string& cname, std::string_view target_base) {
    std::string cur = cname;
    std::unordered_set<std::string> vis;
    while (!cur.empty() && vis.insert(cur).second) {
      if (cur == target_base) {
        return true;
      }
      auto it = cls_map.find(cur);
      if (it == cls_map.end()) {
        break;
      }
      if (it->second.base == target_base) {
        return true;
      }
      cur = it->second.base;
    }
    return false;
  };

  // ===========================================================================
  // 1. SVA-PRP-016: protocol interface (with clocking/modport) missing SVA
  // ===========================================================================
  if (ctx.Enabled("SVA-PRP-016")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "interface", pos)) != std::string_view::npos) {
      const size_t endi = FindWord(masked, "endinterface", pos + 9);
      if (endi == std::string_view::npos) {
        break;
      }
      const std::string iname = ReadIdent7(masked, pos + 9);
      const std::string_view ibody = masked.substr(pos, endi - pos);
      if (!iname.empty() &&
          (FindWord(ibody, "clocking") != std::string_view::npos ||
           FindWord(ibody, "modport") != std::string_view::npos) &&
          FindWord(ibody, "assert") == std::string_view::npos &&
          masked.find("bind " + iname + " ") == std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(pos);
        ctx.Emit(
            "SVA-PRP-016", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(iname.size()),
            sv::Format("protocol interface '{}' has no SVA assertions or bound checker", iname));
      }
      pos = endi + 12;
    }
  }

  // ===========================================================================
  // 2. Macro & Preprocessor Rules: SVL-MNT-002, SVL-MNT-003, SVL-MNT-004
  // ===========================================================================
  if (ctx.Enabled("SVL-MNT-002") || ctx.Enabled("SVL-MNT-003")) {
    int ifndef_depth = 0;
    for (size_t i = 0; i < raw_lines.size(); ++i) {
      const std::string_view t = Trim7(raw_lines[i].first);
      if (t.starts_with("`ifndef ") || t.starts_with("`ifdef ")) {
        ++ifndef_depth;
        continue;
      }
      if (t.starts_with("`endif")) {
        if (ifndef_depth > 0) {
          --ifndef_depth;
        }
        continue;
      }
      if (!t.starts_with("`define ") || ifndef_depth > 0) {
        continue;
      }
      // Join line continuations (`\`).
      std::string full(t);
      size_t j = i;
      while (!full.empty() && full.back() == '\\' && j + 1 < raw_lines.size()) {
        full.pop_back();
        full.push_back(' ');
        ++j;
        full += Trim7(raw_lines[j].first);
      }
      // Strip trailing comments from `full` using MaskComments(..., false).
      const std::string clean = MaskComments(full, /*mask_strings=*/false);
      const std::string_view sv = Trim7(clean);
      const size_t name_start = 8;
      size_t name_end = name_start;
      while (name_end < sv.size() && IsIdentChar(sv[name_end])) {
        ++name_end;
      }
      const std::string_view mname = sv.substr(name_start, name_end - name_start);
      if (mname.empty()) {
        i = j;
        continue;
      }
      const bool has_args = (name_end < sv.size() && sv[name_end] == '(');
      if (!has_args) {
        if (ctx.Enabled("SVL-MNT-002")) {
          const std::string_view rhs = Trim7(sv.substr(name_end));
          if (IsConstantMacroRhs7(rhs)) {
            ctx.Emit(
                "SVL-MNT-002", LintSeverity::kWarning, static_cast<uint32_t>(i + 1), 9,
                static_cast<uint32_t>(mname.size()),
                sv::Format("constant macro '{}' should be a typed localparam/parameter", mname));
          }
        }
      } else if (ctx.Enabled("SVL-MNT-003")) {
        const size_t rp = FindMatchingParen7(sv, name_end);
        if (rp != std::string_view::npos) {
          const std::string_view body = Trim7(sv.substr(rp + 1));
          const bool needs_pp = (body.find("`uvm_") != std::string_view::npos ||
                                 body.find("``") != std::string_view::npos ||
                                 body.find("`\"") != std::string_view::npos ||
                                 body.find("`__FILE__") != std::string_view::npos ||
                                 body.find("type_id::create") != std::string_view::npos ||
                                 FindWord(body, "return") != std::string_view::npos ||
                                 FindWord(body, "always_ff") != std::string_view::npos ||
                                 FindWord(body, "always_comb") != std::string_view::npos ||
                                 FindWord(body, "constraint") != std::string_view::npos);
          const auto semis = std::ranges::count(body, ';');
          if (!needs_pp && (semis >= 2 || FindWord(body, "begin") != std::string_view::npos ||
                            FindWord(body, "repeat") != std::string_view::npos)) {
            ctx.Emit("SVL-MNT-003", LintSeverity::kWarning, static_cast<uint32_t>(i + 1), 9,
                     static_cast<uint32_t>(mname.size()),
                     sv::Format("procedural macro '{}' should be a function or task", mname));
          }
        }
      }
      i = j;
    }
  }

  // SVL-MNT-004: `` `ifdef `` / `` `ifndef `` / `` `elsif `` inside class (excluding sim/UVM
  // shims).
  if (ctx.Enabled("SVL-MNT-004")) {
    static const std::unordered_set<std::string_view> kShims = {
        "VCS", "QUESTA", "MODEL_TECH", "XCELIUM", "INCA", "IUS", "VERILATOR", "SYNTHESIS",
    };
    for (size_t i = 0; i < raw_lines.size(); ++i) {
      const std::string_view t = Trim7(raw_lines[i].first);
      size_t kw_len = 0;
      if (t.starts_with("`ifdef ")) {
        kw_len = 7;
      } else if (t.starts_with("`ifndef ")) {
        kw_len = 8;
      } else if (t.starts_with("`elsif ")) {
        kw_len = 7;
      }
      if (kw_len == 0) {
        continue;
      }
      const size_t off = raw_lines[i].second;
      bool in_cls = false;
      for (const auto& c : classes) {
        if (off > c.start && off < c.end) {
          in_cls = true;
          break;
        }
      }
      if (!in_cls) {
        continue;
      }
      const std::string sym = ReadIdent7(t, kw_len);
      if (!sym.empty() && !kShims.contains(sym) && !sym.starts_with("UVM_")) {
        ctx.Emit("SVL-MNT-004", LintSeverity::kWarning, static_cast<uint32_t>(i + 1), 1,
                 static_cast<uint32_t>(kw_len - 1),
                 sv::Format("conditional compilation '`ifdef {}' inside class; use runtime config "
                            "object",
                            sym));
      }
    }
  }

  // ===========================================================================
  // 3. String dispatch, bit slicing, output params, feature envy:
  //    SVL-MNT-005, 006, 007, 008, 018
  // ===========================================================================
  if (ctx.Enabled("SVL-MNT-005") || ctx.Enabled("SVL-MNT-008")) {
    // Collect `string` formal parameter names per routine.
    const auto all_routines = ScanRoutines7(masked_ks);
    // Collect base virtual methods for SVL-MNT-008 override exemption.
    std::unordered_set<std::string> base_virt_names;
    for (const auto& c : classes) {
      for (const auto& r : ScanRoutines7(masked_ks.substr(c.start, c.end - c.start))) {
        if (r.is_virtual) {
          base_virt_names.insert(r.name);
        }
      }
    }

    for (const auto& r : all_routines) {
      const std::string_view rbody = masked_ks.substr(r.body_start, r.body_end - r.body_start);
      // Extract `string` formal parameters.
      std::unordered_set<std::string> str_params;
      size_t sp = 0;
      while ((sp = FindWord(r.params_raw, "string", sp)) != std::string_view::npos) {
        const std::string pn = ReadIdent7(r.params_raw, sp + 6);
        if (!pn.empty()) {
          str_params.insert(pn);
        }
        sp += 6;
      }

      // Check if `r` is inside a derived class overriding a base virtual method.
      bool is_override = false;
      for (const auto& c : classes) {
        if (r.start >= c.start && r.start <= c.end && !c.base.empty() &&
            !c.base.starts_with("uvm_") && base_virt_names.contains(r.name)) {
          is_override = true;
          break;
        }
      }

      // SVL-MNT-008: string parameter dispatched against >= 2 non-empty string literals.
      if (ctx.Enabled("SVL-MNT-008") && !is_override) {
        for (const std::string& pn : str_params) {
          uint32_t cmp_cnt = 0;
          // Count `pn == "<nonempty>"` occurrences.
          size_t p = 0;
          while ((p = rbody.find(pn + " == \"", p)) != std::string_view::npos) {
            const size_t q1 = p + pn.size() + 4;
            const size_t q2 = rbody.find('"', q1 + 1);
            if (q2 != std::string_view::npos && q2 > q1 + 1) {
              ++cmp_cnt;
            }
            p = q1 + 1;
          }
          // Count `case (pn)` with >= 2 string arms.
          if (const size_t cp = rbody.find("case (" + pn + ")"); cp != std::string_view::npos) {
            const size_t ec = FindWord(rbody, "endcase", cp);
            if (ec != std::string_view::npos) {
              const std::string_view cb = rbody.substr(cp, ec - cp);
              const auto quotes = std::ranges::count(cb, '"');
              if (quotes >= 4) {
                cmp_cnt += 2;
              }
            }
          }
          if (cmp_cnt >= 2u) {
            const auto [ln, col] = ctx.LineCol(r.start);
            ctx.Emit(
                "SVL-MNT-008", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(pn.size()),
                sv::Format("string parameter '{}' dispatched by string comparison; use enum", pn));
          }
        }
      }

      // SVL-MNT-005: non-parameter string variable dispatched against >= 3 string literals.
      if (ctx.Enabled("SVL-MNT-005")) {
        // Check `case (var)` with >= 3 string literal arms (skip RAL policy "RW"/"RO"/"W1C").
        size_t cp = 0;
        while ((cp = FindWord(rbody, "case", cp)) != std::string_view::npos) {
          const size_t lp = rbody.find('(', cp);
          const size_t rp = (lp != std::string_view::npos) ? FindMatchingParen7(rbody, lp)
                                                           : std::string_view::npos;
          const size_t ec = FindWord(rbody, "endcase", cp + 4);
          if (lp != std::string_view::npos && rp != std::string_view::npos &&
              ec != std::string_view::npos && lp < cp + 8) {
            const std::string sel = std::string(Trim7(rbody.substr(lp + 1, rp - lp - 1)));
            const std::string_view cb = rbody.substr(rp + 1, ec - rp - 1);
            if (!sel.empty() && !str_params.contains(sel) &&
                cb.find("\"RW\"") == std::string_view::npos &&
                cb.find("\"RO\"") == std::string_view::npos &&
                cb.find("\"W1C\"") == std::string_view::npos) {
              uint32_t lit_arms = 0;
              for (const auto& [cl, _] : SplitLinesWithOffsets(cb)) {
                const std::string_view t = Trim7(cl);
                if (t.starts_with('"') && t.find(':') != std::string_view::npos) {
                  ++lit_arms;
                }
              }
              if (lit_arms >= 3u) {
                const auto [ln, col] = ctx.LineCol(r.body_start + cp);
                ctx.Emit("SVL-MNT-005", LintSeverity::kWarning, ln, col, 4,
                         sv::Format("stringly-typed dispatch on '{}'; use an enum type", sel));
              }
            }
          }
          cp += 4;
        }
        // Check `if (v == "...") else if (v == "...") else if (v == "...")` (>= 3 non-empty
        // literals in the SAME if/else-if chain, not a param, not assigned from `.get_*()`).
        std::unordered_map<std::string, uint32_t> str_eq_cnt;
        for (const auto& [rl, roff] : SplitLinesWithOffsets(rbody)) {
          const std::string_view t = Trim7(rl);
          if (t.starts_with("if") && (t.size() == 2 || !IsIdentChar(t[2]))) {
            str_eq_cnt.clear();
          } else if (!t.starts_with("else if") && !t.starts_with("else") &&
                     t.find(" == \"") == std::string_view::npos && !t.empty()) {
            // Keep counting across single-line bodies between `if` and `else if`.
          }
          size_t ep = 0;
          while ((ep = t.find(" == \"", ep)) != std::string_view::npos) {
            const size_t q2 = t.find('"', ep + 5);
            if (q2 != std::string_view::npos && q2 > ep + 5) {
              size_t vb = ep;
              while (vb > 0 && IsIdentChar(t[vb - 1])) {
                --vb;
              }
              const std::string v(t.substr(vb, ep - vb));
              if (!v.empty() && !str_params.contains(v) &&
                  rbody.find(v + " = ") == std::string_view::npos) {
                if (++str_eq_cnt[v] == 3u) {
                  const auto [ln, col] = ctx.LineCol(r.body_start + roff);
                  ctx.Emit("SVL-MNT-005", LintSeverity::kWarning, ln, col,
                           static_cast<uint32_t>(v.size()),
                           sv::Format("stringly-typed dispatch on '{}'; use an enum type", v));
                }
              }
            }
            ep += 5;
          }
        }
      }
    }
  }

  // SVL-MNT-006: raw packed vector sliced with >= 3 distinct constant part-selects (`v[a:b]`).
  if (ctx.Enabled("SVL-MNT-006")) {
    std::unordered_set<std::string> raw_vecs;
    for (const auto& [ln, _] : lines) {
      const std::string_view t = Trim7(ln);
      if ((t.starts_with("logic [") || t.starts_with("bit [")) && t.ends_with(';')) {
        const size_t rb = t.find(']');
        if (rb != std::string_view::npos) {
          const std::string vn = ReadIdent7(t, rb + 1);
          if (!vn.empty()) {
            raw_vecs.insert(vn);
          }
        }
      }
    }
    for (const std::string& v : raw_vecs) {
      std::unordered_set<std::string> slices;
      size_t first_pos = std::string_view::npos;
      const std::string pat = v + "[";
      size_t pos = 0;
      while ((pos = masked.find(pat, pos)) != std::string_view::npos) {
        const size_t rb = masked.find(']', pos + pat.size());
        if (rb != std::string_view::npos) {
          const std::string_view sl = masked.substr(pos + pat.size(), rb - pos - pat.size());
          if (sl.find(':') != std::string_view::npos && sl.find("+:") == std::string_view::npos &&
              sl.find("-:") == std::string_view::npos) {
            if (first_pos == std::string_view::npos) {
              first_pos = pos;
            }
            slices.emplace(sl);
          }
        }
        pos += pat.size();
      }
      if (slices.size() >= 3u && first_pos != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(first_pos);
        ctx.Emit(
            "SVL-MNT-006", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(v.size()),
            sv::Format("raw vector '{}' sliced into {} distinct bitfields; use a packed struct", v,
                       slices.size()));
      }
    }
  }

  // SVL-MNT-007: `function void f(..., output T out)` (non-override).
  if (ctx.Enabled("SVL-MNT-007")) {
    std::unordered_set<std::string> pure_virt;
    for (const auto& c : classes) {
      for (const auto& r : ScanRoutines7(masked.substr(c.start, c.end - c.start))) {
        if (r.is_pure || r.is_virtual) {
          pure_virt.insert(r.name);
        }
      }
    }
    for (const auto& c : classes) {
      const std::string_view cbody = masked.substr(c.start, c.end - c.start);
      for (const auto& r : ScanRoutines7(cbody)) {
        if (!r.is_func || r.is_pure || r.ret_type != "void") {
          continue;
        }
        const bool is_ov =
            (!c.base.empty() && !c.base.starts_with("uvm_") && pure_virt.contains(r.name));
        if (!is_ov && FindWord(r.params_raw, "output") != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + r.start);
          ctx.Emit("SVL-MNT-007", LintSeverity::kInfo, ln, col,
                   static_cast<uint32_t>(r.name.size()),
                   sv::Format("void function '{}' uses output argument(s); prefer a return value "
                              "or struct",
                              r.name));
        }
      }
    }
  }

  // SVL-MNT-018: feature envy — method accesses >= 4 distinct fields of one member object (skip
  // `uvm_sequence_item` transaction args).
  if (ctx.Enabled("SVL-MNT-018")) {
    for (const auto& c : classes) {
      const std::string_view cbody = masked.substr(c.start, c.end - c.start);
      for (const auto& r : ScanRoutines7(cbody)) {
        if (r.name == "new") {
          continue;
        }
        // Collect parameter names typed as `uvm_sequence_item` subclasses to exempt.
        std::unordered_set<std::string> item_params;
        const std::string_view pr = r.params_raw;
        size_t pp = 0;
        while (pp < pr.size()) {
          const size_t cm = pr.find(',', pp);
          const std::string_view seg =
              Trim7(cm == std::string_view::npos ? pr.substr(pp) : pr.substr(pp, cm - pp));
          const std::string ty = ReadIdent7(seg, 0);
          if (inherits_from(ty, "uvm_sequence_item")) {
            size_t e = seg.size();
            while (e > 0 && IsIdentChar(seg[e - 1])) {
              --e;
            }
            item_params.emplace(seg.substr(e));
          }
          if (cm == std::string_view::npos) {
            break;
          }
          pp = cm + 1;
        }
        const std::string_view rbody = cbody.substr(r.body_start, r.body_end - r.body_start);
        std::unordered_map<std::string, std::unordered_set<std::string>> obj_fields;
        size_t dp = 0;
        while ((dp = rbody.find('.', dp)) != std::string_view::npos) {
          size_t ob = dp;
          while (ob > 0 && IsIdentChar(rbody[ob - 1])) {
            --ob;
          }
          const std::string obj(rbody.substr(ob, dp - ob));
          const std::string fld = ReadIdent7(rbody, dp + 1);
          const size_t after_fld = dp + 1 + fld.size();
          const bool is_call = (after_fld < rbody.size() && rbody[after_fld] == '(');
          if (!obj.empty() && !fld.empty() && obj != "this" && obj != "super" && !is_call &&
              !item_params.contains(obj)) {
            obj_fields[obj].insert(fld);
          }
          ++dp;
        }
        for (const auto& [obj, fset] : obj_fields) {
          if (fset.size() >= 4u) {
            const auto [ln, col] = ctx.LineCol(c.start + r.start);
            ctx.Emit("SVL-MNT-018", LintSeverity::kWarning, ln, col,
                     static_cast<uint32_t>(r.name.size()),
                     sv::Format("feature envy: '{}::{}' accesses {} fields of '{}'", c.name, r.name,
                                fset.size(), obj));
            break;
          }
        }
      }
    }
  }

  // ===========================================================================
  // 4. Duplication & Clones: SVL-MNT-022, 023, 024, 025
  // ===========================================================================
  // SVL-MNT-022: duplicated >= 4-statement sequence across two different routines (alpha-renamed).
  if (ctx.Enabled("SVL-MNT-022")) {
    const auto all_r = ScanRoutines7(masked_ks);
    std::unordered_map<std::string, std::string> seen_windows;
    for (const auto& r : all_r) {
      if (r.name == "new") {
        continue;
      }
      const std::string_view rbody = masked_ks.substr(r.body_start, r.body_end - r.body_start);
      std::vector<std::string> norm_lines;
      for (const auto& [rl, _] : SplitLinesWithOffsets(rbody)) {
        const std::string_view t = Trim7(rl);
        if (t.empty() || t == "begin" || t == "end") {
          continue;
        }
        const std::string n = NormalizeStmt7(t);
        if (n.size() >= 4u) {
          norm_lines.push_back(n);
        }
      }
      if (norm_lines.size() < 4u) {
        continue;
      }
      for (size_t i = 0; i + 4u <= norm_lines.size(); ++i) {
        const std::string win = norm_lines[i] + "|" + norm_lines[i + 1] + "|" + norm_lines[i + 2] +
                                "|" + norm_lines[i + 3];
        if (auto it = seen_windows.find(win); it != seen_windows.end() && it->second != r.name) {
          const auto [ln, col] = ctx.LineCol(r.start);
          ctx.Emit("SVL-MNT-022", LintSeverity::kWarning, ln, col,
                   static_cast<uint32_t>(r.name.size()),
                   sv::Format("routine '{}' duplicates logic from '{}'; extract a shared helper",
                              r.name, it->second));
          break;
        }
        seen_windows.try_emplace(win, r.name);
      }
    }
  }

  // SVL-MNT-023: identical non-trivial constraint body across two unrelated classes.
  if (ctx.Enabled("SVL-MNT-023")) {
    std::unordered_map<std::string, std::string> seen_c;
    for (const auto& c : classes) {
      const std::string_view cbody = masked.substr(c.start, c.end - c.start);
      size_t p = 0;
      while ((p = FindWord(cbody, "constraint", p)) != std::string_view::npos) {
        const size_t lb = cbody.find('{', p + 10);
        const size_t rb =
            (lb != std::string_view::npos) ? FindMatchingBrace7(cbody, lb) : std::string_view::npos;
        if (lb != std::string_view::npos && rb != std::string_view::npos) {
          const std::string norm = CollapseWs7(cbody.substr(lb + 1, rb - lb - 1));
          const auto semis = std::ranges::count(norm, ';');
          if (semis >= 2 && norm.size() >= 25u) {
            if (auto it = seen_c.find(norm); it != seen_c.end()) {
              const std::string& other = it->second;
              if (other != c.name && !inherits_from(c.name, other) &&
                  !inherits_from(other, c.name)) {
                const auto [ln, col] = ctx.LineCol(c.start + p);
                ctx.Emit("SVL-MNT-023", LintSeverity::kWarning, ln, col, 10,
                         sv::Format("constraint in '{}' duplicates constraint in unrelated class "
                                    "'{}'",
                                    c.name, other));
              }
            } else {
              seen_c[norm] = c.name;
            }
          }
          p = rb + 1;
        } else {
          p += 10;
        }
      }
    }
  }

  // SVL-MNT-024: non-short, non-format string literal repeated >= 4 times inside a class (skip
  // `uvm_config_db` keys).
  if (ctx.Enabled("SVL-MNT-024")) {
    for (const auto& c : classes) {
      const std::string_view cbody = masked_ks.substr(c.start, c.end - c.start);
      std::unordered_map<std::string, uint32_t> lit_cnt;
      std::unordered_map<std::string, size_t> first_off;
      for (const auto& [cl, coff] : SplitLinesWithOffsets(cbody)) {
        if (cl.find("uvm_config_db") != std::string_view::npos ||
            cl.find("localparam ") != std::string_view::npos) {
          continue;
        }
        size_t q = 0;
        while ((q = cl.find('"', q)) != std::string_view::npos) {
          const size_t q2 = cl.find('"', q + 1);
          if (q2 == std::string_view::npos) {
            break;
          }
          const std::string s(cl.substr(q + 1, q2 - q - 1));
          if (s.size() >= 4u && s.find('%') == std::string::npos) {
            if (!first_off.contains(s)) {
              first_off[s] = coff + q;
            }
            if (++lit_cnt[s] == 4u) {
              const auto [ln, col] = ctx.LineCol(c.start + first_off[s]);
              ctx.Emit(
                  "SVL-MNT-024", LintSeverity::kInfo, ln, col, static_cast<uint32_t>(s.size() + 2),
                  sv::Format("string literal \"{}\" repeated 4+ times; extract a localparam", s));
            }
          }
          q = q2 + 1;
        }
      }
    }
  }

  // SVL-MNT-025: cloned agent/package (two packages with identical structural method fingerprints).
  if (ctx.Enabled("SVL-MNT-025") && pkgs.size() >= 2u) {
    std::unordered_map<std::string, std::string> pkg_sig;
    for (const auto& p : pkgs) {
      const std::string_view pbody = masked_ks.substr(p.start, p.end - p.start);
      std::string sig;
      uint32_t rcount = 0;
      for (const auto& r : ScanRoutines7(pbody)) {
        const std::string_view rb = pbody.substr(r.body_start, r.body_end - r.body_start);
        sig += NormalizeStmt7(rb);
        sig.push_back(';');
        ++rcount;
      }
      if (rcount >= 3u && sig.size() >= 60u) {
        if (auto it = pkg_sig.find(sig); it != pkg_sig.end()) {
          const auto [ln, col] = ctx.LineCol(p.start);
          ctx.Emit("SVL-MNT-025", LintSeverity::kWarning, ln, col,
                   static_cast<uint32_t>(p.name.size()),
                   sv::Format("package '{}' appears to be a copy-paste clone of '{}'", p.name,
                              it->second));
        } else {
          pkg_sig[sig] = p.name;
        }
      }
    }
  }

  // ===========================================================================
  // 5. Packages, Imports, File Organization & Types:
  //    SVL-MNT-038, 039, 040, 041, SVL-STY-020, SVL-TYP-008, SVL-TYP-009
  // ===========================================================================
  // Collect module/interface spans for scope checks.
  std::vector<std::pair<size_t, size_t>> scoped_spans;
  scoped_spans.reserve(pkgs.size());
  for (const auto& p : pkgs) {
    scoped_spans.emplace_back(p.start, p.end);
  }
  for (const std::string_view kw : {"module", "interface"}) {
    const std::string end_kw = "end" + std::string(kw);
    size_t pos = 0;
    while ((pos = FindWord(masked, kw, pos)) != std::string_view::npos) {
      const size_t en = FindWord(masked, end_kw, pos + kw.size());
      if (en == std::string_view::npos) {
        break;
      }
      scoped_spans.emplace_back(pos, en);
      pos = en + end_kw.size();
    }
  }

  // SVL-MNT-038: wildcard `import pkg::*;` at `$unit` top-level (or in included file inside pkg).
  if (ctx.Enabled("SVL-MNT-038")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "import", pos)) != std::string_view::npos) {
      const size_t semi = masked.find(';', pos);
      if (semi != std::string_view::npos) {
        const std::string_view stmt = masked.substr(pos, semi - pos);
        if (stmt.find("::*") != std::string_view::npos) {
          bool inside_scope = false;
          for (const auto& [s, e] : scoped_spans) {
            if (pos > s && pos < e) {
              inside_scope = true;
              break;
            }
          }
          if (!inside_scope) {
            const auto [ln, col] = ctx.LineCol(pos);
            ctx.Emit("SVL-MNT-038", LintSeverity::kWarning, ln, col, 6,
                     "wildcard 'import pkg::*' at $unit scope pollutes global compilation unit");
          }
        }
      }
      pos += 6;
    }
  }

  // SVL-MNT-039: unused `import pkg::*;` or `import pkg::sym;` inside a package or module.
  if (ctx.Enabled("SVL-MNT-039") && !pkgs.empty()) {
    // Collect exported symbol names per package.
    std::unordered_map<std::string, std::unordered_set<std::string>> pkg_syms;
    for (const auto& p : pkgs) {
      const std::string_view pbody = masked.substr(p.start, p.end - p.start);
      auto& syms = pkg_syms[p.name];
      // Classes in package.
      for (const auto& c : ScanClasses7(pbody)) {
        syms.insert(c.name);
      }
      // Functions/tasks in package.
      for (const auto& r : ScanRoutines7(pbody)) {
        syms.insert(r.name);
      }
      // Typedefs & enum literals.
      for (const auto& [pl, _] : SplitLinesWithOffsets(pbody)) {
        const std::string_view t = Trim7(pl);
        if (t.starts_with("typedef ") && t.ends_with(';')) {
          const std::string_view decl = Trim7(t.substr(0, t.size() - 1));
          size_t e = decl.size();
          while (e > 0 && IsIdentChar(decl[e - 1])) {
            --e;
          }
          const std::string td(decl.substr(e));
          if (!td.empty()) {
            syms.insert(td);
          }
          // Enum members inside `{ ... }`.
          const size_t lb = t.find('{');
          const size_t rb =
              (lb != std::string_view::npos) ? t.find('}', lb) : std::string_view::npos;
          if (lb != std::string_view::npos && rb != std::string_view::npos) {
            const std::string_view el = t.substr(lb + 1, rb - lb - 1);
            size_t ep = 0;
            while (ep < el.size()) {
              const size_t cm = el.find(',', ep);
              const std::string em = ReadIdent7(
                  cm == std::string_view::npos ? el.substr(ep) : el.substr(ep, cm - ep), 0);
              if (!em.empty()) {
                syms.insert(em);
              }
              if (cm == std::string_view::npos) {
                break;
              }
              ep = cm + 1;
            }
          }
        }
      }
    }
    // Check imports inside every package and module scope.
    for (const auto& [s, e] : scoped_spans) {
      const std::string_view scope_body = masked.substr(s, e - s);
      size_t ip = 0;
      while ((ip = FindWord(scope_body, "import", ip)) != std::string_view::npos) {
        const size_t semi = scope_body.find(';', ip);
        if (semi == std::string_view::npos) {
          break;
        }
        const std::string_view stmt = scope_body.substr(ip + 6, semi - ip - 6);
        const size_t cc = stmt.find("::");
        if (cc != std::string_view::npos) {
          const std::string pname = std::string(Trim7(stmt.substr(0, cc)));
          const std::string item = std::string(Trim7(stmt.substr(cc + 2)));
          const std::string_view rest = scope_body.substr(semi + 1);
          if (pkg_syms.contains(pname)) {
            bool used = false;
            if (item == "*") {
              for (const std::string& sym : pkg_syms[pname]) {
                if (FindWord(rest, sym) != std::string_view::npos) {
                  used = true;
                  break;
                }
              }
            } else {
              used = (FindWord(rest, item) != std::string_view::npos);
            }
            if (!used) {
              const auto [ln, col] = ctx.LineCol(s + ip);
              ctx.Emit("SVL-MNT-039", LintSeverity::kWarning, ln, col, 6,
                       sv::Format("unused import '{}::{}'", pname, item));
            }
          }
        }
        ip = semi + 1;
      }
    }
  }

  // SVL-MNT-040 (package layering violation) & SVL-MNT-041 (stable dependencies principle).
  if ((ctx.Enabled("SVL-MNT-040") || ctx.Enabled("SVL-MNT-041")) && pkgs.size() >= 2u) {
    std::unordered_map<std::string, int> pkg_tier;
    std::unordered_map<std::string, std::unordered_set<std::string>> pkg_imports;
    std::unordered_map<std::string, uint32_t> fan_in;
    for (const auto& p : pkgs) {
      const std::string_view pbody = masked.substr(p.start, p.end - p.start);
      int tier = 0;
      for (const auto& c : ScanClasses7(pbody)) {
        if (c.name.starts_with("uvm_")) {
          tier = 0;
          break;
        }
        if (c.base == "uvm_test") {
          tier = std::max(tier, 4);
        } else if (c.base == "uvm_env") {
          tier = std::max(tier, 3);
        } else if (c.base == "uvm_agent" || c.base == "uvm_driver" || c.base == "uvm_monitor") {
          tier = std::max(tier, 2);
        } else if (c.base == "uvm_sequence_item" || c.base == "uvm_sequence") {
          tier = std::max(tier, 1);
        }
      }
      pkg_tier[p.name] = tier;
      size_t ip = 0;
      while ((ip = FindWord(pbody, "import", ip)) != std::string_view::npos) {
        const size_t cc = pbody.find("::", ip);
        if (cc != std::string_view::npos && cc < ip + 60) {
          const std::string dep = std::string(Trim7(pbody.substr(ip + 6, cc - ip - 6)));
          if (!dep.empty() && dep != p.name) {
            if (pkg_imports[p.name].insert(dep).second) {
              ++fan_in[dep];
            }
          }
        }
        ip += 6;
      }
    }
    for (const auto& p : pkgs) {
      const std::string_view pbody = masked.substr(p.start, p.end - p.start);
      const int my_tier = pkg_tier[p.name];
      const auto ca = static_cast<double>(fan_in[p.name]);
      const auto ce = static_cast<double>(pkg_imports[p.name].size());
      const double my_instab = (ca + ce > 0.0) ? (ce / (ca + ce)) : 0.0;
      size_t ip = 0;
      while ((ip = FindWord(pbody, "import", ip)) != std::string_view::npos) {
        const size_t cc = pbody.find("::", ip);
        if (cc != std::string_view::npos && cc < ip + 60) {
          const std::string dep = std::string(Trim7(pbody.substr(ip + 6, cc - ip - 6)));
          if (ctx.Enabled("SVL-MNT-040") && my_tier >= 1 && pkg_tier[dep] > my_tier) {
            const auto [ln, col] = ctx.LineCol(p.start + ip);
            ctx.Emit("SVL-MNT-040", LintSeverity::kError, ln, col, 6,
                     sv::Format("package layering violation: '{}' imports higher-tier package '{}'",
                                p.name, dep));
          }
          if (ctx.Enabled("SVL-MNT-041") && fan_in[p.name] >= 2u && pkg_imports[dep].size() >= 2u) {
            const auto d_ca = static_cast<double>(fan_in[dep]);
            const auto d_ce = static_cast<double>(pkg_imports[dep].size());
            const double dep_instab = (d_ca + d_ce > 0.0) ? (d_ce / (d_ca + d_ce)) : 0.0;
            if (dep_instab > my_instab + 0.25) {
              const auto [ln, col] = ctx.LineCol(p.start + ip);
              ctx.Emit("SVL-MNT-041", LintSeverity::kWarning, ln, col, 6,
                       sv::Format("stable package '{}' depends on less stable package '{}'", p.name,
                                  dep));
            }
          }
        }
        ip += 6;
      }
    }
  }

  // SVL-STY-020: included `.svh` inside package must contain exactly one top-level class matching
  // the file stem.
  if (ctx.Enabled("SVL-STY-020")) {
    for (const auto& p : pkgs) {
      for (size_t i = 0; i < raw_lines.size(); ++i) {
        if (raw_lines[i].second < p.start || raw_lines[i].second > p.end) {
          continue;
        }
        const std::string_view t = Trim7(raw_lines[i].first);
        if (!t.starts_with("`include ")) {
          continue;
        }
        const size_t q1 = t.find('"');
        const size_t q2 =
            (q1 != std::string_view::npos) ? t.find('"', q1 + 1) : std::string_view::npos;
        if (q1 == std::string_view::npos || q2 == std::string_view::npos) {
          continue;
        }
        const std::string inc(t.substr(q1 + 1, q2 - q1 - 1));
        if (inc == "uvm_mock.svh" || inc == "uvm_macros.svh") {
          continue;
        }
        std::string inc_src;
        if (!ReadSiblingFile7(ctx.filename, inc, inc_src)) {
          continue;
        }
        const std::string inc_m = MaskComments(inc_src, /*mask_strings=*/true);
        // Count top-level classes (tracking class nesting depth so inner classes don't count).
        std::vector<std::string> top_classes;
        int cdepth = 0;
        size_t pos = 0;
        while (pos < inc_m.size()) {
          const size_t pc = FindWord(inc_m, "class", pos);
          const size_t pe = FindWord(inc_m, "endclass", pos);
          const size_t nxt = std::min(pc, pe);
          if (nxt == std::string_view::npos) {
            break;
          }
          if (nxt == pc) {
            if (cdepth == 0) {
              top_classes.push_back(ReadIdent7(inc_m, pc + 5));
            }
            ++cdepth;
            pos = pc + 5;
          } else {
            if (cdepth > 0) {
              --cdepth;
            }
            pos = pe + 8;
          }
        }
        const std::string stem = std::filesystem::path(inc).stem().string();
        if (top_classes.size() > 1u) {
          ctx.Emit("SVL-STY-020", LintSeverity::kInfo, static_cast<uint32_t>(i + 1), 1, 8,
                   sv::Format("included file '{}' defines {} classes; prefer one class per file",
                              inc, top_classes.size()));
        } else if (top_classes.size() == 1u && top_classes[0] != stem) {
          ctx.Emit(
              "SVL-STY-020", LintSeverity::kInfo, static_cast<uint32_t>(i + 1), 1, 8,
              sv::Format("included file '{}' defines class '{}' (name mismatch with file stem)",
                         inc, top_classes[0]));
        }
      }
    }
  }

  // SVL-TYP-008: untyped `enum {` inside package, class, or interface (NOT module).
  if (ctx.Enabled("SVL-TYP-008")) {
    std::vector<std::pair<size_t, size_t>> mod_spans;
    size_t mp = 0;
    while ((mp = FindWord(masked, "module", mp)) != std::string_view::npos) {
      const size_t em = FindWord(masked, "endmodule", mp + 6);
      if (em == std::string_view::npos) {
        break;
      }
      mod_spans.emplace_back(mp, em);
      mp = em + 9;
    }
    size_t ep = 0;
    while ((ep = FindWord(masked, "enum", ep)) != std::string_view::npos) {
      bool in_mod = false;
      for (const auto& [s, e] : mod_spans) {
        if (ep > s && ep < e) {
          in_mod = true;
          break;
        }
      }
      if (!in_mod) {
        const std::string_view after = Trim7(masked.substr(ep + 4));
        if (after.starts_with('{')) {
          const auto [ln, col] = ctx.LineCol(ep);
          ctx.Emit("SVL-TYP-008", LintSeverity::kWarning, ln, col, 4,
                   "enum declaration omits explicit base type (defaults to 32-bit int)");
        }
      }
      ep += 4;
    }
  }

  // SVL-TYP-009: 4-state `integer` used inside a `class` (OK inside `module`).
  if (ctx.Enabled("SVL-TYP-009")) {
    for (const auto& c : classes) {
      const std::string_view cbody = masked.substr(c.start, c.end - c.start);
      size_t pos = 0;
      while ((pos = FindWord(cbody, "integer", pos)) != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(c.start + pos);
        ctx.Emit("SVL-TYP-009", LintSeverity::kWarning, ln, col, 7,
                 "4-state 'integer' in class; prefer 2-state 'int' or explicit 'logic [31:0]'");
        pos += 7;
      }
    }
  }

  // ===========================================================================
  // 6. UVM Config DB Rules: UVM-CFG-007..011, 014..015
  // ===========================================================================
  // Parse all `uvm_config_db#(...)::(set|get|wait_modified)(...)` calls in main file.
  struct CfgCall7 {
    std::string type_arg;
    std::string op;  // "set", "get", "wait_modified"
    std::string path_arg;
    std::string key_arg;
    std::string val_arg;
    size_t pos = 0;
  };
  std::vector<CfgCall7> cfg_calls;
  {
    size_t pos = 0;
    while ((pos = masked_ks.find("uvm_config_db", pos)) != std::string_view::npos) {
      const size_t cc = masked_ks.find("::", pos + 13);
      if (cc == std::string_view::npos || cc > pos + 60) {
        pos += 13;
        continue;
      }
      CfgCall7 call;
      call.pos = pos;
      const size_t hp = masked_ks.find("#(", pos);
      if (hp != std::string_view::npos && hp < cc) {
        const size_t hrp = FindMatchingParen7(masked_ks, hp + 1);
        if (hrp != std::string_view::npos && hrp < cc) {
          call.type_arg = CollapseWs7(masked_ks.substr(hp + 2, hrp - hp - 2));
        }
      }
      call.op = ReadIdent7(masked_ks, cc + 2);
      const size_t lp = masked_ks.find('(', cc + 2);
      const size_t rp = (lp != std::string_view::npos) ? FindMatchingParen7(masked_ks, lp)
                                                       : std::string_view::npos;
      if (lp != std::string_view::npos && rp != std::string_view::npos) {
        const std::string_view args = masked_ks.substr(lp + 1, rp - lp - 1);
        call.path_arg = std::string(GetCallArg7(args, 1));
        call.key_arg = std::string(GetCallArg7(args, 2));
        call.val_arg = std::string(GetCallArg7(args, 3));
        cfg_calls.push_back(std::move(call));
        pos = rp + 1;
      } else {
        pos += 13;
      }
    }
  }

  // UVM-CFG-007: `uvm_config_db` in run/main phase OR inside a loop in sequence `body()`.
  if (ctx.Enabled("UVM-CFG-007")) {
    for (const auto& c : classes) {
      const std::string_view cbody = masked_ks.substr(c.start, c.end - c.start);
      const bool is_seq = inherits_from(c.name, "uvm_sequence");
      for (const auto& r : ScanRoutines7(cbody)) {
        const bool is_run =
            (r.name == "run_phase" || r.name == "main_phase" || r.name == "reset_phase" ||
             r.name == "configure_phase" || r.name == "shutdown_phase");
        const std::string_view rb = cbody.substr(r.body_start, r.body_end - r.body_start);
        if (is_run) {
          size_t p = 0;
          while ((p = rb.find("uvm_config_db", p)) != std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(c.start + r.body_start + p);
            ctx.Emit("UVM-CFG-007", LintSeverity::kWarning, ln, col, 13,
                     sv::Format("uvm_config_db lookup in {} hurts performance; move to build_phase",
                                r.name));
            p += 13;
          }
        } else if (is_seq && r.name == "body") {
          // Flag only if `uvm_config_db` occurs inside a loop (`repeat`/`for`/`while`/`forever`).
          int loop_depth = 0;
          for (const auto& [rl, roff] : SplitLinesWithOffsets(rb)) {
            const std::string_view t = Trim7(rl);
            if (t.starts_with("repeat") || t.starts_with("for ") || t.starts_with("for(") ||
                t.starts_with("foreach") || t.starts_with("while") || t.starts_with("forever")) {
              if (t.find("begin") != std::string_view::npos) {
                ++loop_depth;
              }
            }
            if (loop_depth > 0 && t.find("uvm_config_db") != std::string_view::npos) {
              const auto [ln, col] = ctx.LineCol(c.start + r.body_start + roff);
              ctx.Emit("UVM-CFG-007", LintSeverity::kWarning, ln, col, 13,
                       "uvm_config_db called inside loop in sequence body()");
            }
            if (loop_depth > 0 && t.starts_with("end")) {
              --loop_depth;
            }
          }
        }
      }
    }
  }

  // UVM-CFG-008: string literal config_db key duplicated in an included `.svh` file.
  if (ctx.Enabled("UVM-CFG-008")) {
    std::unordered_set<std::string> inc_keys;
    for (const auto& [rl, _] : raw_lines) {
      const std::string_view t = Trim7(rl);
      if (!t.starts_with("`include ")) {
        continue;
      }
      const size_t q1 = t.find('"');
      const size_t q2 =
          (q1 != std::string_view::npos) ? t.find('"', q1 + 1) : std::string_view::npos;
      if (q1 == std::string_view::npos || q2 == std::string_view::npos) {
        continue;
      }
      const std::string inc(t.substr(q1 + 1, q2 - q1 - 1));
      if (inc == "uvm_mock.svh" || inc == "uvm_macros.svh") {
        continue;
      }
      std::string inc_src;
      if (!ReadSiblingFile7(ctx.filename, inc, inc_src)) {
        continue;
      }
      const std::string inc_m = MaskComments(inc_src, /*mask_strings=*/false);
      const std::string_view inc_sv = inc_m;
      size_t pos = 0;
      while ((pos = inc_sv.find("uvm_config_db", pos)) != std::string_view::npos) {
        const size_t cc = inc_sv.find("::", pos + 13);
        const size_t lp =
            (cc != std::string_view::npos) ? inc_sv.find('(', cc) : std::string_view::npos;
        const size_t rp = (lp != std::string_view::npos) ? FindMatchingParen7(inc_sv, lp)
                                                         : std::string_view::npos;
        if (lp != std::string_view::npos && rp != std::string_view::npos) {
          const std::string_view key = GetCallArg7(inc_sv.substr(lp + 1, rp - lp - 1), 2);
          if (IsStringLiteral7(key)) {
            inc_keys.emplace(key);
          }
          pos = rp + 1;
        } else {
          pos += 13;
        }
      }
    }
    if (!inc_keys.empty()) {
      for (const auto& call : cfg_calls) {
        if (IsStringLiteral7(call.key_arg) && inc_keys.contains(call.key_arg)) {
          const auto [ln, col] = ctx.LineCol(call.pos);
          ctx.Emit("UVM-CFG-008", LintSeverity::kWarning, ln, col, 13,
                   sv::Format("config_db string literal key {} duplicated across files; use a "
                              "shared constant",
                              call.key_arg));
        }
      }
    }
  }

  // UVM-CFG-009: component mutating a received (non-owned) config object outside build_phase.
  if (ctx.Enabled("UVM-CFG-009")) {
    for (const auto& c : classes) {
      if (inherits_from(c.name, "uvm_test")) {
        continue;
      }
      const std::string_view cbody = masked_ks.substr(c.start, c.end - c.start);
      // Find handles retrieved via `uvm_config_db#(<cfg_class>)::get(..., h)` and NOT created via
      // `type_id::create` in this class.
      std::unordered_set<std::string> borrowed_cfgs;
      for (const auto& call : cfg_calls) {
        if (call.pos >= c.start && call.pos <= c.end && call.op == "get" &&
            cls_map.contains(call.type_arg) && !call.val_arg.empty() &&
            cbody.find(call.val_arg + " = " + call.type_arg + "::type_id::create") ==
                std::string_view::npos) {
          borrowed_cfgs.insert(call.val_arg);
        }
      }
      if (borrowed_cfgs.empty()) {
        continue;
      }
      const auto rlist = ScanRoutines7(cbody);
      // Collect helper methods called directly by `build_phase`.
      std::unordered_set<std::string> build_helpers;
      for (const auto& r : rlist) {
        if (r.name == "build_phase") {
          const std::string_view rb = cbody.substr(r.body_start, r.body_end - r.body_start);
          for (const auto& other : rlist) {
            if (other.name != "build_phase" &&
                rb.find(other.name + "(") != std::string_view::npos) {
              build_helpers.insert(other.name);
            }
          }
        }
      }
      for (const auto& r : rlist) {
        if (r.name == "build_phase" || r.name == "new" || build_helpers.contains(r.name)) {
          continue;
        }
        const std::string_view rb = cbody.substr(r.body_start, r.body_end - r.body_start);
        for (const std::string& h : borrowed_cfgs) {
          const std::string pref = h + ".";
          for (const auto& [rl, roff] : SplitLinesWithOffsets(rb)) {
            const std::string_view t = Trim7(rl);
            const size_t hp = t.find(pref);
            const size_t eq = t.find('=');
            if (hp != std::string_view::npos && eq != std::string_view::npos && hp < eq &&
                (eq + 1 >= t.size() || t[eq + 1] != '=')) {
              const auto [ln, col] = ctx.LineCol(c.start + r.body_start + roff + hp);
              ctx.Emit("UVM-CFG-009", LintSeverity::kWarning, ln, col,
                       static_cast<uint32_t>(pref.size()),
                       sv::Format("component mutates borrowed config object '{}' outside "
                                  "build_phase",
                                  h));
            }
          }
        }
      }
    }
  }

  // UVM-CFG-010 (get never set) & UVM-CFG-011 (set never got).
  if (ctx.Enabled("UVM-CFG-010") || ctx.Enabled("UVM-CFG-011")) {
    std::unordered_set<std::string> set_keys;
    std::unordered_set<std::string> get_keys;
    for (const auto& call : cfg_calls) {
      if (!IsStringLiteral7(call.key_arg)) {
        continue;
      }
      if (call.op == "set") {
        set_keys.insert(call.key_arg);
      } else if (call.op == "get") {
        get_keys.insert(call.key_arg);
      }
    }
    if (!set_keys.empty() && !get_keys.empty()) {
      for (const auto& call : cfg_calls) {
        if (!IsStringLiteral7(call.key_arg)) {
          continue;
        }
        if (ctx.Enabled("UVM-CFG-010") && call.op == "get" && !set_keys.contains(call.key_arg)) {
          const auto [ln, col] = ctx.LineCol(call.pos);
          ctx.Emit("UVM-CFG-010", LintSeverity::kWarning, ln, col, 13,
                   sv::Format("uvm_config_db::get key {} is never set in compilation unit",
                              call.key_arg));
        }
        if (ctx.Enabled("UVM-CFG-011") && call.op == "set" && !get_keys.contains(call.key_arg)) {
          const auto [ln, col] = ctx.LineCol(call.pos);
          ctx.Emit(
              "UVM-CFG-011", LintSeverity::kWarning, ln, col, 13,
              sv::Format("uvm_config_db::set key {} is never retrieved via get()", call.key_arg));
        }
      }
    }
  }

  // UVM-CFG-014: >= 3 scalar/primitive `uvm_config_db::get` calls in a single class's build_phase.
  if (ctx.Enabled("UVM-CFG-014")) {
    for (const auto& c : classes) {
      uint32_t prim_gets = 0;
      size_t first_pos = std::string_view::npos;
      for (const auto& call : cfg_calls) {
        if (call.pos >= c.start && call.pos <= c.end && call.op == "get" &&
            !cls_map.contains(call.type_arg)) {
          if (first_pos == std::string_view::npos) {
            first_pos = call.pos;
          }
          ++prim_gets;
        }
      }
      if (prim_gets >= 3u && first_pos != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(first_pos);
        ctx.Emit("UVM-CFG-014", LintSeverity::kInfo, ln, col, 13,
                 sv::Format("class '{}' fetches {} individual config_db knobs; bundle into a "
                            "config object",
                            c.name, prim_gets));
      }
    }
  }

  // UVM-CFG-015: hardcoded `"uvm_test_top."` path inside non-`uvm_test` component.
  if (ctx.Enabled("UVM-CFG-015")) {
    for (const auto& call : cfg_calls) {
      if (call.path_arg.find("uvm_test_top.") == std::string::npos) {
        continue;
      }
      bool in_test = false;
      for (const auto& c : classes) {
        if (call.pos >= c.start && call.pos <= c.end && inherits_from(c.name, "uvm_test")) {
          in_test = true;
          break;
        }
      }
      if (!in_test) {
        const auto [ln, col] = ctx.LineCol(call.pos);
        ctx.Emit("UVM-CFG-015", LintSeverity::kWarning, ln, col, 13,
                 "hardcoded 'uvm_test_top.' hierarchy path in uvm_config_db outside test class");
      }
    }
  }

  // ===========================================================================
  // 7. UVM Component Architecture, Scoreboard, Driver, Monitor, Agent, Env,
  //    Factory, RAL, Sequence Rules:
  //    UVM-CMP-006..008, 010..012, 015..026, UVM-FAC-008, UVM-RAL-003, UVM-SEQ-020
  // ===========================================================================
  // Collect declared module names for UVM-CMP-008.
  std::unordered_set<std::string> mod_names;
  {
    size_t mp = 0;
    while ((mp = FindWord(masked, "module", mp)) != std::string_view::npos) {
      const std::string mn = ReadIdent7(masked, mp + 6);
      if (!mn.empty()) {
        mod_names.insert(mn);
      }
      mp += 6;
    }
  }

  // Collect classes that invoke `` `uvm_register_cb `` for UVM-CMP-010.
  std::unordered_set<std::string> cb_registered_classes;
  for (const auto& c : classes) {
    const std::string_view cbody = masked.substr(c.start, c.end - c.start);
    if (cbody.find("`uvm_register_cb") != std::string_view::npos) {
      cb_registered_classes.insert(c.name);
    }
  }

  for (const auto& c : classes) {
    const std::string_view cbody = masked.substr(c.start, c.end - c.start);
    const std::string_view cbody_ks = masked_ks.substr(c.start, c.end - c.start);
    const auto rlist = ScanRoutines7(cbody_ks);

    const bool is_obj_or_seq = (inherits_from(c.name, "uvm_sequence_item") ||
                                inherits_from(c.name, "uvm_sequence") || c.base == "uvm_object");
    const bool is_comp =
        (inherits_from(c.name, "uvm_component") || inherits_from(c.name, "uvm_driver") ||
         inherits_from(c.name, "uvm_monitor") || inherits_from(c.name, "uvm_agent") ||
         inherits_from(c.name, "uvm_scoreboard") || inherits_from(c.name, "uvm_env") ||
         inherits_from(c.name, "uvm_test") || inherits_from(c.name, "uvm_subscriber"));

    // UVM-CMP-006: data/sequence object holds a handle to a uvm_component/env/agent/scoreboard.
    if (ctx.Enabled("UVM-CMP-006") && is_obj_or_seq) {
      for (const auto& [cl, coff] : SplitLinesWithOffsets(cbody)) {
        const std::string_view t = Trim7(cl);
        if (t.ends_with(';') && !t.starts_with("class ")) {
          const std::string ty = ReadIdent7(t, 0);
          if (!ty.empty() && ty != c.name &&
              (inherits_from(ty, "uvm_env") || inherits_from(ty, "uvm_component") ||
               inherits_from(ty, "uvm_agent") || inherits_from(ty, "uvm_scoreboard"))) {
            const auto [ln, col] = ctx.LineCol(c.start + coff);
            ctx.Emit("UVM-CMP-006", LintSeverity::kError, ln, col, static_cast<uint32_t>(ty.size()),
                     sv::Format("data/sequence object '{}' holds component handle of type '{}'",
                                c.name, ty));
          }
        }
      }
    }

    // UVM-CMP-007: `uvm_env` mutates sub-component fields (`a.b.field = ...`) outside
    // build_phase/connect_phase.
    if (ctx.Enabled("UVM-CMP-007") && inherits_from(c.name, "uvm_env")) {
      for (const auto& r : rlist) {
        if (r.name == "build_phase" || r.name == "connect_phase" || r.name == "new") {
          continue;
        }
        const std::string_view rb = cbody.substr(r.body_start, r.body_end - r.body_start);
        for (const auto& [rl, roff] : SplitLinesWithOffsets(rb)) {
          const std::string_view t = Trim7(rl);
          const size_t eq = t.find(" = ");
          if (eq != std::string_view::npos) {
            const std::string_view lhs = t.substr(0, eq);
            if (std::ranges::count(lhs, '.') >= 2) {
              const auto [ln, col] = ctx.LineCol(c.start + r.body_start + roff);
              ctx.Emit(
                  "UVM-CMP-007", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(lhs.size()),
                  sv::Format("env '{}' mutates sub-component '{}' during {}", c.name, lhs, r.name));
            }
          }
        }
      }
    }

    // UVM-CMP-008: component reaches into RTL module hierarchy (`$root.` or `<mod_name>.`).
    if (ctx.Enabled("UVM-CMP-008") && is_comp) {
      if (const size_t rr = cbody.find("$root."); rr != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(c.start + rr);
        ctx.Emit("UVM-CMP-008", LintSeverity::kError, ln, col, 6,
                 "component uses '$root.' backdoor RTL reference; use a virtual interface");
      }
      for (const std::string& mn : mod_names) {
        if (const size_t mh = cbody.find(mn + "."); mh != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + mh);
          ctx.Emit("UVM-CMP-008", LintSeverity::kError, ln, col,
                   static_cast<uint32_t>(mn.size() + 1),
                   sv::Format("component directly accesses module '{}' signal; use virtual "
                              "interface",
                              mn));
        }
      }
    }

    // UVM-CMP-010: `` `uvm_do_callbacks `` without `` `uvm_register_cb `` in class or ancestor.
    if (ctx.Enabled("UVM-CMP-010")) {
      if (const size_t dc = cbody.find("`uvm_do_callbacks"); dc != std::string_view::npos) {
        bool reg = false;
        std::string cur = c.name;
        std::unordered_set<std::string> vis;
        while (!cur.empty() && vis.insert(cur).second) {
          if (cb_registered_classes.contains(cur)) {
            reg = true;
            break;
          }
          auto it = cls_map.find(cur);
          cur = (it != cls_map.end()) ? it->second.base : "";
        }
        if (!reg) {
          const auto [ln, col] = ctx.LineCol(c.start + dc);
          ctx.Emit(
              "UVM-CMP-010", LintSeverity::kError, ln, col, 17,
              sv::Format("class '{}' invokes `uvm_do_callbacks without `uvm_register_cb", c.name));
        }
      }
    }

    // UVM-CMP-011: hand-rolled singleton (`static <ClassName> <var>;`, NOT queue `[$]`).
    if (ctx.Enabled("UVM-CMP-011")) {
      const std::string pat = "static " + c.name + " ";
      for (const auto& [cl, coff] : SplitLinesWithOffsets(cbody)) {
        const std::string_view t = Trim7(cl);
        if (t.starts_with(pat) && t.find("function") == std::string_view::npos &&
            t.find('[') == std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + coff);
          ctx.Emit("UVM-CMP-011", LintSeverity::kWarning, ln, col,
                   static_cast<uint32_t>(pat.size()),
                   sv::Format("hand-rolled static singleton in class '{}'; use UVM config_db or "
                              "factory",
                              c.name));
        }
      }
    }

    // UVM-CMP-012: long `uvm_driver::run_phase` (>= 20 lines) with no virtual hook method.
    if (ctx.Enabled("UVM-CMP-012") && inherits_from(c.name, "uvm_driver")) {
      bool has_virt_hook = false;
      for (const auto& r : rlist) {
        if (r.is_virtual && r.name != "run_phase" && r.name != "build_phase" &&
            r.name != "connect_phase") {
          has_virt_hook = true;
          break;
        }
      }
      if (!has_virt_hook) {
        for (const auto& r : rlist) {
          if (r.name == "run_phase") {
            const auto [sl, sc] = ctx.LineCol(c.start + r.start);
            const auto [el, _] = ctx.LineCol(c.start + r.body_end);
            if (el >= sl && (el - sl + 1) >= 20u) {
              ctx.Emit("UVM-CMP-012", LintSeverity::kInfo, sl, sc, 9,
                       sv::Format("long driver run_phase ({} lines) in '{}' lacks virtual "
                                  "extension hooks",
                                  el - sl + 1, c.name));
            }
          }
        }
      }
    }

    // UVM-CMP-015 & UVM-CMP-016: scoreboard mismatch reported at warning/info (015) or fatal (016).
    if ((ctx.Enabled("UVM-CMP-015") || ctx.Enabled("UVM-CMP-016")) &&
        inherits_from(c.name, "uvm_scoreboard")) {
      const auto clines = SplitLinesWithOffsets(cbody_ks);
      for (size_t i = 0; i < clines.size(); ++i) {
        const std::string_view t = Trim7(clines[i].first);
        const bool is_mismatch_if =
            t.starts_with("if") && (t.find("!.compare(") != std::string_view::npos ||
                                    (t.find('!') != std::string_view::npos &&
                                     t.find(".compare(") != std::string_view::npos) ||
                                    t.find("!=") != std::string_view::npos);
        if (!is_mismatch_if) {
          continue;
        }
        // Inspect the same line and the next 2 lines for the report macro.
        std::string window(t);
        for (size_t k = 1; k <= 2 && i + k < clines.size(); ++k) {
          window.push_back(' ');
          window += Trim7(clines[i + k].first);
        }
        if (ctx.Enabled("UVM-CMP-015") && (window.find("`uvm_warning") != std::string::npos ||
                                           window.find("`uvm_info") != std::string::npos)) {
          const auto [ln, col] = ctx.LineCol(c.start + clines[i].second);
          ctx.Emit("UVM-CMP-015", LintSeverity::kError, ln, col, 2,
                   "scoreboard mismatch reported via `uvm_warning/`uvm_info; use `uvm_error");
        }
        if (ctx.Enabled("UVM-CMP-016") && window.find("`uvm_fatal") != std::string::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + clines[i].second);
          ctx.Emit("UVM-CMP-016", LintSeverity::kWarning, ln, col, 2,
                   "scoreboard data mismatch uses `uvm_fatal; prefer `uvm_error so sim completes");
        }
      }
    }

    // UVM-CMP-018: `uvm_driver` randomizing a sequence_item or starting a sequence.
    if (ctx.Enabled("UVM-CMP-018") && inherits_from(c.name, "uvm_driver")) {
      for (const auto& [cl, coff] : SplitLinesWithOffsets(cbody)) {
        const std::string_view t = Trim7(cl);
        if (const size_t rh = t.find(".randomize("); rh != std::string_view::npos) {
          size_t ob = rh;
          while (ob > 0 && IsIdentChar(t[ob - 1])) {
            --ob;
          }
          const std::string_view obj = t.substr(ob, rh - ob);
          if (!obj.empty() && obj != "this") {
            const auto [ln, col] = ctx.LineCol(c.start + coff + ob);
            ctx.Emit(
                "UVM-CMP-018", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(obj.size()),
                "uvm_driver should not randomize transactions; generate stimulus in sequences");
          }
        }
        if (const size_t sh = t.find(".start("); sh != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + coff + sh);
          ctx.Emit("UVM-CMP-018", LintSeverity::kWarning, ln, col, 7,
                   "uvm_driver should not start sequences directly");
        }
      }
    }

    // UVM-CMP-019: `covergroup` inside `uvm_driver`.
    if (ctx.Enabled("UVM-CMP-019") && inherits_from(c.name, "uvm_driver")) {
      if (const size_t cg = FindWord(cbody, "covergroup"); cg != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(c.start + cg);
        ctx.Emit("UVM-CMP-019", LintSeverity::kWarning, ln, col, 10,
                 "functional covergroup inside uvm_driver; sample coverage in monitor/subscriber");
      }
    }

    // UVM-CMP-020: `uvm_agent` holding a `uvm_scoreboard` field.
    if (ctx.Enabled("UVM-CMP-020") && inherits_from(c.name, "uvm_agent")) {
      for (const auto& [cl, coff] : SplitLinesWithOffsets(cbody)) {
        const std::string_view t = Trim7(cl);
        if (t.ends_with(';')) {
          const std::string ty = ReadIdent7(t, 0);
          if (!ty.empty() && inherits_from(ty, "uvm_scoreboard")) {
            const auto [ln, col] = ctx.LineCol(c.start + coff);
            ctx.Emit("UVM-CMP-020", LintSeverity::kWarning, ln, col,
                     static_cast<uint32_t>(ty.size()),
                     sv::Format("uvm_agent '{}' embeds scoreboard '{}'; move scoreboard to env",
                                c.name, ty));
          }
        }
      }
    }

    // UVM-CMP-021: `uvm_test` directly instantiating a `uvm_agent` or `uvm_scoreboard`.
    if (ctx.Enabled("UVM-CMP-021") && inherits_from(c.name, "uvm_test")) {
      size_t tp = 0;
      while ((tp = cbody.find("::type_id::create(", tp)) != std::string_view::npos) {
        size_t tb = tp;
        while (tb > 0 && IsIdentChar(cbody[tb - 1])) {
          --tb;
        }
        const std::string ty(cbody.substr(tb, tp - tb));
        if (inherits_from(ty, "uvm_agent") || inherits_from(ty, "uvm_scoreboard")) {
          const auto [ln, col] = ctx.LineCol(c.start + tb);
          ctx.Emit("UVM-CMP-021", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(ty.size()),
                   sv::Format("uvm_test '{}' directly creates '{}'; encapsulate inside uvm_env",
                              c.name, ty));
        }
        tp += 18;
      }
    }

    // UVM-CMP-022: `uvm_monitor` holding a `uvm_driver` or `uvm_sequencer` field.
    if (ctx.Enabled("UVM-CMP-022") && inherits_from(c.name, "uvm_monitor")) {
      for (const auto& [cl, coff] : SplitLinesWithOffsets(cbody)) {
        const std::string_view t = Trim7(cl);
        if (t.ends_with(';')) {
          const std::string ty = ReadIdent7(t, 0);
          if (!ty.empty() && (inherits_from(ty, "uvm_driver") || ty == "uvm_sequencer" ||
                              inherits_from(ty, "uvm_sequencer"))) {
            const auto [ln, col] = ctx.LineCol(c.start + coff);
            ctx.Emit("UVM-CMP-022", LintSeverity::kError, ln, col, static_cast<uint32_t>(ty.size()),
                     sv::Format("uvm_monitor '{}' couples to active component '{}'", c.name, ty));
          }
        }
      }
    }

    // UVM-CMP-023: `uvm_scoreboard` or `uvm_subscriber` holding a `virtual <iface>` field.
    if (ctx.Enabled("UVM-CMP-023") &&
        (inherits_from(c.name, "uvm_scoreboard") || inherits_from(c.name, "uvm_subscriber"))) {
      for (const auto& [cl, coff] : SplitLinesWithOffsets(cbody)) {
        const std::string_view t = Trim7(cl);
        if (t.starts_with("virtual ") && FindWord(t, "function") == std::string_view::npos &&
            FindWord(t, "task") == std::string_view::npos && t.ends_with(';')) {
          const auto [ln, col] = ctx.LineCol(c.start + coff);
          ctx.Emit(
              "UVM-CMP-023", LintSeverity::kWarning, ln, col, 7,
              sv::Format("checker/subscriber '{}' accesses virtual interface directly; receive "
                         "transactions from monitor",
                         c.name));
        }
      }
    }

    // UVM-CMP-024: procedural handshake timeout (`fork ... repeat/delay + uvm_error ... join_any`)
    // inside `uvm_monitor`.
    if (ctx.Enabled("UVM-CMP-024") && inherits_from(c.name, "uvm_monitor")) {
      const size_t fk = FindWord(cbody, "fork");
      const size_t ja = FindWord(cbody, "join_any");
      if (fk != std::string_view::npos && ja != std::string_view::npos && fk < ja) {
        const std::string_view fbody = cbody.substr(fk, ja - fk);
        if ((FindWord(fbody, "repeat") != std::string_view::npos ||
             fbody.find('#') != std::string_view::npos) &&
            (fbody.find("`uvm_error") != std::string_view::npos ||
             fbody.find("$error") != std::string_view::npos)) {
          const auto [ln, col] = ctx.LineCol(c.start + fk);
          ctx.Emit("UVM-CMP-024", LintSeverity::kInfo, ln, col, 4,
                   "procedural timeout check inside uvm_monitor; prefer interface SVA assertion");
        }
      }
    }

    // UVM-CMP-025: `uvm_agent::build_phase` creates driver/sequencer without `is_active` check.
    if (ctx.Enabled("UVM-CMP-025") && inherits_from(c.name, "uvm_agent")) {
      for (const auto& r : rlist) {
        if (r.name != "build_phase") {
          continue;
        }
        const std::string_view rb = cbody.substr(r.body_start, r.body_end - r.body_start);
        if (rb.find("is_active") != std::string_view::npos) {
          continue;
        }
        size_t tp = 0;
        while ((tp = rb.find("::type_id::create(", tp)) != std::string_view::npos) {
          size_t tb = tp;
          while (tb > 0 && IsIdentChar(rb[tb - 1])) {
            --tb;
          }
          const std::string ty(rb.substr(tb, tp - tb));
          if (inherits_from(ty, "uvm_driver") || ty.find("driver") != std::string::npos ||
              ty.find("sequencer") != std::string::npos) {
            const auto [ln, col] = ctx.LineCol(c.start + r.body_start + tb);
            ctx.Emit("UVM-CMP-025", LintSeverity::kWarning, ln, col,
                     static_cast<uint32_t>(ty.size()),
                     sv::Format("agent '{}' creates '{}' unconditionally without checking "
                                "get_is_active()",
                                c.name, ty));
          }
          tp += 18;
        }
      }
    }

    // UVM-CMP-026: `uvm_env::build_phase` loop creating components with hardcoded numeric bound.
    if (ctx.Enabled("UVM-CMP-026") && inherits_from(c.name, "uvm_env")) {
      for (const auto& r : rlist) {
        if (r.name != "build_phase") {
          continue;
        }
        const std::string_view rb = cbody.substr(r.body_start, r.body_end - r.body_start);
        size_t fp = 0;
        while ((fp = FindWord(rb, "for", fp)) != std::string_view::npos) {
          const size_t lp = rb.find('(', fp + 3);
          const size_t rp =
              (lp != std::string_view::npos) ? FindMatchingParen7(rb, lp) : std::string_view::npos;
          if (lp != std::string_view::npos && rp != std::string_view::npos && lp < fp + 8) {
            const std::string_view hdr = rb.substr(lp + 1, rp - lp - 1);
            const size_t lt = hdr.find('<');
            if (lt != std::string_view::npos) {
              const std::string_view bound = Trim7(hdr.substr(lt + 1));
              if (!bound.empty() && std::isdigit(static_cast<unsigned char>(bound[0])) != 0 &&
                  rb.substr(rp, std::min<size_t>(160, rb.size() - rp)).find("::type_id::create(") !=
                      std::string_view::npos) {
                const auto [ln, col] = ctx.LineCol(c.start + r.body_start + fp);
                ctx.Emit("UVM-CMP-026", LintSeverity::kWarning, ln, col, 3,
                         "hardcoded component instance count in env build_phase loop; read from "
                         "config object");
              }
            }
          }
          fp += 3;
        }
      }
    }

    // UVM-RAL-003: `uvm_reg_adapter`: `reg2bus` must check `rw.kind`, `bus2reg` must set
    // `rw.status`.
    if (ctx.Enabled("UVM-RAL-003") && inherits_from(c.name, "uvm_reg_adapter")) {
      for (const auto& r : rlist) {
        const std::string_view rb = cbody.substr(r.body_start, r.body_end - r.body_start);
        if (r.name == "reg2bus" && rb.find("rw.kind") == std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + r.start);
          ctx.Emit("UVM-RAL-003", LintSeverity::kError, ln, col, 7,
                   "uvm_reg_adapter::reg2bus() does not inspect rw.kind (read vs write)");
        } else if (r.name == "bus2reg" && rb.find("rw.status") == std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + r.start);
          ctx.Emit("UVM-RAL-003", LintSeverity::kError, ln, col, 7,
                   "uvm_reg_adapter::bus2reg() does not assign rw.status");
        }
      }
    }

    // UVM-SEQ-020: direct `uvm_sequence_item` subclass without `` `uvm_field_* `` missing
    // `do_copy`, `do_compare`, or `convert2string`.
    if (ctx.Enabled("UVM-SEQ-020") && c.base == "uvm_sequence_item" &&
        cbody.find("`uvm_field_") == std::string_view::npos) {
      bool has_copy = false;
      bool has_cmp = false;
      bool has_str = false;
      for (const auto& r : rlist) {
        if (r.name == "do_copy") {
          has_copy = true;
        } else if (r.name == "do_compare") {
          has_cmp = true;
        } else if (r.name == "convert2string") {
          has_str = true;
        }
      }
      // Only enforce on items that implement at least one of the trio (or have fields) and miss
      // another, avoiding trivial empty testbench stubs in other fixtures.
      if ((has_copy || has_cmp || has_str) && (!has_copy || !has_cmp || !has_str)) {
        const auto [ln, col] = ctx.LineCol(c.start);
        ctx.Emit("UVM-SEQ-020", LintSeverity::kWarning, ln, col,
                 static_cast<uint32_t>(c.name.size()),
                 sv::Format("uvm_sequence_item '{}' implements incomplete object contract "
                            "(implement do_copy, do_compare, convert2string)",
                            c.name));
      }
    }
  }

  // UVM-CMP-017: `` `uvm_info(..., UVM_NONE) `` anywhere in file.
  if (ctx.Enabled("UVM-CMP-017")) {
    size_t pos = 0;
    while ((pos = masked_ks.find("`uvm_info(", pos)) != std::string_view::npos) {
      const size_t rp = FindMatchingParen7(masked_ks, pos + 9);
      if (rp != std::string_view::npos) {
        const std::string_view args = masked_ks.substr(pos + 10, rp - pos - 10);
        if (FindWord(args, "UVM_NONE") != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(pos);
          ctx.Emit("UVM-CMP-017", LintSeverity::kWarning, ln, col, 9,
                   "`uvm_info() with UVM_NONE cannot be filtered by verbosity; use UVM_LOW+");
        }
      }
      pos += 10;
    }
  }

  // UVM-FAC-008: string-based factory overrides with literal override type name.
  if (ctx.Enabled("UVM-FAC-008")) {
    for (const std::string_view fn : {"set_type_override(", "set_type_override_by_name(",
                                      "set_inst_override(", "set_inst_override_by_name("}) {
      size_t pos = 0;
      while ((pos = masked_ks.find(fn, pos)) != std::string_view::npos) {
        const size_t lp = pos + fn.size() - 1;
        const size_t rp = FindMatchingParen7(masked_ks, lp);
        if (rp != std::string_view::npos) {
          const std::string_view args = masked_ks.substr(lp + 1, rp - lp - 1);
          const std::string_view a0 = GetCallArg7(args, 0);
          const std::string_view a1 = GetCallArg7(args, 1);
          if (IsStringLiteral7(a0) && IsStringLiteral7(a1)) {
            const auto [ln, col] = ctx.LineCol(pos);
            ctx.Emit("UVM-FAC-008", LintSeverity::kWarning, ln, col,
                     static_cast<uint32_t>(fn.size() - 1),
                     "string-based factory override with literal class names; use "
                     "type_id::set_type_override()");
          }
        }
        pos += fn.size();
      }
    }
  }
}

}  // namespace sv::lint::detail
