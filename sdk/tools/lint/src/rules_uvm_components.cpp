// Copyright 2026 svlang contributors
// SPDX-License-Identifier: Apache-2.0
//
// Pure-C++23 lint rules — UVM Components, Config, Factory, Object & Phases (37 UVM rules):
//   - UVM-CFG: 001..006, 012..013 (8)
//   - UVM-CMP: 005, 009, 013, 027, 029 (5)
//   - UVM-DEP: 008 (1)
//   - UVM-FAC: 002..007 (6)
//   - UVM-OBJ: 001..005 (5)
//   - UVM-PHS: 001..003, 005..013 (12)

#include <algorithm>
#include <cctype>
#include <cstdint>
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

std::string_view Trim8A(std::string_view s) noexcept {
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

std::string ReadIdent8A(std::string_view s, size_t pos) {
  while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) {
    ++pos;
  }
  const size_t st = pos;
  while (pos < s.size() && IsIdentChar(s[pos])) {
    ++pos;
  }
  return std::string(s.substr(st, pos - st));
}

size_t FindMatchingParen8A(std::string_view s, size_t lp) noexcept {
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

std::string CollapseWs8A(std::string_view s) {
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

std::string_view GetCallArg8A(std::string_view args, size_t idx) noexcept {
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
        return Trim8A(args.substr(seg_start, i - seg_start));
      }
      ++cur;
      seg_start = i + 1;
    }
  }
  return {};
}

bool IsStringLiteral8A(std::string_view s) noexcept {
  s = Trim8A(s);
  return s.size() >= 2u && s.front() == '"' && s.back() == '"';
}

struct ClassSpan8A {
  std::string name;
  std::string base;
  bool is_virtual = false;
  bool is_parameterized = false;
  std::unordered_set<std::string> type_params;
  size_t start = 0;
  size_t end = 0;
};

std::vector<ClassSpan8A> ScanClasses8A(std::string_view masked) {
  std::vector<ClassSpan8A> out;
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
    ClassSpan8A c;
    c.name = ReadIdent8A(masked, pos + 5);
    c.is_virtual = (FindWord(pre, "virtual") != std::string_view::npos);
    c.start = pos;
    c.end = endc;
    const std::string_view hdr = masked.substr(pos, semi - pos);
    const size_t ex = FindWord(hdr, "extends");
    const size_t hp = hdr.find("#(");
    if (hp != std::string_view::npos && (ex == std::string_view::npos || hp < ex)) {
      c.is_parameterized = true;
      const size_t hrp = FindMatchingParen8A(hdr, hp + 1);
      if (hrp != std::string_view::npos) {
        const std::string_view pl = hdr.substr(hp + 2, hrp - hp - 2);
        size_t tp = 0;
        while ((tp = FindWord(pl, "type", tp)) != std::string_view::npos) {
          const std::string nm = ReadIdent8A(pl, tp + 4);
          if (!nm.empty()) {
            c.type_params.insert(nm);
          }
          tp += 4;
        }
      }
    }
    if (ex != std::string_view::npos) {
      c.base = ReadIdent8A(hdr, ex + 7);
    }
    out.push_back(std::move(c));
    pos = endc + 8;
  }
  return out;
}

struct RoutineSpan8A {
  bool is_func = false;
  std::string name;
  std::string params_raw;
  size_t start = 0;
  size_t body_start = 0;
  size_t body_end = 0;
};

std::vector<RoutineSpan8A> ScanRoutines8A(std::string_view body) {
  std::vector<RoutineSpan8A> out;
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
    RoutineSpan8A r;
    r.is_func = is_fn;
    r.start = st;
    r.body_start = semi + 1;
    r.body_end = en;
    const std::string_view hdr = body.substr(st + (is_fn ? 8 : 4), semi - st - (is_fn ? 8 : 4));
    const size_t lp = hdr.find('(');
    const size_t rp =
        (lp != std::string_view::npos) ? FindMatchingParen8A(hdr, lp) : std::string_view::npos;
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

bool IsFuncPhase8A(std::string_view name) noexcept {
  return name == "build_phase" || name == "connect_phase" || name == "end_of_elaboration_phase" ||
         name == "start_of_simulation_phase" || name == "extract_phase" || name == "check_phase" ||
         name == "report_phase" || name == "final_phase";
}

bool IsTaskPhase8A(std::string_view name) noexcept {
  return name == "run_phase" || name == "pre_reset_phase" || name == "reset_phase" ||
         name == "post_reset_phase" || name == "pre_configure_phase" || name == "configure_phase" ||
         name == "post_configure_phase" || name == "pre_main_phase" || name == "main_phase" ||
         name == "post_main_phase" || name == "pre_shutdown_phase" || name == "shutdown_phase" ||
         name == "post_shutdown_phase";
}

bool IsRuntimeSubPhase8A(std::string_view name) noexcept {
  return IsTaskPhase8A(name) && name != "run_phase";
}

}  // namespace

