// Copyright 2026 svlang contributors
// SPDX-License-Identifier: Apache-2.0
//
// Pure-C++23 lint rules — UVM Sequences, RAL, Ports & TLM (36 UVM rules):
//   - UVM-PRT: 001..002 (2)
//   - UVM-RAL: 001..002, 004..009 (8)
//   - UVM-SEQ: 001, 004..019 (17)
//   - UVM-TLM: 001..005, 007, 009..011 (9)

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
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

std::string_view Trim8B(std::string_view s) noexcept {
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

std::string_view TrimAll8B(std::string_view s) noexcept {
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

std::string ReadIdent8B(std::string_view s, size_t pos) {
  while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) {
    ++pos;
  }
  const size_t st = pos;
  while (pos < s.size() && IsIdentChar(s[pos])) {
    ++pos;
  }
  return std::string(s.substr(st, pos - st));
}

size_t FindMatchingParen8B(std::string_view s, size_t lp) noexcept {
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

std::string_view GetCallArg8B(std::string_view args, size_t idx) noexcept {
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
        return Trim8B(args.substr(seg_start, i - seg_start));
      }
      ++cur;
      seg_start = i + 1;
    }
  }
  return {};
}

bool ParseInt8B(std::string_view s, int64_t& out) noexcept {
  s = Trim8B(s);
  if (s.empty()) {
    return false;
  }
  bool neg = false;
  if (s[0] == '-') {
    neg = true;
    s.remove_prefix(1);
    s = Trim8B(s);
  }
  if (s.empty()) {
    return false;
  }
  if (const size_t q = s.find('\''); q != std::string_view::npos && q + 2 <= s.size()) {
    const char base = static_cast<char>(std::tolower(static_cast<unsigned char>(s[q + 1])));
    const std::string_view digits = s.substr(q + 2);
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
    out = neg ? -v : v;
    return true;
  }
  if (s.starts_with("0x") || s.starts_with("0X")) {
    s.remove_prefix(2);
    int64_t v = 0;
    for (const char c : s) {
      if (c == '_') {
        continue;
      }
      int d = -1;
      if (c >= '0' && c <= '9') {
        d = c - '0';
      } else if (c >= 'a' && c <= 'f') {
        d = 10 + (c - 'a');
      } else if (c >= 'A' && c <= 'F') {
        d = 10 + (c - 'A');
      } else {
        return false;
      }
      v = (v * 16) + d;
    }
    out = neg ? -v : v;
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
  out = neg ? -v : v;
  return true;
}

uint32_t CountWord8B(std::string_view text, std::string_view word) noexcept {
  uint32_t n = 0;
  size_t pos = 0;
  while ((pos = FindWord(text, word, pos)) != std::string_view::npos) {
    ++n;
    pos += word.size();
  }
  return n;
}

struct ClassSpan8B {
  std::string name;
  std::string base;
  std::string base_param;
  std::string type_param_name;
  std::string type_param_default;
  size_t start = 0;
  size_t end = 0;
};

std::vector<ClassSpan8B> ScanClasses8B(std::string_view masked) {
  std::vector<ClassSpan8B> out;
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
    ClassSpan8B c;
    c.name = ReadIdent8B(masked, pos + 5);
    c.start = pos;
    c.end = endc;
    const std::string_view hdr = masked.substr(pos, semi - pos);
    const size_t ex = FindWord(hdr, "extends");
    // Class type parameter `#(type T = Def)`.
    const size_t chp = hdr.find("#(");
    if (chp != std::string_view::npos && (ex == std::string_view::npos || chp < ex)) {
      const size_t crp = FindMatchingParen8B(hdr, chp + 1);
      if (crp != std::string_view::npos) {
        const std::string_view pl = hdr.substr(chp + 2, crp - chp - 2);
        if (const size_t tp = FindWord(pl, "type"); tp != std::string_view::npos) {
          c.type_param_name = ReadIdent8B(pl, tp + 4);
          if (const size_t eq = pl.find('=', tp); eq != std::string_view::npos) {
            c.type_param_default = ReadIdent8B(pl, eq + 1);
          }
        }
      }
    }
    if (ex != std::string_view::npos) {
      c.base = ReadIdent8B(hdr, ex + 7);
      const size_t bhp = hdr.find("#(", ex);
      if (bhp != std::string_view::npos) {
        const size_t brp = FindMatchingParen8B(hdr, bhp + 1);
        if (brp != std::string_view::npos) {
          c.base_param = ReadIdent8B(hdr, bhp + 2);
        }
      }
    }
    out.push_back(std::move(c));
    pos = endc + 8;
  }
  return out;
}

struct RoutineSpan8B {
  bool is_func = false;
  std::string name;
  std::string params_raw;
  size_t start = 0;
  size_t body_start = 0;
  size_t body_end = 0;
};

std::vector<RoutineSpan8B> ScanRoutines8B(std::string_view body) {
  std::vector<RoutineSpan8B> out;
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
    if (FindWord(pre, "extern") != std::string_view::npos ||
        FindWord(pre, "pure") != std::string_view::npos) {
      pos = semi + 1;
      continue;
    }
    const size_t en = FindWord(body, is_fn ? "endfunction" : "endtask", semi + 1);
    if (en == std::string_view::npos) {
      pos = semi + 1;
      continue;
    }
    RoutineSpan8B r;
    r.is_func = is_fn;
    r.start = st;
    r.body_start = semi + 1;
    r.body_end = en;
    const std::string_view hdr = body.substr(st + (is_fn ? 8 : 4), semi - st - (is_fn ? 8 : 4));
    const size_t lp = hdr.find('(');
    const size_t rp =
        (lp != std::string_view::npos) ? FindMatchingParen8B(hdr, lp) : std::string_view::npos;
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
    }
    out.push_back(std::move(r));
    pos = en + (is_fn ? 11 : 7);
  }
  return out;
}

}  // namespace

