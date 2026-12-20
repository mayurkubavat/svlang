/// @file
/// @brief Shared text/token scanning helpers for `sv::lint` rule modules.
///
/// Consolidates comment-masked source trimming, balanced delimiter matching,
/// integer parsing, call argument slicing, and class/routine scanners used
/// across the modular `rules_*.cpp` translation units.

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lint_internal.hpp"

namespace sv::lint::detail {

std::string_view TrimLeft(std::string_view s) noexcept {
  size_t i = 0;
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r')) {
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

std::string_view TrimAll(std::string_view s) noexcept {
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

std::string ReadIdent(std::string_view s, size_t pos) {
  while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) {
    ++pos;
  }
  const size_t st = pos;
  while (pos < s.size() && IsIdentChar(s[pos])) {
    ++pos;
  }
  return std::string(s.substr(st, pos - st));
}

size_t FindMatchingParen(std::string_view s, size_t lp) noexcept {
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

size_t FindMatchingBrace(std::string_view s, size_t lb) noexcept {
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

std::string CollapseWs(std::string_view s) {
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

bool ParseInt(std::string_view s, int64_t& out) noexcept {
  s = Trim(s);
  if (s.empty()) {
    return false;
  }
  bool neg = false;
  if (s[0] == '-') {
    neg = true;
    s.remove_prefix(1);
    s = Trim(s);
  }
  if (s.empty()) {
    return false;
  }

  constexpr uint64_t kMaxPos = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
  const uint64_t limit = neg ? (kMaxPos + 1u) : kMaxPos;

  if (const size_t q = s.find('\''); q != std::string_view::npos && q + 2u <= s.size()) {
    size_t base_idx = q + 1u;
    if (base_idx < s.size() && (s[base_idx] == 's' || s[base_idx] == 'S')) {
      ++base_idx;
    }
    if (base_idx >= s.size()) {
      return false;
    }
    const char base = static_cast<char>(std::tolower(static_cast<unsigned char>(s[base_idx])));
    const uint64_t rad =
        (base == 'h') ? 16u
                      : ((base == 'b') ? 2u : ((base == 'o') ? 8u : ((base == 'd') ? 10u : 0u)));
    if (rad == 0u) {
      return false;
    }
    const std::string_view digits = s.substr(base_idx + 1u);
    uint64_t v = 0;
    bool any = false;
    for (const char c : digits) {
      if (c == '_') {
        continue;
      }
      int d = -1;
      if (c >= '0' && c <= '9') {
        d = c - '0';
      } else if (rad == 16u && c >= 'a' && c <= 'f') {
        d = 10 + (c - 'a');
      } else if (rad == 16u && c >= 'A' && c <= 'F') {
        d = 10 + (c - 'A');
      }
      if (d < 0 || static_cast<uint64_t>(d) >= rad) {
        return false;
      }
      if (v > (limit - static_cast<uint64_t>(d)) / rad) {
        return false;
      }
      v = (v * rad) + static_cast<uint64_t>(d);
      any = true;
    }
    if (!any) {
      return false;
    }
    if (neg) {
      out = (v == kMaxPos + 1u) ? std::numeric_limits<int64_t>::min() : -static_cast<int64_t>(v);
    } else {
      out = static_cast<int64_t>(v);
    }
    return true;
  }

  if (std::isdigit(static_cast<unsigned char>(s[0])) == 0) {
    return false;
  }
  uint64_t v = 0;
  for (const char c : s) {
    if (c == '_') {
      continue;
    }
    if (std::isdigit(static_cast<unsigned char>(c)) == 0) {
      return false;
    }
    const auto d = static_cast<uint64_t>(c - '0');
    if (v > (limit - d) / 10u) {
      return false;
    }
    v = (v * 10u) + d;
  }
  if (neg) {
    out = (v == kMaxPos + 1u) ? std::numeric_limits<int64_t>::min() : -static_cast<int64_t>(v);
  } else {
    out = static_cast<int64_t>(v);
  }
  return true;
}

std::string_view GetCallArg(std::string_view args, size_t idx) noexcept {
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
        return Trim(args.substr(seg_start, i - seg_start));
      }
      ++cur;
      seg_start = i + 1;
    }
  }
  return {};
}

std::vector<ClassSpan> ScanClasses(std::string_view masked, const LintContext* ctx) {
  std::vector<ClassSpan> out;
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
    ClassSpan c;
    c.name = ReadIdent(masked, pos + 5);
    c.is_virtual = (FindWord(pre, "virtual") != std::string_view::npos);
    c.start = pos;
    c.end = endc;
    if (ctx != nullptr) {
      c.start_line = ctx->LineCol(pos).first;
    }
    const std::string_view hdr = masked.substr(pos, semi - pos);
    const size_t ex = FindWord(hdr, "extends");
    const size_t hp = hdr.find("#(");
    if (hp != std::string_view::npos && (ex == std::string_view::npos || hp < ex)) {
      c.is_parameterized = true;
      const size_t hrp = FindMatchingParen(hdr, hp + 1);
      if (hrp != std::string_view::npos) {
        const std::string_view pl = hdr.substr(hp + 2, hrp - hp - 2);
        size_t tp = 0;
        bool first_type = true;
        while ((tp = FindWord(pl, "type", tp)) != std::string_view::npos) {
          const std::string nm = ReadIdent(pl, tp + 4);
          if (!nm.empty()) {
            c.type_params.insert(nm);
            if (first_type) {
              first_type = false;
              c.type_param_name = nm;
              if (const size_t eq = pl.find('=', tp); eq != std::string_view::npos) {
                c.type_param_default = ReadIdent(pl, eq + 1);
              }
            }
          }
          tp += 4;
        }
      }
    }
    if (ex != std::string_view::npos) {
      c.base = ReadIdent(hdr, ex + 7);
      const size_t bhp = hdr.find("#(", ex);
      if (bhp != std::string_view::npos) {
        const size_t brp = FindMatchingParen(hdr, bhp + 1);
        if (brp != std::string_view::npos) {
          c.base_param = ReadIdent(hdr, bhp + 2);
        }
      }
    }
    out.push_back(std::move(c));
    pos = endc + 8;
  }
  return out;
}

std::vector<RoutineSpan> ScanRoutines(std::string_view masked, bool include_extern_pure) {
  std::vector<RoutineSpan> out;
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
    const bool is_pure = (FindWord(pre, "pure") != std::string_view::npos);
    const bool is_extern = (FindWord(pre, "extern") != std::string_view::npos);
    const bool is_import = (FindWord(pre, "import") != std::string_view::npos);
    if (!include_extern_pure && (is_extern || is_pure || is_import)) {
      pos = semi + 1;
      continue;
    }
    if (include_extern_pure && is_import) {
      pos = semi + 1;
      continue;
    }

    RoutineSpan r;
    r.is_func = is_fn;
    r.is_virtual = (FindWord(pre, "virtual") != std::string_view::npos);
    r.is_pure = is_pure;
    r.is_extern = is_extern;
    r.start = st;
    r.header_start = st;
    const std::string_view hdr = masked.substr(st + (is_fn ? 8 : 4), semi - st - (is_fn ? 8 : 4));
    r.is_automatic = (FindWord(hdr, "automatic") != std::string_view::npos);
    const size_t lp = hdr.find('(');
    const size_t rp =
        (lp != std::string_view::npos) ? FindMatchingParen(hdr, lp) : std::string_view::npos;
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
      r.ret_type = CollapseWs(hdr.substr(0, b));
    } else {
      const std::string_view h = Trim(hdr);
      size_t e = h.size();
      while (e > 0 && !IsIdentChar(h[e - 1])) {
        --e;
      }
      size_t b = e;
      while (b > 0 && IsIdentChar(h[b - 1])) {
        --b;
      }
      r.name = std::string(h.substr(b, e - b));
      r.ret_type = CollapseWs(h.substr(0, b));
    }

    if (is_pure || is_extern) {
      r.body_start = semi;
      r.body_end = semi;
      out.push_back(std::move(r));
      pos = semi + 1;
      continue;
    }

    const size_t en = FindWord(masked, is_fn ? "endfunction" : "endtask", semi + 1);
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

}  // namespace sv::lint::detail