void RunUvmComponentsRules(LintContext& ctx) {
  const std::string masked_buf = MaskComments(ctx.content, /*mask_strings=*/true);
  const std::string masked_ks_buf = MaskComments(ctx.content, /*mask_strings=*/false);
  const std::string_view masked = masked_buf;
  const std::string_view masked_ks = masked_ks_buf;
  const auto classes = ScanClasses8A(masked);

  std::unordered_map<std::string, ClassSpan8A> cls_map;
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
  auto is_uvm_comp = [&](const std::string& cname) {
    return inherits_from(cname, "uvm_component") || inherits_from(cname, "uvm_driver") ||
           inherits_from(cname, "uvm_monitor") || inherits_from(cname, "uvm_agent") ||
           inherits_from(cname, "uvm_scoreboard") || inherits_from(cname, "uvm_env") ||
           inherits_from(cname, "uvm_test") || inherits_from(cname, "uvm_subscriber") ||
           inherits_from(cname, "uvm_sequencer");
  };
  auto is_uvm_obj = [&](const std::string& cname) {
    return !is_uvm_comp(cname) &&
           (inherits_from(cname, "uvm_object") || inherits_from(cname, "uvm_sequence_item") ||
            inherits_from(cname, "uvm_sequence") || inherits_from(cname, "uvm_reg") ||
            inherits_from(cname, "uvm_reg_block") || inherits_from(cname, "uvm_reg_adapter") ||
            inherits_from(cname, "uvm_callback"));
  };

  // ===========================================================================
  // 1. Parse all `uvm_config_db` calls: UVM-CFG-001..005, 012..013
  // ===========================================================================
  struct CfgCall8 {
    std::string type_arg;
    std::string op;
    std::string ctx_arg;
    std::string path_arg;
    std::string key_arg;
    std::string owner_cls;
    bool type_is_param = false;
    size_t pos = 0;
  };
  std::vector<CfgCall8> cfg_calls;
  {
    size_t pos = 0;
    while ((pos = masked_ks.find("uvm_config_db", pos)) != std::string_view::npos) {
      const size_t cc = masked_ks.find("::", pos + 13);
      if (cc == std::string_view::npos || cc > pos + 60) {
        pos += 13;
        continue;
      }
      CfgCall8 call;
      call.pos = pos;
      const size_t hp = masked_ks.find("#(", pos);
      if (hp != std::string_view::npos && hp < cc) {
        const size_t hrp = FindMatchingParen8A(masked_ks, hp + 1);
        if (hrp != std::string_view::npos && hrp < cc) {
          call.type_arg = CollapseWs8A(masked_ks.substr(hp + 2, hrp - hp - 2));
        }
      }
      call.op = ReadIdent8A(masked_ks, cc + 2);
      const size_t lp = masked_ks.find('(', cc + 2);
      const size_t rp = (lp != std::string_view::npos) ? FindMatchingParen8A(masked_ks, lp)
                                                       : std::string_view::npos;
      if (lp != std::string_view::npos && rp != std::string_view::npos) {
        const std::string_view args = masked_ks.substr(lp + 1, rp - lp - 1);
        call.ctx_arg = std::string(GetCallArg8A(args, 0));
        call.path_arg = std::string(GetCallArg8A(args, 1));
        call.key_arg = std::string(GetCallArg8A(args, 2));
        for (const auto& c : classes) {
          if (pos >= c.start && pos <= c.end) {
            call.owner_cls = c.name;
            if (c.type_params.contains(call.type_arg)) {
              call.type_is_param = true;
            }
            break;
          }
        }
        cfg_calls.push_back(std::move(call));
        pos = rp + 1;
      } else {
        pos += 13;
      }
    }
  }

  // UVM-CFG-001 (same/any type mismatch) & UVM-CFG-005 (cross-component type mismatch).
  if (ctx.Enabled("UVM-CFG-001") || ctx.Enabled("UVM-CFG-005")) {
    const auto normalize_cfg_ty = [](std::string_view raw) {
      std::string out;
      out.reserve(raw.size());
      for (char ch : raw) {
        if (ch != ' ' && ch != '\t' && ch != '\n' && ch != '\r') {
          out.push_back(ch);
        }
      }
      if (out == "bit[0:0]") {
        return std::string("bit");
      }
      if (out == "logic[0:0]") {
        return std::string("logic");
      }
      return out;
    };
    for (const auto& g : cfg_calls) {
      if (g.op != "get" || !IsStringLiteral8A(g.key_arg) || g.type_is_param) {
        continue;
      }
      const std::string g_norm = normalize_cfg_ty(g.type_arg);
      for (const auto& s : cfg_calls) {
        if (s.op != "set" || s.key_arg != g.key_arg || s.type_is_param) {
          continue;
        }
        if (normalize_cfg_ty(s.type_arg) != g_norm) {
          const auto [ln, col] = ctx.LineCol(g.pos);
          if (ctx.Enabled("UVM-CFG-001") && s.owner_cls == g.owner_cls) {
            ctx.Emit("UVM-CFG-001", LintSeverity::kError, ln, col, 13,
                     sv::Format("uvm_config_db type mismatch for {}: set as '{}', get as '{}'",
                                g.key_arg, s.type_arg, g.type_arg));
          }
          if (ctx.Enabled("UVM-CFG-005") && s.owner_cls != g.owner_cls) {
            ctx.Emit("UVM-CFG-005", LintSeverity::kError, ln, col, 13,
                     sv::Format("cross-component uvm_config_db type mismatch for {}: '{}' sets "
                                "'{}', '{}' gets '{}'",
                                g.key_arg, s.owner_cls, s.type_arg, g.owner_cls, g.type_arg));
          }
          break;
        }
      }
    }
  }

  // UVM-CFG-002 (null context in component), UVM-CFG-003 (global wildcard `set(null, "*", ...)`),
  // UVM-CFG-004 (unchecked `get` return), UVM-CFG-012 (dangling multi-segment path).
  for (const auto& call : cfg_calls) {
    const auto [ln, col] = ctx.LineCol(call.pos);
    if (ctx.Enabled("UVM-CFG-002") && call.ctx_arg == "null" && !call.owner_cls.empty() &&
        is_uvm_comp(call.owner_cls) && !inherits_from(call.owner_cls, "uvm_test")) {
      ctx.Emit("UVM-CFG-002", LintSeverity::kWarning, ln, col, 13,
               "uvm_config_db called with 'null' context inside component; pass 'this'");
    }
    if (ctx.Enabled("UVM-CFG-003") && call.op == "set" && call.ctx_arg == "null" &&
        call.path_arg == "\"*\"") {
      ctx.Emit("UVM-CFG-003", LintSeverity::kWarning, ln, col, 13,
               "uvm_config_db::set(null, \"*\", ...) broadcasts to global wildcard scope");
    }
    if (ctx.Enabled("UVM-CFG-004") && call.op == "get") {
      const size_t ls = masked_ks.rfind('\n', call.pos);
      const std::string_view pre =
          Trim8A(masked_ks.substr(ls == std::string_view::npos ? 0 : ls + 1,
                                  call.pos - (ls == std::string_view::npos ? 0 : ls + 1)));
      if (pre.empty()) {
        ctx.Emit("UVM-CFG-004", LintSeverity::kWarning, ln, col, 13,
                 "uvm_config_db::get() return value is ignored");
      }
    }
    if (ctx.Enabled("UVM-CFG-012") && call.op == "set" && IsStringLiteral8A(call.path_arg)) {
      const std::string_view inner =
          std::string_view(call.path_arg).substr(1, call.path_arg.size() - 2);
      if (std::ranges::count(inner, '.') >= 2 && inner.find('*') == std::string_view::npos) {
        const size_t last_dot = inner.rfind('.');
        const std::string leaf(inner.substr(last_dot + 1));
        if (!leaf.empty() && masked_ks.find("\"" + leaf + "\"") == std::string_view::npos) {
          ctx.Emit(
              "UVM-CFG-012", LintSeverity::kWarning, ln, col, 13,
              sv::Format("uvm_config_db path '{}' targets unknown component '{}'", inner, leaf));
        }
      }
    }
  }

  // ===========================================================================
  // 2. UVM-CMP-005 (unregistered uvm_callbacks::add), UVM-DEP-008 (deprecated
  //    uvm_do_with macros), UVM-FAC-006 (unrelated factory override type)
  // ===========================================================================
  if (ctx.Enabled("UVM-CMP-005")) {
    size_t pos = 0;
    while ((pos = masked.find("uvm_callbacks#", pos)) != std::string_view::npos) {
      const size_t lp = masked.find('(', pos);
      const size_t rp =
          (lp != std::string_view::npos) ? FindMatchingParen8A(masked, lp) : std::string_view::npos;
      if (lp != std::string_view::npos && rp != std::string_view::npos) {
        const std::string_view args = masked.substr(lp + 1, rp - lp - 1);
        const std::string comp_t(GetCallArg8A(args, 0));
        const std::string cb_t(GetCallArg8A(args, 1));
        if (!comp_t.empty() && !cb_t.empty()) {
          if (auto it = cls_map.find(comp_t); it != cls_map.end()) {
            const std::string_view cbody =
                masked.substr(it->second.start, it->second.end - it->second.start);
            if (cbody.find("`uvm_register_cb") == std::string_view::npos) {
              const auto [ln, col] = ctx.LineCol(pos);
              ctx.Emit("UVM-CMP-005", LintSeverity::kError, ln, col, 13,
                       sv::Format("uvm_callbacks#({}, {})::add used without `uvm_register_cb in "
                                  "'{}'",
                                  comp_t, cb_t, comp_t));
            }
          }
        }
      }
      pos += 14;
    }
  }

  if (ctx.Enabled("UVM-DEP-008")) {
    for (const std::string_view mac :
         {"`uvm_do_with", "`uvm_do_on_with", "`uvm_do_pri_with", "`uvm_do_on_pri_with",
          "`uvm_do_pri", "`uvm_do_on_pri", "`uvm_do_on"}) {
      size_t pos = 0;
      while ((pos = masked.find(mac, pos)) != std::string_view::npos) {
        const size_t after = pos + mac.size();
        if (after >= masked.size() || !IsIdentChar(masked[after])) {
          const auto [ln, col] = ctx.LineCol(pos);
          ctx.Emit(
              "UVM-DEP-008", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(mac.size()),
              sv::Format("deprecated UVM macro '{}'; use start_item/randomize/finish_item", mac));
        }
        pos += mac.size();
      }
    }
  }

  if (ctx.Enabled("UVM-FAC-006")) {
    size_t pos = 0;
    while ((pos = masked.find("::type_id::set_type_override(", pos)) != std::string_view::npos) {
      size_t ob = pos;
      while (ob > 0 && IsIdentChar(masked[ob - 1])) {
        --ob;
      }
      const std::string orig(masked.substr(ob, pos - ob));
      const size_t lp = pos + 28;
      const size_t rp = FindMatchingParen8A(masked, lp);
      if (!orig.empty() && rp != std::string_view::npos) {
        const std::string_view arg = Trim8A(masked.substr(lp + 1, rp - lp - 1));
        const size_t cc = arg.find("::");
        if (cc != std::string_view::npos) {
          const std::string repl(Trim8A(arg.substr(0, cc)));
          if (!repl.empty() && cls_map.contains(orig) && cls_map.contains(repl) &&
              !inherits_from(repl, orig)) {
            const auto [ln, col] = ctx.LineCol(ob);
            ctx.Emit(
                "UVM-FAC-006", LintSeverity::kError, ln, col, static_cast<uint32_t>(orig.size()),
                sv::Format("factory override replaces '{}' with unrelated class '{}'", orig, repl));
          }
        }
      }
      pos += 29;
    }
  }

  // UVM-FAC-007: `<CompType>::type_id::create("name", null)` for a `uvm_component` subclass.
  if (ctx.Enabled("UVM-FAC-007")) {
    size_t pos = 0;
    while ((pos = masked_ks.find("::type_id::create(", pos)) != std::string_view::npos) {
      size_t tb = pos;
      while (tb > 0 && IsIdentChar(masked_ks[tb - 1])) {
        --tb;
      }
      const std::string ty(masked_ks.substr(tb, pos - tb));
      const size_t lp = pos + 17;
      const size_t rp = FindMatchingParen8A(masked_ks, lp);
      if (rp != std::string_view::npos && is_uvm_comp(ty)) {
        const std::string_view parent_arg = GetCallArg8A(masked_ks.substr(lp + 1, rp - lp - 1), 1);
        if (parent_arg == "null") {
          const auto [ln, col] = ctx.LineCol(tb);
          ctx.Emit(
              "UVM-FAC-007", LintSeverity::kError, ln, col, static_cast<uint32_t>(ty.size()),
              sv::Format("component '{}::type_id::create()' passed null parent; pass 'this'", ty));
        }
      }
      pos += 18;
    }
  }

  // ===========================================================================
  // 3. Per-class checks: UVM-CFG-006/013, UVM-CMP-009/013/027/029,
  //    UVM-FAC-002..005, UVM-OBJ-001..005, UVM-PHS-001..003, 005..013
  // ===========================================================================
  for (const auto& c : classes) {
    const std::string_view cbody = masked.substr(c.start, c.end - c.start);
    const std::string_view cbody_ks = masked_ks.substr(c.start, c.end - c.start);
    const bool comp = is_uvm_comp(c.name);
    const bool obj = is_uvm_obj(c.name);
    const bool is_test = inherits_from(c.name, "uvm_test");
    const auto rlist = ScanRoutines8A(cbody_ks);
    const auto [cls_ln, cls_col] = ctx.LineCol(c.start);

    // UVM-FAC-002 (utils macro mismatch), UVM-FAC-003 (missing utils on concrete component),
    // UVM-FAC-004 (parameterized class using non-param utils).
    const bool has_comp_utils = (cbody.find("`uvm_component_utils") != std::string_view::npos);
    const bool has_comp_param_utils =
        (cbody.find("`uvm_component_param_utils") != std::string_view::npos);
    const bool has_obj_utils = (cbody.find("`uvm_object_utils") != std::string_view::npos);
    const bool has_obj_param_utils =
        (cbody.find("`uvm_object_param_utils") != std::string_view::npos);
    if (ctx.Enabled("UVM-FAC-002")) {
      if (comp && (has_obj_utils || has_obj_param_utils)) {
        ctx.Emit("UVM-FAC-002", LintSeverity::kError, cls_ln, cls_col,
                 static_cast<uint32_t>(c.name.size()),
                 sv::Format("uvm_component '{}' uses `uvm_object_utils instead of "
                            "`uvm_component_utils",
                            c.name));
      } else if (obj && (has_comp_utils || has_comp_param_utils)) {
        ctx.Emit("UVM-FAC-002", LintSeverity::kError, cls_ln, cls_col,
                 static_cast<uint32_t>(c.name.size()),
                 sv::Format("uvm_object '{}' uses `uvm_component_utils instead of "
                            "`uvm_object_utils",
                            c.name));
      }
    }
    if (ctx.Enabled("UVM-FAC-003") && comp && !c.is_virtual && !has_comp_utils &&
        !has_comp_param_utils && !has_obj_utils && !has_obj_param_utils) {
      std::optional<LintFix> fix;
      if (const size_t hdr_semi = cbody.find(';'); hdr_semi != std::string_view::npos) {
        fix = MakeFix("Register with the factory", c.start + hdr_semi + 1, 0,
                      sv::Format("\n  `uvm_component_utils({})", c.name), FixSafety::kUnsafe);
      }
      ctx.Emit("UVM-FAC-003", LintSeverity::kWarning, cls_ln, cls_col,
               static_cast<uint32_t>(c.name.size()),
               sv::Format("concrete uvm_component '{}' is missing `uvm_component_utils", c.name),
               std::move(fix));
    }
    if (ctx.Enabled("UVM-FAC-004") && c.is_parameterized &&
        ((has_comp_utils && !has_comp_param_utils) || (has_obj_utils && !has_obj_param_utils))) {
      ctx.Emit("UVM-FAC-004", LintSeverity::kError, cls_ln, cls_col,
               static_cast<uint32_t>(c.name.size()),
               sv::Format("parameterized class '{}' must use `uvm_*_param_utils", c.name));
    }

    // UVM-FAC-005: global `set_type_override` inside non-`uvm_test` component.
    if (ctx.Enabled("UVM-FAC-005") && comp && !is_test) {
      for (const std::string_view pat : {"set_type_override(", "set_type_override_by_name("}) {
        if (const size_t hit = cbody.find(pat); hit != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + hit);
          ctx.Emit("UVM-FAC-005", LintSeverity::kWarning, ln, col,
                   static_cast<uint32_t>(pat.size() - 1),
                   sv::Format("reusable component '{}' installs global type override; scope via "
                              "set_inst_override or move to test",
                              c.name));
        }
      }
    }

    // UVM-CFG-006: `$value$plusargs` / `$test$plusargs` inside non-test component.
    if (ctx.Enabled("UVM-CFG-006") && comp && !is_test) {
      for (const std::string_view pa : {"$value$plusargs", "$test$plusargs"}) {
        if (const size_t hit = cbody.find(pa); hit != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + hit);
          ctx.Emit("UVM-CFG-006", LintSeverity::kWarning, ln, col, static_cast<uint32_t>(pa.size()),
                   sv::Format("component '{}' reads plusargs directly; pass via config object from "
                              "test",
                              c.name));
        }
      }
    }

    // UVM-CMP-009: `$display` / `$write` inside UVM component.
    if (ctx.Enabled("UVM-CMP-009") && comp) {
      for (const std::string_view fn : {"$display(", "$write("}) {
        size_t hit = 0;
        while ((hit = cbody_ks.find(fn, hit)) != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + hit);
          std::optional<LintFix> fix;
          const size_t open_p = hit + fn.size() - 1;
          const size_t close_p = FindMatchingParen8A(cbody_ks, open_p);
          if (close_p != std::string_view::npos) {
            const std::string_view args =
                Trim8A(ctx.content.substr(c.start + open_p + 1, close_p - open_p - 1));
            const std::string msg_expr = args.empty() ? "\"\"" : sv::Format("$sformatf({})", args);
            size_t end_off = close_p + 1;
            if (end_off < cbody_ks.size() && cbody_ks[end_off] == ';') {
              ++end_off;
            }
            fix = MakeFix("Report through `uvm_info", c.start + hit, end_off - hit,
                          sv::Format("`uvm_info(get_type_name(), {}, UVM_LOW)", msg_expr),
                          FixSafety::kUnsafe);
          }
          ctx.Emit("UVM-CMP-009", LintSeverity::kWarning, ln, col,
                   static_cast<uint32_t>(fn.size() - 1),
                   "direct $display/$write in uvm_component bypasses UVM reporting; use `uvm_info",
                   std::move(fix));
          hit += fn.size();
        }
      }
    }

    // UVM-CMP-013: `uvm_report_info` with debug ID/message at UVM_LOW / <= 100 verbosity.
    if (ctx.Enabled("UVM-CMP-013")) {
      size_t rp_pos = 0;
      while ((rp_pos = cbody_ks.find("uvm_report_info(", rp_pos)) != std::string_view::npos) {
        const size_t close = FindMatchingParen8A(cbody_ks, rp_pos + 15);
        if (close != std::string_view::npos) {
          const std::string_view args = cbody_ks.substr(rp_pos + 16, close - rp_pos - 16);
          const std::string_view id_a = GetCallArg8A(args, 0);
          const std::string_view verb_a = GetCallArg8A(args, 2);
          if ((id_a.find("DEBUG") != std::string_view::npos ||
               id_a.find("DBG") != std::string_view::npos ||
               args.find("Tracing") != std::string_view::npos) &&
              (verb_a == "100" || verb_a == "0" || verb_a == "UVM_LOW" || verb_a == "UVM_NONE")) {
            const auto [ln, col] = ctx.LineCol(c.start + rp_pos);
            ctx.Emit("UVM-CMP-013", LintSeverity::kWarning, ln, col, 15,
                     "debug report uses UVM_LOW/100 verbosity; use UVM_HIGH or UVM_DEBUG");
          }
        }
        rp_pos += 16;
      }
    }

    // UVM-CMP-029: `uvm_monitor` driving virtual interface (`vif.sig =` / `vif.sig <=`).
    if (ctx.Enabled("UVM-CMP-029") && inherits_from(c.name, "uvm_monitor")) {
      for (const auto& [cl, coff] : SplitLinesWithOffsets(cbody)) {
        const std::string_view t = Trim8A(cl);
        const size_t vp = t.find("vif.");
        const size_t eq = t.find('=');
        if (vp != std::string_view::npos && eq != std::string_view::npos && vp < eq &&
            (eq + 1 >= t.size() || t[eq + 1] != '=') &&
            FindWord(t, "if") == std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + coff + vp);
          ctx.Emit("UVM-CMP-029", LintSeverity::kError, ln, col, 4,
                   "uvm_monitor must be passive and never drive virtual interface signals");
        }
      }
    }

    // Collect virtual interface member names for UVM-PHS-013.
    std::unordered_set<std::string> vif_names;
    for (const auto& [cl, _] : SplitLinesWithOffsets(cbody)) {
      const std::string_view t = Trim8A(cl);
      if (t.starts_with("virtual ") && t.ends_with(';') &&
          FindWord(t, "function") == std::string_view::npos &&
          FindWord(t, "task") == std::string_view::npos) {
        const std::string_view decl = Trim8A(t.substr(0, t.size() - 1));
        size_t e = decl.size();
        while (e > 0 && IsIdentChar(decl[e - 1])) {
          --e;
        }
        const std::string vn(decl.substr(e));
        if (!vn.empty()) {
          vif_names.insert(vn);
        }
      }
    }

    // UVM-PHS-011: component mixes `run_phase` with runtime sub-phases (`reset_phase`,
    // `main_phase`, etc.).
    if (ctx.Enabled("UVM-PHS-011") && comp) {
      bool has_run = false;
      size_t sub_pos = std::string_view::npos;
      for (const auto& r : rlist) {
        if (r.name == "run_phase") {
          has_run = true;
        } else if (IsRuntimeSubPhase8A(r.name) && sub_pos == std::string_view::npos) {
          sub_pos = r.start;
        }
      }
      if (has_run && sub_pos != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(c.start + sub_pos);
        ctx.Emit("UVM-PHS-011", LintSeverity::kWarning, ln, col, 9,
                 sv::Format("component '{}' mixes run_phase with runtime sub-phases", c.name));
      }
    }

    // Per-routine checks inside class `c`.
    for (const auto& r : rlist) {
      const std::string_view rb = cbody.substr(r.body_start, r.body_end - r.body_start);
      const std::string_view rb_ks = cbody_ks.substr(r.body_start, r.body_end - r.body_start);
      const auto [r_ln, r_col] = ctx.LineCol(c.start + r.start);

      // UVM-CMP-027: `function new(string name, uvm_component parent)` passes hardcoded literal
      // instead of `name` to `super.new(...)`.
      if (ctx.Enabled("UVM-CMP-027") && comp && r.name == "new") {
        if (const size_t sn = rb_ks.find("super.new("); sn != std::string_view::npos) {
          const size_t close = FindMatchingParen8A(rb_ks, sn + 9);
          if (close != std::string_view::npos) {
            const std::string_view args_sv = rb_ks.substr(sn + 10, close - sn - 10);
            const std::string_view a0 = GetCallArg8A(args_sv, 0);
            if (IsStringLiteral8A(a0)) {
              const auto [ln, col] = ctx.LineCol(c.start + r.body_start + sn);
              const size_t a0_abs = c.start + r.body_start + sn + 10 +
                                    static_cast<size_t>(a0.data() - args_sv.data());
              ctx.Emit("UVM-CMP-027", LintSeverity::kError, ln, col, 9,
                       sv::Format("component '{}' constructor passes hardcoded literal {} to "
                                  "super.new() instead of 'name'",
                                  c.name, a0),
                       MakeFix("Replace hardcoded literal with constructor parameter 'name'",
                               a0_abs, a0.size(), "name", FixSafety::kUnsafe));
            }
          }
        }
      }

      // UVM-PHS-003: phase declared with wrong routine kind (task vs function).
      if (ctx.Enabled("UVM-PHS-003") && comp) {
        if (IsFuncPhase8A(r.name) && !r.is_func) {
          ctx.Emit("UVM-PHS-003", LintSeverity::kError, r_ln, r_col,
                   static_cast<uint32_t>(r.name.size()),
                   sv::Format("UVM phase '{}' must be a 'function void', not a 'task'", r.name));
        } else if (IsTaskPhase8A(r.name) && r.is_func) {
          ctx.Emit("UVM-PHS-003", LintSeverity::kError, r_ln, r_col,
                   static_cast<uint32_t>(r.name.size()),
                   sv::Format("UVM phase '{}' must be a 'task', not a 'function'", r.name));
        }
      }

      // UVM-PHS-001 (missing super.build_phase) & UVM-PHS-005 (statement before super.build_phase).
      if (comp && r.name == "build_phase") {
        const size_t sb = rb.find("super.build_phase(");
        if (ctx.Enabled("UVM-PHS-001") && sb == std::string_view::npos) {
          size_t ins_off = c.start + r.body_start;
          for (const auto& [bl, boff] : SplitLinesWithOffsets(rb)) {
            const std::string_view t = Trim8A(bl);
            if (t.empty()) {
              continue;
            }
            if ((t.starts_with("int ") || t.starts_with("bit ") || t.starts_with("logic ") ||
                 t.starts_with("string ") || t.starts_with("uvm_")) &&
                t.ends_with(';')) {
              ins_off = c.start + r.body_start + boff + bl.size();
              continue;
            }
            break;
          }
          ctx.Emit("UVM-PHS-001", LintSeverity::kWarning, r_ln, r_col, 11,
                   sv::Format("build_phase() in '{}' omits super.build_phase(phase)", c.name),
                   MakeFix("Call super.build_phase(phase) first", ins_off, 0,
                           "\n    super.build_phase(phase);", FixSafety::kUnsafe));
        }
        if (ctx.Enabled("UVM-PHS-005") && sb != std::string_view::npos) {
          const std::string_view before = rb.substr(0, sb);
          for (const auto& [bl, _] : SplitLinesWithOffsets(before)) {
            const std::string_view t = Trim8A(bl);
            if (!t.empty() && t.find('=') != std::string_view::npos && !t.starts_with("int ") &&
                !t.starts_with("bit ") && !t.starts_with("string ") && !t.starts_with("uvm_")) {
              const auto [ln, col] = ctx.LineCol(c.start + r.body_start + sb);
              ctx.Emit("UVM-PHS-005", LintSeverity::kWarning, ln, col, 17,
                       "procedural statement precedes super.build_phase(phase)");
              break;
            }
          }
        }
        // UVM-PHS-010: accessing sibling via `parent.<x>.<y>` during `build_phase`.
        if (ctx.Enabled("UVM-PHS-010")) {
          if (const size_t pp = rb.find("parent."); pp != std::string_view::npos) {
            const size_t dot2 = rb.find('.', pp + 7);
            const size_t nl = rb.find('\n', pp);
            if (dot2 != std::string_view::npos && (nl == std::string_view::npos || dot2 < nl)) {
              const auto [ln, col] = ctx.LineCol(c.start + r.body_start + pp);
              ctx.Emit("UVM-PHS-010", LintSeverity::kError, ln, col, 7,
                       "accessing sibling component via 'parent.*' during build_phase is "
                       "order-dependent");
            }
          }
        }
        // UVM-PHS-013: driving virtual interface signal inside `build_phase`.
        if (ctx.Enabled("UVM-PHS-013") && !vif_names.empty()) {
          for (const auto& [bl, boff] : SplitLinesWithOffsets(rb)) {
            const std::string_view t = Trim8A(bl);
            for (const std::string& vn : vif_names) {
              const size_t hit = t.find(vn + ".");
              const size_t eq = t.find('=');
              if (hit != std::string_view::npos && eq != std::string_view::npos && hit < eq &&
                  (eq + 1 >= t.size() || t[eq + 1] != '=')) {
                const auto [ln, col] = ctx.LineCol(c.start + r.body_start + boff + hit);
                ctx.Emit("UVM-PHS-013", LintSeverity::kError, ln, col,
                         static_cast<uint32_t>(vn.size()),
                         sv::Format("driving virtual interface '{}' inside build_phase(); defer "
                                    "to reset_phase/run_phase",
                                    vn));
              }
            }
          }
        }
      }

      // UVM-PHS-002 & UVM-PHS-008: time-consuming `#` / `@(` / `wait(` inside function phase.
      if (comp && IsFuncPhase8A(r.name)) {
        for (const auto& [bl, boff] : SplitLinesWithOffsets(rb)) {
          const std::string_view t = Trim8A(bl);
          if (t.starts_with('#') || t.find(" #") != std::string_view::npos || t.starts_with("@(") ||
              t.starts_with("wait(")) {
            const auto [ln, col] = ctx.LineCol(c.start + r.body_start + boff);
            if (ctx.Enabled("UVM-PHS-002")) {
              ctx.Emit("UVM-PHS-002", LintSeverity::kError, ln, col, 2,
                       sv::Format("time-consuming control in function phase '{}'", r.name));
            }
            if (ctx.Enabled("UVM-PHS-008")) {
              ctx.Emit("UVM-PHS-008", LintSeverity::kError, ln, col, 2,
                       sv::Format("delay/event control illegal in non-time-consuming phase '{}'",
                                  r.name));
            }
            break;
          }
        }
        // UVM-PHS-009: `raise_objection` / `drop_objection` inside non-run function phase.
        if (ctx.Enabled("UVM-PHS-009") && (rb.find("raise_objection") != std::string_view::npos ||
                                           rb.find("drop_objection") != std::string_view::npos)) {
          ctx.Emit(
              "UVM-PHS-009", LintSeverity::kError, r_ln, r_col,
              static_cast<uint32_t>(r.name.size()),
              sv::Format("objection raised/dropped inside non-run function phase '{}'", r.name));
        }
      }

      // UVM-PHS-012: phase `<P>` calls `super.<Q>(phase)` with `<Q> != <P>`.
      if (ctx.Enabled("UVM-PHS-012") && comp && (IsFuncPhase8A(r.name) || IsTaskPhase8A(r.name))) {
        size_t sp = 0;
        while ((sp = rb.find("super.", sp)) != std::string_view::npos) {
          const std::string called = ReadIdent8A(rb, sp + 6);
          if (!called.empty() && called != r.name &&
              (IsFuncPhase8A(called) || IsTaskPhase8A(called))) {
            const auto [ln, col] = ctx.LineCol(c.start + r.body_start + sp);
            ctx.Emit("UVM-PHS-012", LintSeverity::kError, ln, col,
                     static_cast<uint32_t>(6 + called.size()),
                     sv::Format("{}() calls mismatched super.{}()", r.name, called));
          }
          sp += 6;
        }
      }

      // UVM-PHS-007: `phase.jump(`.
      if (ctx.Enabled("UVM-PHS-007")) {
        if (const size_t jp = rb.find(".jump("); jp != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(c.start + r.body_start + jp);
          ctx.Emit("UVM-PHS-007", LintSeverity::kWarning, ln, col, 5,
                   "phase.jump() risks objection leaks and component desynchronization");
        }
      }

      // UVM-CFG-013: `uvm_config_db::get` inside a loop in `run_phase`.
      if (ctx.Enabled("UVM-CFG-013") && r.name == "run_phase") {
        int loop_d = 0;
        for (const auto& [bl, boff] : SplitLinesWithOffsets(rb)) {
          const std::string_view t = Trim8A(bl);
          if (t.starts_with("for ") || t.starts_with("for(") || t.starts_with("while") ||
              t.starts_with("forever") || t.starts_with("repeat")) {
            if (t.find("begin") != std::string_view::npos) {
              ++loop_d;
            }
          }
          if (loop_d > 0 && t.find("uvm_config_db") != std::string_view::npos &&
              t.find("::get(") != std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(c.start + r.body_start + boff);
            ctx.Emit("UVM-CFG-013", LintSeverity::kWarning, ln, col, 13,
                     "uvm_config_db::get() called inside loop in run_phase; cache in build_phase");
          }
          if (loop_d > 0 && t.starts_with("end")) {
            --loop_d;
          }
        }
      }

      // Objection rules: UVM-OBJ-001..005 & UVM-PHS-006.
      if ((comp || obj) && (rb.find("raise_objection") != std::string_view::npos ||
                            rb.find("drop_objection") != std::string_view::npos)) {
        const bool has_raise = (rb.find("raise_objection") != std::string_view::npos);
        const bool has_drop = (rb.find("drop_objection") != std::string_view::npos);

        // UVM-OBJ-001 & UVM-PHS-006: `raise_objection` without any `drop_objection` in task.
        if (has_raise && !has_drop && IsTaskPhase8A(r.name)) {
          const size_t rp_off = rb.find("raise_objection");
          const auto [ln, col] = ctx.LineCol(c.start + r.body_start + rp_off);
          if (ctx.Enabled("UVM-OBJ-001")) {
            ctx.Emit("UVM-OBJ-001", LintSeverity::kError, ln, col, 15,
                     "raise_objection() has no matching drop_objection() in task");
          }
          if (ctx.Enabled("UVM-PHS-006")) {
            ctx.Emit("UVM-PHS-006", LintSeverity::kError, ln, col, 15,
                     "unpaired phase objection in task causes simulation hang");
          }
        }

        // UVM-OBJ-002: objection raised/dropped inside a loop.
        if (ctx.Enabled("UVM-OBJ-002")) {
          int loop_d = 0;
          for (const auto& [bl, boff] : SplitLinesWithOffsets(rb)) {
            const std::string_view t = Trim8A(bl);
            if (t.starts_with("for ") || t.starts_with("for(") || t.starts_with("while") ||
                t.starts_with("forever") || t.starts_with("repeat") || t.starts_with("foreach")) {
              if (t.find("begin") != std::string_view::npos) {
                ++loop_d;
              }
            }
            if (loop_d > 0 && (t.find("raise_objection") != std::string_view::npos ||
                               t.find("drop_objection") != std::string_view::npos)) {
              const auto [ln, col] = ctx.LineCol(c.start + r.body_start + boff);
              ctx.Emit("UVM-OBJ-002", LintSeverity::kWarning, ln, col, 15,
                       "raising/dropping UVM objection inside a loop degrades performance");
              break;
            }
            if (loop_d > 0 && t.starts_with("end")) {
              --loop_d;
            }
          }
        }

        // UVM-OBJ-003: (a) early `return` while objection held, or (b) `drop_objection` without
        // `raise_objection`.
        if (ctx.Enabled("UVM-OBJ-003")) {
          if (has_drop && !has_raise) {
            const size_t dp = rb.find("drop_objection");
            const auto [ln, col] = ctx.LineCol(c.start + r.body_start + dp);
            ctx.Emit("UVM-OBJ-003", LintSeverity::kError, ln, col, 14,
                     "drop_objection() called without matching raise_objection()");
          } else if (has_raise && has_drop) {
            bool raised = false;
            for (const auto& [bl, boff] : SplitLinesWithOffsets(rb)) {
              const std::string_view t = Trim8A(bl);
              if (t.find("raise_objection") != std::string_view::npos) {
                raised = true;
              } else if (t.find("drop_objection") != std::string_view::npos) {
                raised = false;
              } else if (raised && FindWord(t, "return") != std::string_view::npos) {
                const auto [ln, col] = ctx.LineCol(c.start + r.body_start + boff);
                ctx.Emit("UVM-OBJ-003", LintSeverity::kError, ln, col, 6,
                         "early 'return' leaks held UVM phase objection");
              }
            }
          }
        }

        // UVM-OBJ-004: `raise_objection` inside `fork ... join_none` without matching
        // `drop_objection` in that fork.
        if (ctx.Enabled("UVM-OBJ-004")) {
          const size_t fk = FindWord(rb, "fork");
          const size_t jn = FindWord(rb, "join_none");
          if (fk != std::string_view::npos && jn != std::string_view::npos && fk < jn) {
            const std::string_view fb = rb.substr(fk, jn - fk);
            if (fb.find("raise_objection") != std::string_view::npos &&
                fb.find("drop_objection") == std::string_view::npos) {
              const auto [ln, col] = ctx.LineCol(c.start + r.body_start + fk);
              ctx.Emit("UVM-OBJ-004", LintSeverity::kError, ln, col, 4,
                       "orphan raise_objection() in fork...join_none without drop_objection()");
            }
          }
        }

        // UVM-OBJ-005: `phase.raise_objection` / `drop_objection` missing non-empty description
        // argument.
        if (ctx.Enabled("UVM-OBJ-005")) {
          for (const std::string_view fn : {".raise_objection(", ".drop_objection("}) {
            size_t op = 0;
            while ((op = rb_ks.find(fn, op)) != std::string_view::npos) {
              const size_t lp = op + fn.size() - 1;
              const size_t rp = FindMatchingParen8A(rb_ks, lp);
              if (rp != std::string_view::npos) {
                const std::string_view args = rb_ks.substr(lp + 1, rp - lp - 1);
                const std::string_view desc = GetCallArg8A(args, 1);
                if (desc.empty() || desc == "\"\"") {
                  const auto [ln, col] = ctx.LineCol(c.start + r.body_start + op + 1);
                  ctx.Emit("UVM-OBJ-005", LintSeverity::kInfo, ln, col,
                           static_cast<uint32_t>(fn.size() - 2),
                           "UVM objection lacks non-empty description string");
                }
              }
              op += fn.size();
            }
          }
        }
      }
    }
  }
}

}  // namespace sv::lint::detail