void RunUvmSeqRalTlmRules(LintContext& ctx) {
  const std::string masked_buf = MaskComments(ctx.content, /*mask_strings=*/true);
  const std::string masked_ks_buf = MaskComments(ctx.content, /*mask_strings=*/false);
  const std::string_view masked = masked_buf;
  const std::string_view masked_ks = masked_ks_buf;
  const auto classes = ScanClasses8B(masked);

  std::unordered_map<std::string, ClassSpan8B> cls_map;
  bool has_test_class = false;
  for (const auto& c : classes) {
    cls_map[c.name] = c;
    if (c.base == "uvm_test") {
      has_test_class = true;
    }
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
  // 1. Portability (2): UVM-PRT-001, UVM-PRT-002
  // ===========================================================================
  if (ctx.Enabled("UVM-PRT-001")) {
    for (const std::string_view api :
         {"print_config(", "print_config_with_audit(", "uvm_config_db_options"}) {
      if (const size_t hit = masked.find(api); hit != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(hit);
        ctx.Emit("UVM-PRT-001", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(api.size()),
                 sv::Format("Accellera-only UVM API '{}' is not part of IEEE 1800.2", api));
      }
    }
  }
  if (ctx.Enabled("UVM-PRT-002")) {
    for (const auto& c : classes) {
      if (c.base == "uvm_bit_vector_utils" || c.base == "uvm_reg_cbs_contrib" ||
          c.base.find("_contrib") != std::string::npos) {
        const auto [ln, col] = ctx.LineCol(c.start);
        ctx.Emit("UVM-PRT-002", LintSeverity::kWarning, ln, col,
                 static_cast<uint32_t>(c.base.size()),
                 sv::Format("extending non-standard @uvm-contrib class '{}'", c.base));
      }
    }
  }

  // ===========================================================================
  // 2. RAL (8): UVM-RAL-001, 002, 004, 005, 006, 007, 008, 009
  // ===========================================================================
  // UVM-RAL-002: empty `add_hdl_path("")`.
  if (ctx.Enabled("UVM-RAL-002")) {
    if (const size_t hit = masked_ks.find(".add_hdl_path(\"\")"); hit != std::string_view::npos) {
      const auto [ln, col] = ctx.LineCol(hit);
      ctx.Emit("UVM-RAL-002", LintSeverity::kError, ln, col, 16,
               "add_hdl_path() called with empty HDL path string");
    }
  }

  // Collect register byte widths from `class R extends uvm_reg` (`super.new(name, N)`).
  std::unordered_map<std::string, int64_t> reg_bytes_by_cls;
  for (const auto& c : classes) {
    if (inherits_from(c.name, "uvm_reg") && !inherits_from(c.name, "uvm_reg_block")) {
      const std::string_view cbody = masked_ks.substr(c.start, c.end - c.start);
      if (const size_t sn = cbody.find("super.new("); sn != std::string_view::npos) {
        const size_t rp = FindMatchingParen8B(cbody, sn + 9);
        if (rp != std::string_view::npos) {
          int64_t nb = 0;
          if (ParseInt8B(GetCallArg8B(cbody.substr(sn + 10, rp - sn - 10), 1), nb) && nb > 0) {
            reg_bytes_by_cls[c.name] = nb;
          }
        }
      }
    }
  }

  // Track which `uvm_reg_block` classes are embedded inside another `uvm_reg_block` (for
  // UVM-RAL-004).
  std::unordered_set<std::string> sub_reg_blocks;
  for (const auto& c : classes) {
    if (c.base == "uvm_reg_block") {
      const std::string_view cbody = masked.substr(c.start, c.end - c.start);
      for (const auto& other : classes) {
        if (other.name != c.name && other.base == "uvm_reg_block" &&
            FindWord(cbody, other.name) != std::string_view::npos) {
          sub_reg_blocks.insert(other.name);
        }
      }
    }
  }

  // Per-class RAL checks.
  for (const auto& c : classes) {
    const std::string_view cbody = masked.substr(c.start, c.end - c.start);
    const std::string_view cbody_ks = masked_ks.substr(c.start, c.end - c.start);
    const auto rlist = ScanRoutines8B(cbody_ks);

    // UVM-RAL-001: `<reg>.set(...)` in sequence `body()` without `.update(` or `.write(`.
    if (ctx.Enabled("UVM-RAL-001") && inherits_from(c.name, "uvm_sequence")) {
      for (const auto& r : rlist) {
        if (r.name != "body") {
          continue;
        }
        const std::string_view rb = cbody.substr(r.body_start, r.body_end - r.body_start);
        size_t sp = 0;
        while ((sp = rb.find(".set(", sp)) != std::string_view::npos) {
          size_t ob = sp;
          while (ob > 0 && IsIdentChar(rb[ob - 1])) {
            --ob;
          }
          const std::string obj(rb.substr(ob, sp - ob));
          if (!obj.empty() && rb.find(obj + ".update(") == std::string_view::npos &&
              rb.find(obj + ".write(") == std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(c.start + r.body_start + ob);
            ctx.Emit("UVM-RAL-001", LintSeverity::kWarning, ln, col,
                     static_cast<uint32_t>(obj.size() + 4),
                     sv::Format("'{}.set()' updates only software mirror without update()/write()",
                                obj));
          }
          sp += 5;
        }
      }
    }

    // UVM-RAL-004: top-level `uvm_reg_block` instantiated/built without `.lock_model()`.
    if (ctx.Enabled("UVM-RAL-004") && c.base == "uvm_reg_block" &&
        !sub_reg_blocks.contains(c.name)) {
      if (CountWord8B(masked, c.name) >= 2u &&
          masked.find(".lock_model(") == std::string_view::npos &&
          cbody.find("lock_model(") == std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(c.start);
        ctx.Emit(
            "UVM-RAL-004", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(c.name.size()),
            sv::Format("top-level uvm_reg_block '{}' is never locked via lock_model()", c.name));
      }
    }

    // UVM-RAL-005 (exact offset collision), UVM-RAL-007 (orphan register), UVM-RAL-008 (byte-span
    // overlap) inside `uvm_reg_block`.
    if (c.base == "uvm_reg_block") {
      // Collect register member fields and their declared type/byte width.
      std::unordered_map<std::string, int64_t> field_bytes;
      std::unordered_set<std::string> reg_fields;
      for (const auto& [cl, _] : SplitLinesWithOffsets(cbody)) {
        const std::string_view t = Trim8B(cl);
        if (!t.ends_with(';') || t.starts_with("class ") || t.starts_with("function ")) {
          continue;
        }
        const std::string ty = ReadIdent8B(t, 0);
        const std::string nm = ReadIdent8B(t, ty.size());
        if (!ty.empty() && !nm.empty() &&
            (inherits_from(ty, "uvm_reg") || ty.find("reg") != std::string::npos) &&
            ty != "uvm_reg_map" && ty != "uvm_reg_block") {
          reg_fields.insert(nm);
          if (auto it = reg_bytes_by_cls.find(ty); it != reg_bytes_by_cls.end()) {
            field_bytes[nm] = it->second;
          }
        }
      }
      for (const auto& r : rlist) {
        if (r.name != "build") {
          continue;
        }
        const std::string_view rb = cbody_ks.substr(r.body_start, r.body_end - r.body_start);
        // Check `reg = new("name", N)` byte-width overrides.
        for (const std::string& rf : reg_fields) {
          const std::string pat = rf + " = new(";
          if (const size_t np = rb.find(pat); np != std::string_view::npos) {
            const size_t rp = FindMatchingParen8B(rb, np + pat.size() - 1);
            if (rp != std::string_view::npos) {
              int64_t nb = 0;
              if (ParseInt8B(GetCallArg8B(rb.substr(np + pat.size(), rp - np - pat.size()), 1),
                             nb) &&
                  nb > 0) {
                field_bytes[rf] = nb;
              }
            }
          }
        }
        // Scan `.add_reg(reg, offset, ...)` calls.
        struct MappedReg {
          std::string name;
          int64_t lo = 0;
          int64_t hi = 0;
          size_t pos = 0;
        };
        std::vector<MappedReg> mapped;
        std::unordered_set<std::string> mapped_names;
        size_t ap = 0;
        while ((ap = rb.find(".add_reg(", ap)) != std::string_view::npos) {
          const size_t rp = FindMatchingParen8B(rb, ap + 8);
          if (rp != std::string_view::npos) {
            const std::string_view args = rb.substr(ap + 9, rp - ap - 9);
            const std::string rname(GetCallArg8B(args, 0));
            const std::string_view off_s = GetCallArg8B(args, 1);
            mapped_names.insert(rname);
            int64_t off = 0;
            if (ParseInt8B(off_s, off)) {
              const int64_t width = field_bytes.contains(rname) ? field_bytes[rname] : 1;
              const int64_t hi = off + width - 1;
              for (const auto& prev : mapped) {
                if (prev.lo == off && ctx.Enabled("UVM-RAL-005")) {
                  const auto [ln, col] = ctx.LineCol(c.start + r.body_start + ap);
                  ctx.Emit("UVM-RAL-005", LintSeverity::kError, ln, col, 8,
                           sv::Format("RAL address collision: '{}' and '{}' both mapped at "
                                      "offset {}",
                                      prev.name, rname, off_s));
                } else if (ctx.Enabled("UVM-RAL-008") && prev.lo <= hi && off <= prev.hi) {
                  const auto [ln, col] = ctx.LineCol(c.start + r.body_start + ap);
                  ctx.Emit("UVM-RAL-008", LintSeverity::kError, ln, col, 8,
                           sv::Format("RAL byte-interval overlap: '{}' [{}:{}] overlaps '{}' "
                                      "[{}:{}]",
                                      rname, off, hi, prev.name, prev.lo, prev.hi));
                }
              }
              mapped.push_back(MappedReg{.name = rname, .lo = off, .hi = hi, .pos = ap});
            }
          }
          ap += 9;
        }
        // UVM-RAL-007: created register never mapped with `.add_reg(`.
        if (ctx.Enabled("UVM-RAL-007") && !mapped_names.empty()) {
          for (const std::string& rf : reg_fields) {
            if (!mapped_names.contains(rf) && (rb.find(rf + " = ") != std::string_view::npos ||
                                               rb.find(rf + "=") != std::string_view::npos)) {
              const auto [ln, col] = ctx.LineCol(c.start + r.start);
              ctx.Emit("UVM-RAL-007", LintSeverity::kWarning, ln, col,
                       static_cast<uint32_t>(rf.size()),
                       sv::Format("register '{}' is created in {}::build() but never added to map",
                                  rf, c.name));
            }
          }
        }
      }
    }

    // UVM-RAL-006: overlapping `uvm_reg_field::configure(this, size, lsb_pos, ...)` bit slices.
    if (ctx.Enabled("UVM-RAL-006") && inherits_from(c.name, "uvm_reg")) {
      for (const auto& r : rlist) {
        if (r.name != "build") {
          continue;
        }
        const std::string_view rb = cbody_ks.substr(r.body_start, r.body_end - r.body_start);
        std::vector<std::pair<int64_t, int64_t>> slices;
        size_t cp = 0;
        while ((cp = rb.find(".configure(", cp)) != std::string_view::npos) {
          const size_t rp = FindMatchingParen8B(rb, cp + 10);
          if (rp != std::string_view::npos) {
            const std::string_view args = rb.substr(cp + 11, rp - cp - 11);
            int64_t sz = 0;
            int64_t lsb = 0;
            if (ParseInt8B(GetCallArg8B(args, 1), sz) && ParseInt8B(GetCallArg8B(args, 2), lsb) &&
                sz > 0) {
              const int64_t msb = lsb + sz - 1;
              for (const auto& [plo, phi] : slices) {
                if (plo <= msb && lsb <= phi) {
                  const auto [ln, col] = ctx.LineCol(c.start + r.body_start + cp);
                  ctx.Emit("UVM-RAL-006", LintSeverity::kError, ln, col, 10,
                           sv::Format("overlapping register field bit slice [{}:{}] with [{}:{}]",
                                      msb, lsb, phi, plo));
                  break;
                }
              }
              slices.emplace_back(lsb, msb);
            }
          }
          cp += 11;
        }
      }
    }

    // UVM-RAL-009: `uvm_reg_predictor` field declared in `uvm_env` without `<pred>.map =` in
    // `connect_phase`.
    if (ctx.Enabled("UVM-RAL-009") && inherits_from(c.name, "uvm_env")) {
      for (const auto& [cl, coff] : SplitLinesWithOffsets(cbody)) {
        const std::string_view t = Trim8B(cl);
        if (t.starts_with("uvm_reg_predictor") && t.ends_with(';')) {
          const std::string_view decl = Trim8B(t.substr(0, t.size() - 1));
          size_t e = decl.size();
          while (e > 0 && IsIdentChar(decl[e - 1])) {
            --e;
          }
          const std::string pname(decl.substr(e));
          if (!pname.empty() && cbody.find(pname + ".map") == std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(c.start + coff);
            ctx.Emit("UVM-RAL-009", LintSeverity::kError, ln, col,
                     static_cast<uint32_t>(pname.size()),
                     sv::Format("uvm_reg_predictor '{}' has no '.map' assignment in connect_phase",
                                pname));
          }
        }
      }
    }
  }

  // ===========================================================================
  // 3. Sequences (17): UVM-SEQ-001, 004..019
  // ===========================================================================
  // Collect `` `uvm_declare_p_sequencer(ExpectedSqr) `` per sequence class for UVM-SEQ-017.
  std::unordered_map<std::string, std::string> p_seqr_of_seq;
  for (const auto& c : classes) {
    const std::string_view cbody = masked.substr(c.start, c.end - c.start);
    if (const size_t dp = cbody.find("`uvm_declare_p_sequencer("); dp != std::string_view::npos) {
      const size_t rp = FindMatchingParen8B(cbody, dp + 24);
      if (rp != std::string_view::npos) {
        p_seqr_of_seq[c.name] = std::string(Trim8B(cbody.substr(dp + 25, rp - dp - 25)));
      }
    }
  }

  for (const auto& c : classes) {
    const std::string_view cbody = masked.substr(c.start, c.end - c.start);
    const std::string_view cbody_ks = masked_ks.substr(c.start, c.end - c.start);
    const auto rlist = ScanRoutines8B(cbody_ks);
    const bool is_seq = inherits_from(c.name, "uvm_sequence");
    const bool is_item = inherits_from(c.name, "uvm_sequence_item");
    const auto [cls_ln, cls_col] = ctx.LineCol(c.start);

    // UVM-SEQ-001: `virtual <iface>` inside `uvm_sequence`.
    if (ctx.Enabled("UVM-SEQ-001") && is_seq) {
      for (const auto& [cl, coff] : SplitLinesWithOffsets(cbody)) {
        const std::string_view t = Trim8B(cl);
        if (t.starts_with("virtual ") && t.ends_with(';') &&
            FindWord(t, "function") == std::string_view::npos &&
            FindWord(t, "task") == std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + coff);
          ctx.Emit("UVM-SEQ-001", LintSeverity::kError, ln, col, 7,
                   sv::Format("sequence '{}' directly declares virtual interface; access pins "
                              "through driver",
                              c.name));
        }
      }
    }

    // UVM-SEQ-008: `uvm_sequence_item::new(string name)` missing default value.
    if (ctx.Enabled("UVM-SEQ-008") && is_item) {
      for (const auto& r : rlist) {
        if (r.name == "new" && !r.params_raw.empty() &&
            r.params_raw.find('=') == std::string::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + r.start);
          std::optional<LintFix> fix;
          const size_t lp = cbody.find('(', r.start);
          const size_t rp = (lp != std::string_view::npos) ? FindMatchingParen8B(cbody, lp)
                                                           : std::string_view::npos;
          if (lp != std::string_view::npos && rp != std::string_view::npos && rp < r.body_start) {
            fix = MakeFix("Add default constructor string argument", c.start + rp, 0,
                          sv::Format(" = \"{}\"", c.name), FixSafety::kUnsafe);
          }
          ctx.Emit("UVM-SEQ-008", LintSeverity::kError, ln, col, 3,
                   sv::Format("uvm_sequence_item '{}' constructor 'new(string name)' requires a "
                              "default value for factory creation",
                              c.name),
                   std::move(fix));
        }
      }
    }

    // UVM-SEQ-014 (unused sequence) & UVM-SEQ-015 (unused sequence_item) when a `uvm_test` exists.
    if (has_test_class && (ctx.Enabled("UVM-SEQ-014") || ctx.Enabled("UVM-SEQ-015"))) {
      // Count references outside class `c`'s own definition (including `endclass : <name>` label).
      const size_t end_eol = masked.find('\n', c.end);
      const std::string_view full_c = masked.substr(
          c.start, (end_eol == std::string_view::npos ? masked.size() : end_eol) - c.start);
      const uint32_t total_refs = CountWord8B(masked, c.name);
      const uint32_t self_refs = CountWord8B(full_c, c.name);
      if (total_refs <= self_refs) {
        if (ctx.Enabled("UVM-SEQ-014") && is_seq) {
          ctx.Emit(
              "UVM-SEQ-014", LintSeverity::kWarning, cls_ln, cls_col,
              static_cast<uint32_t>(c.name.size()),
              sv::Format("sequence '{}' is never instantiated or started in testbench", c.name));
        }
        if (ctx.Enabled("UVM-SEQ-015") && is_item) {
          ctx.Emit(
              "UVM-SEQ-015", LintSeverity::kWarning, cls_ln, cls_col,
              static_cast<uint32_t>(c.name.size()),
              sv::Format("sequence_item '{}' is never referenced outside its own class", c.name));
        }
      }
    }

    // UVM-SEQ-016: sequence fetches a `uvm_sequencer` handle from `uvm_config_db`.
    if (ctx.Enabled("UVM-SEQ-016") && is_seq) {
      size_t pos = 0;
      while ((pos = cbody.find("uvm_config_db#(", pos)) != std::string_view::npos) {
        const size_t rp = FindMatchingParen8B(cbody, pos + 14);
        if (rp != std::string_view::npos) {
          const std::string ty = std::string(Trim8B(cbody.substr(pos + 15, rp - pos - 15)));
          if (inherits_from(ty, "uvm_sequencer")) {
            const auto [ln, col] = ctx.LineCol(c.start + pos);
            ctx.Emit("UVM-SEQ-016", LintSeverity::kWarning, ln, col, 13,
                     sv::Format("sequence '{}' fetches sequencer '{}' from uvm_config_db; bind "
                                "via virtual sequencer",
                                c.name, ty));
          }
        }
        pos += 15;
      }
    }

    // UVM-SEQ-019: virtual sequencer (`uvm_sequencer` with sub-sequencer fields) where a
    // sub-sequencer field is never assigned via `.<field> =` anywhere in the file.
    if (ctx.Enabled("UVM-SEQ-019") && inherits_from(c.name, "uvm_sequencer")) {
      for (const auto& [cl, coff] : SplitLinesWithOffsets(cbody)) {
        const std::string_view t = Trim8B(cl);
        if (!t.ends_with(';') || t.starts_with("class ") || t.starts_with("function ")) {
          continue;
        }
        const std::string ty = ReadIdent8B(t, 0);
        const std::string nm = ReadIdent8B(t, ty.size());
        if (!ty.empty() && !nm.empty() && ty != c.name && inherits_from(ty, "uvm_sequencer")) {
          if (masked.find("." + nm + " =") == std::string_view::npos &&
              masked.find("." + nm + "=") == std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(c.start + coff);
            ctx.Emit("UVM-SEQ-019", LintSeverity::kError, ln, col, static_cast<uint32_t>(nm.size()),
                     sv::Format("sub-sequencer handle '{}::{}' is never connected in connect_phase",
                                c.name, nm));
          }
        }
      }
    }

    // Routine-level sequence checks: UVM-SEQ-004, 005, 006, 007, 009, 010, 011, 012, 017, 018.
    for (const auto& r : rlist) {
      const std::string_view rb = cbody.substr(r.body_start, r.body_end - r.body_start);
      const auto [r_ln, r_col] = ctx.LineCol(c.start + r.start);

      if (is_seq) {
        // UVM-SEQ-005: empty `body()` task.
        if (ctx.Enabled("UVM-SEQ-005") && r.name == "body" && TrimAll8B(rb).empty()) {
          ctx.Emit("UVM-SEQ-005", LintSeverity::kWarning, r_ln, r_col, 4,
                   sv::Format("sequence '{}::body()' is empty", c.name));
        }

        // UVM-SEQ-004: early `return` between `start_item(` and `finish_item(` (skip overriding
        // `start_item` itself!).
        if (ctx.Enabled("UVM-SEQ-004") && r.name != "start_item" && r.name != "finish_item") {
          bool started = false;
          for (const auto& [bl, boff] : SplitLinesWithOffsets(rb)) {
            const std::string_view t = Trim8B(bl);
            if (t.find("start_item(") != std::string_view::npos &&
                t.find("super.start_item(") == std::string_view::npos) {
              started = true;
            } else if (t.find("finish_item(") != std::string_view::npos) {
              started = false;
            } else if (started && FindWord(t, "return") != std::string_view::npos) {
              const auto [ln, col] = ctx.LineCol(c.start + r.body_start + boff);
              ctx.Emit("UVM-SEQ-004", LintSeverity::kError, ln, col, 6,
                       "early 'return' after start_item() before finish_item() hangs sequencer");
            }
          }
        }

        // UVM-SEQ-006: unchecked `get_response(` in sequence body.
        if (ctx.Enabled("UVM-SEQ-006") && r.name == "body") {
          if (const size_t gr = rb.find("get_response(");
              gr != std::string_view::npos && rb.find("join_any") == std::string_view::npos &&
              cbody.find("response_handler") == std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(c.start + r.body_start + gr);
            ctx.Emit("UVM-SEQ-006", LintSeverity::kWarning, ln, col, 12,
                     "blocking get_response() risks deadlock if driver omits put_response()");
          }
        }

        // UVM-SEQ-009: `finish_item(` without preceding `start_item(`.
        if (ctx.Enabled("UVM-SEQ-009") && r.name == "body") {
          if (const size_t fi = rb.find("finish_item(");
              fi != std::string_view::npos && rb.find("start_item(") == std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(c.start + r.body_start + fi);
            ctx.Emit("UVM-SEQ-009", LintSeverity::kError, ln, col, 11,
                     "finish_item() called without preceding start_item()");
          }
        }

        // UVM-SEQ-010: direct `req = new()` inside `body()` instead of `type_id::create()`.
        if (ctx.Enabled("UVM-SEQ-010") && r.name == "body") {
          if (const size_t nw = rb.find("= new("); nw != std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(c.start + r.body_start + nw);
            ctx.Emit("UVM-SEQ-010", LintSeverity::kWarning, ln, col, 6,
                     "sequence item instantiated via new(); use type_id::create() for factory");
          }
        }

        // UVM-SEQ-011: `void'($cast(p_sequencer, m_sequencer))`.
        if (ctx.Enabled("UVM-SEQ-011")) {
          if (const size_t pc = rb.find("void'($cast(p_sequencer"); pc != std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(c.start + r.body_start + pc);
            ctx.Emit("UVM-SEQ-011", LintSeverity::kError, ln, col, 11,
                     "unchecked $cast to p_sequencer wrapped in void'()");
          }
        }

        // UVM-SEQ-018: `starting_phase.raise_objection` / `drop_objection` without `starting_phase
        // != null` guard.
        if (ctx.Enabled("UVM-SEQ-018") && rb.find("starting_phase.") != std::string_view::npos &&
            rb.find("starting_phase != null") == std::string_view::npos &&
            rb.find("starting_phase == null") == std::string_view::npos) {
          std::vector<TextEdit> edits;
          size_t first_sp = std::string_view::npos;
          for (const auto& [bl, boff] : SplitLinesWithOffsets(rb)) {
            const size_t hit = bl.find("starting_phase.");
            if (hit != std::string_view::npos) {
              if (first_sp == std::string_view::npos) {
                first_sp = boff + hit;
              }
              edits.push_back(TextEdit{
                  .byte_offset = static_cast<uint32_t>(c.start + r.body_start + boff + hit),
                  .byte_length = 0,
                  .replacement = "if (starting_phase != null) ",
              });
            }
          }
          const auto [ln, col] = ctx.LineCol(c.start + r.body_start +
                                             (first_sp == std::string_view::npos ? 0 : first_sp));
          ctx.Emit(
              "UVM-SEQ-018", LintSeverity::kError, ln, col, 14,
              "unguarded starting_phase dereference; check 'if (starting_phase != null)'",
              MakeMultiFix("Guard starting_phase dereference with 'if (starting_phase != null)'",
                           std::move(edits), FixSafety::kUnsafe));
        }
      }

      // Check `.start(...)` calls inside any routine: UVM-SEQ-007, UVM-SEQ-012, UVM-SEQ-017.
      if (rb.find(".start(") != std::string_view::npos) {
        // Collect local & class variable type bindings for UVM-SEQ-017.
        std::unordered_map<std::string, std::string> var_types;
        auto scan_decls = [&](std::string_view src) {
          for (const auto& [dl, _] : SplitLinesWithOffsets(src)) {
            const std::string_view t = Trim8B(dl);
            if (!t.ends_with(';') || t.starts_with("class ") || t.starts_with("function ") ||
                t.starts_with("task ")) {
              continue;
            }
            const std::string ty = ReadIdent8B(t, 0);
            if (cls_map.contains(ty)) {
              const std::string vn = ReadIdent8B(t, ty.size());
              if (!vn.empty()) {
                var_types[vn] = ty;
              }
            }
          }
        };
        scan_decls(cbody);
        scan_decls(rb);

        size_t sp = 0;
        while ((sp = rb.find(".start(", sp)) != std::string_view::npos) {
          size_t ob = sp;
          while (ob > 0 && IsIdentChar(rb[ob - 1])) {
            --ob;
          }
          const std::string seq_var(rb.substr(ob, sp - ob));
          const size_t rp = FindMatchingParen8B(rb, sp + 6);
          if (rp != std::string_view::npos) {
            const std::string_view args = rb.substr(sp + 7, rp - sp - 7);
            const std::string_view sqr_arg = GetCallArg8B(args, 0);
            const std::string_view prio_arg = GetCallArg8B(args, 2);
            const auto [ln, col] = ctx.LineCol(c.start + r.body_start + sp);
            if (ctx.Enabled("UVM-SEQ-012") && sqr_arg == "null") {
              ctx.Emit("UVM-SEQ-012", LintSeverity::kError, ln, col, 6,
                       "sequence started with 'null' sequencer handle");
            }
            if (ctx.Enabled("UVM-SEQ-007") && !prio_arg.empty()) {
              int64_t pv = 0;
              if (ParseInt8B(prio_arg, pv) && pv < -1) {
                ctx.Emit("UVM-SEQ-007", LintSeverity::kError, ln, col, 6,
                         sv::Format("invalid negative sequence priority {} in .start()", pv));
              }
            }
            if (ctx.Enabled("UVM-SEQ-017") && var_types.contains(seq_var) &&
                var_types.contains(std::string(sqr_arg))) {
              const std::string& seq_cls = var_types[seq_var];
              const std::string& sqr_cls = var_types[std::string(sqr_arg)];
              if (auto it = p_seqr_of_seq.find(seq_cls);
                  it != p_seqr_of_seq.end() && !inherits_from(sqr_cls, it->second)) {
                ctx.Emit("UVM-SEQ-017", LintSeverity::kError, ln, col, 6,
                         sv::Format("sequence '{}' requires p_sequencer '{}' but started on "
                                    "incompatible '{}'",
                                    seq_cls, it->second, sqr_cls));
              }
            }
          }
          sp += 7;
        }
      }
    }
  }

  // UVM-SEQ-013: mismatched TLM / seq_item_port connect item types (`a.p.connect(b.e)`).
  if (ctx.Enabled("UVM-SEQ-013")) {
    // Map `(class_name, port_name) -> item_type_param` (resolving generic `#(type T = ...)`).
    std::map<std::pair<std::string, std::string>, std::string> port_item_type;
    // Map `(class_name, member_name) -> (member_class, explicit_type_param)`.
    std::map<std::pair<std::string, std::string>, std::pair<std::string, std::string>> member_types;
    for (const auto& c : classes) {
      const std::string_view cbody = masked.substr(c.start, c.end - c.start);
      for (const auto& [cl, _] : SplitLinesWithOffsets(cbody)) {
        const std::string_view t = Trim8B(cl);
        if (!t.ends_with(';') || t.starts_with("class ")) {
          continue;
        }
        const std::string ty = ReadIdent8B(t, 0);
        std::string param;
        size_t after_ty = ty.size();
        if (const size_t hp = t.find("#("); hp != std::string_view::npos && hp < ty.size() + 3) {
          const size_t rp = FindMatchingParen8B(t, hp + 1);
          if (rp != std::string_view::npos) {
            param = ReadIdent8B(t, hp + 2);
            after_ty = rp + 1;
          }
        }
        const std::string mname = ReadIdent8B(t, after_ty);
        if (mname.empty()) {
          continue;
        }
        if (ty.starts_with("uvm_") &&
            (ty.find("port") != std::string::npos || ty.find("export") != std::string::npos) &&
            !param.empty()) {
          port_item_type[{c.name, mname}] = param;
        } else if (cls_map.contains(ty)) {
          member_types[{c.name, mname}] = {ty, param};
        }
      }
    }
    auto resolve_port_type = [&](const std::string& owner_cls, const std::string& obj,
                                 const std::string& port) -> std::string {
      auto mit = member_types.find({owner_cls, obj});
      if (mit == member_types.end()) {
        return {};
      }
      const std::string& mcls = mit->second.first;
      const std::string& mparam = mit->second.second;
      auto pit = port_item_type.find({mcls, port});
      if (pit == port_item_type.end()) {
        return {};
      }
      std::string pt = pit->second;
      if (auto cit = cls_map.find(mcls);
          cit != cls_map.end() && pt == cit->second.type_param_name) {
        pt = !mparam.empty() ? mparam : cit->second.type_param_default;
      }
      return pt;
    };
    for (const auto& c : classes) {
      const std::string_view cbody = masked.substr(c.start, c.end - c.start);
      size_t cp = 0;
      while ((cp = cbody.find(".connect(", cp)) != std::string_view::npos) {
        // Parse `<lhs_obj>.<lhs_port>.connect(<rhs_obj>.<rhs_port>)`.
        size_t p1 = cp;
        while (p1 > 0 && IsIdentChar(cbody[p1 - 1])) {
          --p1;
        }
        const std::string lhs_port(cbody.substr(p1, cp - p1));
        if (p1 > 0 && cbody[p1 - 1] == '.') {
          size_t o1 = p1 - 1;
          while (o1 > 0 && IsIdentChar(cbody[o1 - 1])) {
            --o1;
          }
          const std::string lhs_obj(cbody.substr(o1, p1 - 1 - o1));
          const size_t rp = FindMatchingParen8B(cbody, cp + 8);
          if (rp != std::string_view::npos) {
            const std::string_view rhs = Trim8B(cbody.substr(cp + 9, rp - cp - 9));
            if (const size_t rd = rhs.find('.'); rd != std::string_view::npos) {
              const std::string rhs_obj(rhs.substr(0, rd));
              const std::string rhs_port = ReadIdent8B(rhs, rd + 1);
              const std::string lt = resolve_port_type(c.name, lhs_obj, lhs_port);
              const std::string rt = resolve_port_type(c.name, rhs_obj, rhs_port);
              if (!lt.empty() && !rt.empty() && lt != rt) {
                const auto [ln, col] = ctx.LineCol(c.start + o1);
                ctx.Emit("UVM-SEQ-013", LintSeverity::kError, ln, col, 7,
                         sv::Format("TLM/sequencer port type mismatch: '{}.{}' ({}) connected to "
                                    "'{}.{}' ({})",
                                    lhs_obj, lhs_port, lt, rhs_obj, rhs_port, rt));
              }
            }
          }
        }
        cp += 9;
      }
    }
  }

  // ===========================================================================
  // 4. TLM (9): UVM-TLM-001..005, 007, 009..011
  // ===========================================================================
  for (const auto& c : classes) {
    const std::string_view cbody = masked.substr(c.start, c.end - c.start);
    const auto rlist = ScanRoutines8B(cbody);

    // UVM-TLM-001 (unconnected analysis/TLM port) & UVM-TLM-003 (unconnected driver pull port) &
    // UVM-TLM-005 (connected analysis FIFO never drained).
    for (const auto& [cl, coff] : SplitLinesWithOffsets(cbody)) {
      const std::string_view t = Trim8B(cl);
      if (!t.ends_with(';') || t.starts_with("class ")) {
        continue;
      }
      const std::string ty = ReadIdent8B(t, 0);
      size_t after = ty.size();
      if (const size_t hp = t.find("#("); hp != std::string_view::npos && hp < ty.size() + 3) {
        const size_t rp = FindMatchingParen8B(t, hp + 1);
        if (rp != std::string_view::npos) {
          after = rp + 1;
        }
      }
      const std::string pname = ReadIdent8B(t, after);
      if (pname.empty()) {
        continue;
      }
      if (ty == "uvm_analysis_port" && ctx.Enabled("UVM-TLM-001")) {
        const bool connected_ext = std::ranges::find(ctx.options.external_tlm_connects, pname) !=
                                   ctx.options.external_tlm_connects.end();
        if (!connected_ext && masked.find(pname + ".connect(") == std::string_view::npos &&
            masked.find(pname + ".write(") == std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + coff);
          ctx.Emit("UVM-TLM-001", LintSeverity::kWarning, ln, col,
                   static_cast<uint32_t>(pname.size()),
                   sv::Format("TLM port '{}::{}' is never connected", c.name, pname));
        }
      }
      if (ty == "uvm_seq_item_pull_port" && ctx.Enabled("UVM-TLM-003")) {
        const bool connected_ext = std::ranges::find(ctx.options.external_tlm_connects, pname) !=
                                   ctx.options.external_tlm_connects.end();
        if (!connected_ext && masked.find(pname + ".connect(") == std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + coff);
          ctx.Emit("UVM-TLM-003", LintSeverity::kError, ln, col,
                   static_cast<uint32_t>(pname.size()),
                   sv::Format("driver pull port '{}::{}' is never connected in connect_phase",
                              c.name, pname));
        }
      }
      if (ty == "uvm_tlm_analysis_fifo" && ctx.Enabled("UVM-TLM-005")) {
        const bool is_connected =
            (masked.find("." + pname + ".analysis_export") != std::string_view::npos ||
             masked.find(pname + ".analysis_export") != std::string_view::npos);
        const bool is_drained = (cbody.find(pname + ".get(") != std::string_view::npos ||
                                 cbody.find(pname + ".try_get(") != std::string_view::npos ||
                                 cbody.find(pname + ".peek(") != std::string_view::npos ||
                                 cbody.find(pname + ".try_peek(") != std::string_view::npos);
        if (is_connected && !is_drained) {
          const auto [ln, col] = ctx.LineCol(c.start + coff);
          ctx.Emit("UVM-TLM-005", LintSeverity::kWarning, ln, col,
                   static_cast<uint32_t>(pname.size()),
                   sv::Format("connected uvm_tlm_analysis_fifo '{}' is never drained in {}", pname,
                              c.name));
        }
      }
    }

    // UVM-TLM-002: unchecked `fifo.try_get(...)` standalone statement.
    if (ctx.Enabled("UVM-TLM-002")) {
      for (const auto& [cl, coff] : SplitLinesWithOffsets(cbody)) {
        const std::string_view t = Trim8B(cl);
        if (t.find(".try_get(") != std::string_view::npos &&
            t.find("void'(") == std::string_view::npos &&
            FindWord(t, "if") == std::string_view::npos &&
            FindWord(t, "while") == std::string_view::npos &&
            t.find('=') == std::string_view::npos &&
            FindWord(t, "return") == std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + coff);
          ctx.Emit("UVM-TLM-002", LintSeverity::kWarning, ln, col, 7,
                   "TLM try_get() return value is ignored");
        }
      }
    }

    // UVM-TLM-004: in-place mutation of transaction `t` inside `uvm_subscriber::write(T t)`.
    if (ctx.Enabled("UVM-TLM-004") && inherits_from(c.name, "uvm_subscriber")) {
      for (const auto& r : rlist) {
        if (r.name != "write") {
          continue;
        }
        size_t pe = r.params_raw.size();
        while (pe > 0 && !IsIdentChar(r.params_raw[pe - 1])) {
          --pe;
        }
        size_t pb = pe;
        while (pb > 0 && IsIdentChar(r.params_raw[pb - 1])) {
          --pb;
        }
        const std::string arg(r.params_raw.substr(pb, pe - pb));
        if (arg.empty()) {
          continue;
        }
        const std::string_view rb = cbody.substr(r.body_start, r.body_end - r.body_start);
        for (const auto& [bl, boff] : SplitLinesWithOffsets(rb)) {
          const std::string_view t = Trim8B(bl);
          const size_t hit = FindWord(t, arg);
          const size_t eq = t.find('=');
          if (hit != std::string_view::npos && hit + arg.size() < t.size() &&
              t[hit + arg.size()] == '.' && eq != std::string_view::npos && hit < eq &&
              (eq + 1 >= t.size() || t[eq + 1] != '=')) {
            const auto [ln, col] = ctx.LineCol(c.start + r.body_start + boff + hit);
            ctx.Emit("UVM-TLM-004", LintSeverity::kError, ln, col,
                     static_cast<uint32_t>(arg.size() + 1),
                     sv::Format("subscriber write() mutates broadcasted transaction '{}' in-place",
                                arg));
          }
        }
      }
    }

    // UVM-TLM-007: mutating `tr.<field> =` after `ap.write(tr)` in the same routine.
    if (ctx.Enabled("UVM-TLM-007") && cbody.find("uvm_analysis_port") != std::string_view::npos) {
      for (const auto& r : rlist) {
        const std::string_view rb = cbody.substr(r.body_start, r.body_end - r.body_start);
        size_t wp = 0;
        while ((wp = rb.find(".write(", wp)) != std::string_view::npos) {
          const size_t rp = FindMatchingParen8B(rb, wp + 6);
          if (rp != std::string_view::npos) {
            const std::string tr = std::string(Trim8B(rb.substr(wp + 7, rp - wp - 7)));
            if (!tr.empty() && std::ranges::all_of(tr, IsIdentChar)) {
              const std::string_view after = rb.substr(rp + 1);
              for (const auto& [al, aoff] : SplitLinesWithOffsets(after)) {
                const std::string_view t = Trim8B(al);
                if (t.find(tr + " = ") != std::string_view::npos) {
                  break;  // Re-allocated / reassigned handle.
                }
                const size_t mp = t.find(tr + ".");
                const size_t eq = t.find('=');
                if (mp != std::string_view::npos && eq != std::string_view::npos && mp < eq &&
                    (eq + 1 >= t.size() || t[eq + 1] != '=')) {
                  const auto [ln, col] = ctx.LineCol(c.start + r.body_start + rp + 1 + aoff + mp);
                  ctx.Emit("UVM-TLM-007", LintSeverity::kError, ln, col,
                           static_cast<uint32_t>(tr.size()),
                           sv::Format("transaction '{}' mutated in-place after analysis port "
                                      ".write() (aliasing subscribers)",
                                      tr));
                  break;
                }
              }
            }
          }
          wp += 7;
        }
      }
    }

    // UVM-TLM-009: blocking/forking inside observer `write*` callback (in `uvm_subscriber` or class
    // with `uvm_analysis_imp*`, NOT `uvm_driver`).
    if (ctx.Enabled("UVM-TLM-009") && !inherits_from(c.name, "uvm_driver") &&
        (inherits_from(c.name, "uvm_subscriber") ||
         cbody.find("uvm_analysis_imp") != std::string_view::npos)) {
      for (const auto& r : rlist) {
        if (r.name == "write" || r.name.starts_with("write_")) {
          const std::string_view rb = cbody.substr(r.body_start, r.body_end - r.body_start);
          const auto [ln, col] = ctx.LineCol(c.start + r.start);
          if (!r.is_func) {
            ctx.Emit("UVM-TLM-009", LintSeverity::kError, ln, col,
                     static_cast<uint32_t>(r.name.size()),
                     sv::Format("analysis callback '{}::{}' must be a non-blocking function, not "
                                "a task",
                                c.name, r.name));
          } else if (FindWord(rb, "fork") != std::string_view::npos) {
            ctx.Emit("UVM-TLM-009", LintSeverity::kWarning, ln, col,
                     static_cast<uint32_t>(r.name.size()),
                     sv::Format("analysis callback '{}::{}' forks background threads; push to "
                                "analysis FIFO instead",
                                c.name, r.name));
          }
        }
      }
    }

    // UVM-TLM-010 (silent drop on empty expected queue) & UVM-TLM-011 (expected queue not drained
    // in check_phase / report_phase).
    if (inherits_from(c.name, "uvm_scoreboard")) {
      std::vector<std::string> queues;
      for (const auto& [cl, _] : SplitLinesWithOffsets(cbody)) {
        const std::string_view t = Trim8B(cl);
        if (t.find("[$];") != std::string_view::npos) {
          const size_t lb = t.find('[');
          size_t e = lb;
          while (e > 0 && !IsIdentChar(t[e - 1])) {
            --e;
          }
          size_t b = e;
          while (b > 0 && IsIdentChar(t[b - 1])) {
            --b;
          }
          const std::string qn(t.substr(b, e - b));
          if (!qn.empty()) {
            queues.push_back(qn);
          }
        }
      }
      if (ctx.Enabled("UVM-TLM-010")) {
        for (const auto& [cl, coff] : SplitLinesWithOffsets(cbody)) {
          const std::string_view t = Trim8B(cl);
          if (t.starts_with("if") && t.find(".size() == 0") != std::string_view::npos &&
              FindWord(t, "return") != std::string_view::npos &&
              t.find("uvm_error") == std::string_view::npos &&
              t.find("uvm_fatal") == std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(c.start + coff);
            ctx.Emit("UVM-TLM-010", LintSeverity::kError, ln, col, 2,
                     "scoreboard silently returns on empty expected queue without reporting error");
          }
        }
      }
      if (ctx.Enabled("UVM-TLM-011") && !queues.empty()) {
        for (const auto& r : rlist) {
          if (r.name == "check_phase" || r.name == "report_phase") {
            const std::string_view rb = cbody.substr(r.body_start, r.body_end - r.body_start);
            for (const std::string& q : queues) {
              if (rb.find(q + ".size()") == std::string_view::npos &&
                  rb.find(q) == std::string_view::npos) {
                const auto [ln, col] = ctx.LineCol(c.start + r.start);
                ctx.Emit("UVM-TLM-011", LintSeverity::kWarning, ln, col,
                         static_cast<uint32_t>(q.size()),
                         sv::Format("scoreboard '{}' does not check leftover queue '{}' in {}",
                                    c.name, q, r.name));
              }
            }
          }
        }
      }
    }
  }
}

}  // namespace sv::lint::detail
