#include "sv/ir_power/upf.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "sv/base/format.hpp"

namespace sv::ir_power {

namespace {

std::string EscapeJson(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  out.push_back('"');
  for (char c : s) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(c);
    } else if (c == '\n') {
      out.append("\\n");
    } else if (c == '\t') {
      out.append("\\t");
    } else {
      out.push_back(c);
    }
  }
  out.push_back('"');
  return out;
}

std::string_view Trim(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1);
  }
  return s;
}

// Tokenizes a TCL/UPF command line respecting `{...}` brace groups and `"..."` strings.
std::vector<std::string> TokenizeTclLine(std::string_view line) {
  std::vector<std::string> toks;
  size_t i = 0;
  while (i < line.size()) {
    while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i])) != 0) {
      ++i;
    }
    if (i >= line.size() || line[i] == '#') {
      break;
    }
    if (line[i] == '{') {
      ++i;
      int depth = 1;
      std::string buf;
      while (i < line.size() && depth > 0) {
        if (line[i] == '{') {
          ++depth;
          buf.push_back(line[i++]);
        } else if (line[i] == '}') {
          --depth;
          if (depth > 0) {
            buf.push_back(line[i]);
          }
          ++i;
        } else {
          buf.push_back(line[i++]);
        }
      }
      toks.push_back(std::move(buf));
    } else if (line[i] == '"') {
      ++i;
      std::string buf;
      while (i < line.size() && line[i] != '"') {
        if (line[i] == '\\' && i + 1 < line.size()) {
          ++i;
        }
        buf.push_back(line[i++]);
      }
      if (i < line.size() && line[i] == '"') {
        ++i;
      }
      toks.push_back(std::move(buf));
    } else {
      std::string buf;
      while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i])) == 0 &&
             line[i] != ';') {
        buf.push_back(line[i++]);
      }
      if (!buf.empty()) {
        toks.push_back(std::move(buf));
      }
      if (i < line.size() && line[i] == ';') {
        ++i;
      }
    }
  }
  return toks;
}

std::vector<std::string> SplitWhitespace(std::string_view s) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])) != 0) {
      ++i;
    }
    const size_t start = i;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])) == 0) {
      ++i;
    }
    if (i > start) {
      out.emplace_back(s.substr(start, i - start));
    }
  }
  return out;
}

// Joins backslash-continued TCL lines and splits logical commands.
std::vector<std::string> SplitLogicalCommands(std::string_view source) {
  std::vector<std::string> cmds;
  std::string current;
  int brace_depth = 0;
  size_t pos = 0;
  while (pos < source.size()) {
    const size_t nl = source.find('\n', pos);
    std::string_view raw =
        (nl == std::string_view::npos) ? source.substr(pos) : source.substr(pos, nl - pos);
    pos = (nl == std::string_view::npos) ? source.size() : nl + 1;
    if (!raw.empty() && raw.back() == '\r') {
      raw.remove_suffix(1);
    }
    const std::string_view trimmed = Trim(raw);
    if (brace_depth == 0 && (trimmed.empty() || trimmed[0] == '#')) {
      continue;
    }
    const bool continued = !trimmed.empty() && trimmed.back() == '\\';
    std::string_view piece = continued ? trimmed.substr(0, trimmed.size() - 1) : raw;
    if (!current.empty()) {
      current.push_back(' ');
    }
    current.append(piece);
    for (char c : piece) {
      if (c == '{') {
        ++brace_depth;
      } else if (c == '}' && brace_depth > 0) {
        --brace_depth;
      }
    }
    if (!continued && brace_depth == 0) {
      if (!Trim(current).empty()) {
        cmds.push_back(std::move(current));
      }
      current.clear();
    }
  }
  if (!Trim(current).empty()) {
    cmds.push_back(std::move(current));
  }
  return cmds;
}

std::string JoinScope(std::string_view cur, std::string_view sub) {
  if (sub.empty() || sub == ".") {
    return std::string(cur);
  }
  if (sub == "/") {
    return "";
  }
  if (sub.front() == '/') {
    return std::string(sub.substr(1));
  }
  if (cur.empty()) {
    return std::string(sub);
  }
  return std::string(cur) + "/" + std::string(sub);
}

Status ParseUpfInto(std::string_view source, const std::filesystem::path& base_dir,
                    std::string cur_scope, uint32_t depth, PowerIntent& out, DiagnosticBag* diags) {
  if (depth > 16) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "UPF load_upf include depth exceeded 16"));
  }
  const std::vector<std::string> cmds = SplitLogicalCommands(source);
  for (const std::string& cmd_line : cmds) {
    const std::vector<std::string> toks = TokenizeTclLine(cmd_line);
    if (toks.empty()) {
      continue;
    }
    const std::string_view op = toks[0];

    auto flag_val = [&](std::string_view flag) -> std::optional<std::string> {
      for (size_t i = 1; i + 1 < toks.size(); ++i) {
        if (toks[i] == flag) {
          return toks[i + 1];
        }
      }
      return std::nullopt;
    };
    auto has_flag = [&](std::string_view flag) -> bool {
      for (size_t i = 1; i < toks.size(); ++i) {
        if (toks[i] == flag) {
          return true;
        }
      }
      return false;
    };
    auto positional_name = [&]() -> std::string {
      for (size_t i = 1; i < toks.size(); ++i) {
        if (!toks[i].empty() && toks[i][0] == '-') {
          if (toks[i] != "-include_scope" && toks[i] != "-atomic" && toks[i] != "-update" &&
              toks[i] != "-no_isolation" && toks[i] != "-no_retention" && toks[i] != "-no_shift" &&
              toks[i] != "-complete" && toks[i] != "-simstate") {
            ++i;
          }
          continue;
        }
        return toks[i];
      }
      return "";
    };

    if (op == "upf_version" && toks.size() >= 2) {
      out.upf_version = toks[1];
    } else if (op == "set_scope" && toks.size() >= 2) {
      cur_scope = JoinScope(cur_scope, toks[1]);
      if (out.top_scope.empty() && !cur_scope.empty()) {
        out.top_scope = cur_scope;
      }
    } else if (op == "load_upf") {
      const std::string fname = positional_name();
      const std::string sub_scope = flag_val("-scope").value_or(".");
      if (!fname.empty() && !base_dir.empty()) {
        const std::filesystem::path full = base_dir / fname;
        std::ifstream ifs(full);
        if (ifs.is_open()) {
          std::ostringstream ss;
          ss << ifs.rdbuf();
          SV_RETURN_IF_ERROR(ParseUpfInto(ss.str(), full.parent_path(),
                                          JoinScope(cur_scope, sub_scope), depth + 1, out, diags));
        } else if (diags != nullptr) {
          diags->EmitWarning(DiagnosticCode::kElabGeneral,
                             sv::Format("UPF load_upf could not open '{}'", full.string()), {});
        }
      }
    } else if (op == "create_supply_port") {
      SupplyPort sp;
      sp.name = positional_name();
      sp.scope = cur_scope;
      if (auto d = flag_val("-direction"); d.has_value()) {
        sp.direction = *d;
      }
      if (!sp.name.empty()) {
        out.supply_ports.push_back(std::move(sp));
      }
    } else if (op == "create_supply_net") {
      SupplyNet sn;
      sn.name = positional_name();
      sn.scope = cur_scope;
      if (auto d = flag_val("-domain"); d.has_value()) {
        sn.domain = *d;
      }
      if (!sn.name.empty()) {
        out.supply_nets.push_back(std::move(sn));
      }
    } else if (op == "connect_supply_net") {
      const std::string net_name = positional_name();
      const std::string ports_str = flag_val("-ports").value_or("");
      for (SupplyNet& sn : out.supply_nets) {
        if (sn.name == net_name) {
          for (std::string& p : SplitWhitespace(ports_str)) {
            sn.connected_ports.push_back(std::move(p));
          }
          break;
        }
      }
    } else if (op == "create_supply_set") {
      SupplySet ss;
      ss.name = positional_name();
      ss.scope = cur_scope;
      for (size_t i = 1; i + 1 < toks.size(); ++i) {
        if (toks[i] == "-function") {
          const std::vector<std::string> kv = SplitWhitespace(toks[i + 1]);
          if (kv.size() >= 2) {
            if (kv[0] == "power") {
              ss.power_net = kv[1];
            } else if (kv[0] == "ground") {
              ss.ground_net = kv[1];
            } else if (kv[0] == "nwell") {
              ss.nwell_net = kv[1];
            } else if (kv[0] == "pwell") {
              ss.pwell_net = kv[1];
            }
          }
          ++i;
        }
      }
      if (!ss.name.empty()) {
        out.supply_sets.push_back(std::move(ss));
      }
    } else if (op == "create_power_domain") {
      PowerDomain pd;
      pd.name = positional_name();
      pd.scope = cur_scope;
      pd.include_scope = has_flag("-include_scope");
      if (auto els = flag_val("-elements"); els.has_value()) {
        pd.elements = SplitWhitespace(*els);
      }
      for (size_t i = 1; i + 1 < toks.size(); ++i) {
        if (toks[i] == "-supply") {
          const std::vector<std::string> kv = SplitWhitespace(toks[i + 1]);
          if (kv.size() >= 2 && kv[0] == "primary") {
            pd.primary_supply_set = kv[1];
          }
          ++i;
        }
      }
      if (!pd.name.empty()) {
        out.domains.push_back(std::move(pd));
      }
    } else if (op == "set_domain_supply_net") {
      const std::string dname = positional_name();
      for (PowerDomain& pd : out.domains) {
        if (pd.name == dname) {
          if (auto p = flag_val("-primary_power_net"); p.has_value()) {
            pd.primary_power_net = *p;
          }
          if (auto g = flag_val("-primary_ground_net"); g.has_value()) {
            pd.primary_ground_net = *g;
          }
          break;
        }
      }
    } else if (op == "create_power_switch") {
      PowerSwitch sw;
      sw.name = positional_name();
      sw.domain = flag_val("-domain").value_or("");
      if (auto in_s = flag_val("-input_supply_port"); in_s.has_value()) {
        const auto parts = SplitWhitespace(*in_s);
        sw.input_supply = parts.size() >= 2 ? parts[1] : *in_s;
      }
      if (auto out_s = flag_val("-output_supply_port"); out_s.has_value()) {
        const auto parts = SplitWhitespace(*out_s);
        sw.output_supply = parts.size() >= 2 ? parts[1] : *out_s;
      }
      if (auto ctrl = flag_val("-control_port"); ctrl.has_value()) {
        const auto parts = SplitWhitespace(*ctrl);
        sw.control_port = parts.size() >= 2 ? parts[1] : *ctrl;
      }
      if (auto ack = flag_val("-ack_port"); ack.has_value()) {
        const auto parts = SplitWhitespace(*ack);
        sw.ack_port = parts.size() >= 2 ? parts[1] : *ack;
      }
      if (!sw.name.empty()) {
        out.switches.push_back(std::move(sw));
      }
    } else if (op == "set_isolation" || op == "set_isolation_control") {
      const std::string rname = positional_name();
      IsolationRule* rule = nullptr;
      for (IsolationRule& r : out.isolations) {
        if (r.name == rname) {
          rule = &r;
          break;
        }
      }
      if (rule == nullptr) {
        out.isolations.push_back(IsolationRule{.name = rname});
        rule = &out.isolations.back();
      }
      if (auto d = flag_val("-domain"); d.has_value()) {
        rule->domain = *d;
      }
      if (auto ss = flag_val("-isolation_supply_set"); ss.has_value()) {
        rule->isolation_supply_set = *ss;
      }
      if (auto pn = flag_val("-isolation_power_net"); pn.has_value()) {
        rule->isolation_power_net = *pn;
      }
      if (auto sig = flag_val("-isolation_signal"); sig.has_value()) {
        rule->isolation_signal = *sig;
      }
      if (auto cl = flag_val("-clamp_value"); cl.has_value()) {
        if (*cl == "1") {
          rule->clamp_value = ClampValue::kOne;
        } else if (*cl == "latch") {
          rule->clamp_value = ClampValue::kLatch;
        } else if (*cl == "any") {
          rule->clamp_value = ClampValue::kAny;
        } else {
          rule->clamp_value = ClampValue::kZero;
        }
      }
      if (auto s = flag_val("-isolation_sense"); s.has_value()) {
        rule->sense = (*s == "low") ? IsolationSense::kLow : IsolationSense::kHigh;
      }
      if (auto loc = flag_val("-location"); loc.has_value()) {
        rule->location = *loc;
      }
      if (auto ap = flag_val("-applies_to"); ap.has_value()) {
        rule->applies_to = *ap;
      }
      if (auto els = flag_val("-elements"); els.has_value()) {
        rule->elements = SplitWhitespace(*els);
      }
    } else if (op == "set_retention" || op == "set_retention_control") {
      const std::string rname = positional_name();
      RetentionRule* rule = nullptr;
      for (RetentionRule& r : out.retentions) {
        if (r.name == rname) {
          rule = &r;
          break;
        }
      }
      if (rule == nullptr) {
        out.retentions.push_back(RetentionRule{.name = rname});
        rule = &out.retentions.back();
      }
      if (auto d = flag_val("-domain"); d.has_value()) {
        rule->domain = *d;
      }
      if (auto ss = flag_val("-retention_supply_set"); ss.has_value()) {
        rule->retention_supply_set = *ss;
      }
      if (auto pn = flag_val("-retention_power_net"); pn.has_value()) {
        rule->retention_power_net = *pn;
      }
      if (auto sv = flag_val("-save_signal"); sv.has_value()) {
        const auto parts = SplitWhitespace(*sv);
        if (!parts.empty()) {
          rule->save_signal = parts[0];
          if (parts.size() >= 2 && (parts[1] == "low" || parts[1] == "negedge")) {
            rule->save_active_high = false;
          }
        }
      }
      if (auto rs = flag_val("-restore_signal"); rs.has_value()) {
        const auto parts = SplitWhitespace(*rs);
        if (!parts.empty()) {
          rule->restore_signal = parts[0];
          if (parts.size() >= 2 && (parts[1] == "low" || parts[1] == "negedge")) {
            rule->restore_active_high = false;
          }
        }
      }
      if (auto els = flag_val("-elements"); els.has_value()) {
        rule->elements = SplitWhitespace(*els);
      }
    } else if (op == "set_level_shifter") {
      LevelShifterRule ls;
      ls.name = positional_name();
      ls.domain = flag_val("-domain").value_or("");
      ls.rule = flag_val("-rule").value_or("both");
      ls.location = flag_val("-location").value_or("parent");
      ls.applies_to = flag_val("-applies_to").value_or("outputs");
      if (auto els = flag_val("-elements"); els.has_value()) {
        ls.elements = SplitWhitespace(*els);
      }
      if (!ls.name.empty()) {
        out.level_shifters.push_back(std::move(ls));
      }
    } else if (op == "add_power_state" || op == "add_port_state") {
      const std::string obj_name = positional_name();
      // Support multiple `-state {...}` clauses in a single `add_port_state` / `add_power_state`.
      for (size_t ti = 1; ti + 1 < toks.size(); ++ti) {
        if (toks[ti] != "-state") {
          continue;
        }
        PowerState ps;
        ps.object_name = obj_name;
        const auto parts = SplitWhitespace(toks[ti + 1]);
        if (!parts.empty()) {
          ps.state_name = parts[0];
        }
        for (size_t k = 1; k < parts.size(); ++k) {
          if (parts[k] == "OFF" || parts[k] == "off") {
            ps.kind = PowerStateKind::kOff;
          } else if (parts[k] == "CORRUPT" || parts[k] == "CORRUPT_ON_ACTIVITY") {
            ps.simstate = parts[k];
          } else if (parts[k] == "NORMAL") {
            ps.simstate = parts[k];
            ps.kind = PowerStateKind::kOn;
          } else if (parts[k] == "-simstate" && k + 1 < parts.size()) {
            ps.simstate = parts[++k];
            if (ps.simstate == "CORRUPT" || ps.simstate == "CORRUPT_STATE_ON_CHANGE") {
              ps.kind = PowerStateKind::kOff;
            }
          } else if (parts[k] == "-supply_expr") {
            // Skip brace-delimited supply expression token if present.
            if (k + 1 < parts.size()) {
              ++k;
            }
          } else if (std::isdigit(static_cast<unsigned char>(parts[k][0])) != 0) {
            ps.voltage_nom = std::strtod(parts[k].c_str(), nullptr);
          }
        }
        if (!ps.object_name.empty() && !ps.state_name.empty()) {
          out.power_states.push_back(std::move(ps));
        }
        ++ti;
      }
    } else if (op == "create_pst") {
      PowerStateTable pst;
      pst.name = positional_name();
      if (auto sup = flag_val("-supplies"); sup.has_value()) {
        pst.supplies = SplitWhitespace(*sup);
      }
      if (!pst.name.empty()) {
        out.psts.push_back(std::move(pst));
      }
    } else if (op == "add_pst_state") {
      const std::string sname = positional_name();
      const std::string pname = flag_val("-pst").value_or("");
      const std::string st_str = flag_val("-state").value_or("");
      bool found_pst = false;
      for (PowerStateTable& pst : out.psts) {
        if (pst.name == pname) {
          pst.rows.push_back(PstRow{.state_name = sname, .supply_states = SplitWhitespace(st_str)});
          found_pst = true;
          break;
        }
      }
      if (!found_pst && !pname.empty()) {
        out.orphan_pst_states.emplace_back(pname, sname);
      }
    } else if (op == "add_pst_transition") {
      const std::string pname = flag_val("-pst").value_or(positional_name());
      const std::string from_st = flag_val("-from").value_or("");
      const std::string to_st = flag_val("-to").value_or("");
      const bool illegal = has_flag("-illegal");
      PstTransition tr{
          .pst_name = pname,
          .from_state = from_st,
          .to_state = to_st,
          .is_illegal = illegal,
      };
      bool found_pst = false;
      for (PowerStateTable& pst : out.psts) {
        if (pst.name == pname) {
          pst.transitions.push_back(tr);
          found_pst = true;
          break;
        }
      }
      if (!found_pst) {
        out.orphan_pst_transitions.push_back(std::move(tr));
      }
    }
  }
  return OkStatus();
}

void CollectInstancePaths(const sema::ElaboratedInstance& inst, std::set<std::string>& out) {
  out.insert(inst.inst_name);
  out.insert(inst.full_path);
  for (const sema::ElaboratedInstance& ch : inst.children) {
    CollectInstancePaths(ch, out);
  }
}

struct CpfNominalCondition {
  std::string name;
  std::optional<double> voltage;
  PowerStateKind kind = PowerStateKind::kOn;
};

std::string StripNegationPrefix(std::string_view expr, bool& active_high) {
  expr = Trim(expr);
  active_high = true;
  if (!expr.empty() && (expr.front() == '!' || expr.front() == '~')) {
    active_high = false;
    expr.remove_prefix(1u);
    expr = Trim(expr);
  }
  return std::string(expr);
}

std::optional<double> ResolveDomainNominalVoltage(const PowerIntent& intent,
                                                  const PowerDomain& pd) {
  std::unordered_set<std::string> keys;
  keys.insert(pd.name);
  if (!pd.primary_supply_set.empty()) {
    keys.insert(pd.primary_supply_set);
    if (const SupplySet* ss = intent.FindSupplySet(pd.primary_supply_set); ss != nullptr) {
      if (!ss->power_net.empty()) {
        keys.insert(ss->power_net);
      }
    }
  }
  if (!pd.primary_power_net.empty()) {
    keys.insert(pd.primary_power_net);
  }
  std::optional<double> best_v;
  for (const PowerState& ps : intent.power_states) {
    if (ps.kind == PowerStateKind::kOff || !ps.voltage_nom.has_value()) {
      continue;
    }
    if (keys.contains(ps.object_name)) {
      if (!best_v.has_value() || *ps.voltage_nom > *best_v) {
        best_v = ps.voltage_nom;
      }
    }
  }
  return best_v;
}

}  // namespace

const PowerDomain* PowerIntent::FindDomain(std::string_view name) const noexcept {
  for (const PowerDomain& d : domains) {
    if (d.name == name) {
      return &d;
    }
  }
  return nullptr;
}

const SupplySet* PowerIntent::FindSupplySet(std::string_view name) const noexcept {
  for (const SupplySet& ss : supply_sets) {
    if (ss.name == name) {
      return &ss;
    }
  }
  return nullptr;
}

bool PowerIntent::HasSwitchableDomain(std::string_view domain_name) const noexcept {
  for (const PowerSwitch& sw : switches) {
    if (sw.domain == domain_name) {
      return true;
    }
  }
  return false;
}

Result<PowerIntent> ParseUpf(std::string_view source, const std::filesystem::path& base_dir,
                             DiagnosticBag* diags) {
  PowerIntent intent;
  SV_RETURN_IF_ERROR(ParseUpfInto(source, base_dir, "", 0, intent, diags));
  return intent;
}

Result<PowerIntent> ParseUpfFile(const std::filesystem::path& path, DiagnosticBag* diags) {
  std::ifstream ifs(path);
  if (!ifs.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("failed to open UPF file '{}'", path.string())));
  }
  std::ostringstream ss;
  ss << ifs.rdbuf();
  return ParseUpf(ss.str(), path.parent_path(), diags);
}

Result<PowerIntent> ParseCpf(std::string_view source, DiagnosticBag* diags) {
  PowerIntent out;
  out.upf_version = "cpf-2.0";

  std::unordered_map<std::string, CpfNominalCondition> nominal_conditions;
  std::unordered_map<std::string, size_t> pst_supply_index;
  bool seen_end_design = false;

  const std::vector<std::string> cmds = SplitLogicalCommands(source);
  for (const std::string& cmd_line : cmds) {
    const std::vector<std::string> toks = TokenizeTclLine(cmd_line);
    if (toks.empty()) {
      continue;
    }
    const std::string_view op = toks[0];
    auto flag_val = [&](std::string_view flag) -> std::optional<std::string> {
      for (size_t i = 1; i + 1 < toks.size(); ++i) {
        if (toks[i] == flag) {
          return toks[i + 1];
        }
      }
      return std::nullopt;
    };
    auto has_flag = [&](std::string_view flag) -> bool {
      for (size_t i = 1; i < toks.size(); ++i) {
        if (toks[i] == flag) {
          return true;
        }
      }
      return false;
    };

    if (op == "set_cpf_version" && toks.size() >= 2) {
      out.upf_version = "cpf-" + toks[1];
    } else if (op == "set_design" && toks.size() >= 2) {
      out.top_scope = toks[1];
    } else if (op == "end_design") {
      seen_end_design = true;
    } else if (op == "create_power_nets" || op == "create_ground_nets") {
      const std::string nets_str = flag_val("-nets").value_or("");
      std::optional<double> volt;
      if (auto v = flag_val("-voltage"); v.has_value()) {
        volt = std::strtod(v->c_str(), nullptr);
      }
      for (const std::string& net_name : SplitWhitespace(nets_str)) {
        out.supply_nets.push_back(SupplyNet{.name = net_name, .scope = out.top_scope});
        if (volt.has_value()) {
          out.power_states.push_back(PowerState{
              .object_name = net_name,
              .state_name = "NOMINAL",
              .kind = PowerStateKind::kOn,
              .voltage_nom = volt,
              .simstate = "NORMAL",
          });
        }
      }
    } else if (op == "create_power_domain") {
      const std::string dname = flag_val("-name").value_or("");
      if (dname.empty()) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile, "CPF create_power_domain missing -name"));
      }
      PowerDomain pd;
      pd.name = dname;
      pd.scope = out.top_scope;
      pd.include_scope = has_flag("-default");
      if (auto insts = flag_val("-instances"); insts.has_value()) {
        pd.elements = SplitWhitespace(*insts);
      }
      if (auto pnet = flag_val("-primary_power_net"); pnet.has_value()) {
        pd.primary_power_net = *pnet;
      }
      if (auto gnet = flag_val("-primary_ground_net"); gnet.has_value()) {
        pd.primary_ground_net = *gnet;
      }
      out.domains.push_back(std::move(pd));
      if (auto shutoff = flag_val("-shutoff_condition"); shutoff.has_value()) {
        bool active_high = true;
        const std::string ctrl = StripNegationPrefix(*shutoff, active_high);
        out.switches.push_back(PowerSwitch{
            .name = "SW_" + dname,
            .domain = dname,
            .control_port = ctrl,
            .active_high = active_high,
        });
      }
    } else if (op == "update_power_domain") {
      const std::string dname = flag_val("-name").value_or("");
      PowerDomain* pd = nullptr;
      for (PowerDomain& d : out.domains) {
        if (d.name == dname) {
          pd = &d;
          break;
        }
      }
      if (pd != nullptr) {
        if (auto pnet = flag_val("-primary_power_net"); pnet.has_value()) {
          pd->primary_power_net = *pnet;
        }
        if (auto gnet = flag_val("-primary_ground_net"); gnet.has_value()) {
          pd->primary_ground_net = *gnet;
        }
        if (auto inet = flag_val("-internal_power_net"); inet.has_value()) {
          if (pd->primary_power_net.empty()) {
            pd->primary_power_net = *inet;
          }
          for (PowerSwitch& sw : out.switches) {
            if (sw.domain == dname) {
              sw.output_supply = *inet;
            }
          }
        }
      }
    } else if (op == "create_nominal_condition" || op == "update_nominal_condition") {
      const std::string cname = flag_val("-name").value_or("");
      if (cname.empty()) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile, "CPF create_nominal_condition missing -name"));
      }
      CpfNominalCondition& nc = nominal_conditions[cname];
      nc.name = cname;
      if (auto v = flag_val("-voltage"); v.has_value()) {
        nc.voltage = std::strtod(v->c_str(), nullptr);
      }
      if (auto st = flag_val("-state"); st.has_value()) {
        if (*st == "off" || *st == "OFF") {
          nc.kind = PowerStateKind::kOff;
        } else if (*st == "standby" || *st == "STANDBY") {
          nc.kind = PowerStateKind::kRetain;
        } else {
          nc.kind = PowerStateKind::kOn;
        }
      } else if (nc.voltage.has_value() && *nc.voltage == 0.0) {
        nc.kind = PowerStateKind::kOff;
      }
    } else if (op == "create_power_mode" || op == "update_power_mode") {
      const std::string mname = flag_val("-name").value_or("");
      if (mname.empty()) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile, "CPF create_power_mode missing -name"));
      }
      if (out.psts.empty()) {
        PowerStateTable pst;
        pst.name = "PST_CPF";
        for (const PowerDomain& d : out.domains) {
          pst_supply_index[d.name] = pst.supplies.size();
          pst.supplies.push_back(d.name);
        }
        out.psts.push_back(std::move(pst));
      }
      PowerStateTable& pst = out.psts.front();
      if (auto dc_str = flag_val("-domain_conditions"); dc_str.has_value()) {
        std::vector<std::string> row_states(pst.supplies.size(), "*");
        bool saw_unknown_domain = false;
        for (const std::string& tok : SplitWhitespace(*dc_str)) {
          const size_t at = tok.find('@');
          if (at == std::string::npos) {
            continue;
          }
          const std::string dom = tok.substr(0u, at);
          const std::string cond = tok.substr(at + 1u);
          if (const auto it = pst_supply_index.find(dom); it != pst_supply_index.end()) {
            row_states[it->second] = cond;
          } else {
            saw_unknown_domain = true;
            row_states.push_back(cond);
          }
          if (const auto ncit = nominal_conditions.find(cond); ncit != nominal_conditions.end()) {
            bool already = false;
            for (const PowerState& existing : out.power_states) {
              if (existing.object_name == dom && existing.state_name == cond) {
                already = true;
                break;
              }
            }
            if (!already) {
              out.power_states.push_back(PowerState{
                  .object_name = dom,
                  .state_name = cond,
                  .kind = ncit->second.kind,
                  .voltage_nom = ncit->second.voltage,
                  .simstate = (ncit->second.kind == PowerStateKind::kOff) ? "CORRUPT" : "NORMAL",
              });
            }
          }
        }
        (void)saw_unknown_domain;
        pst.rows.push_back(PstRow{.state_name = mname, .supply_states = std::move(row_states)});
      }
      if (auto illegal_to = flag_val("-illegal_transition_to"); illegal_to.has_value()) {
        for (const std::string& dst : SplitWhitespace(*illegal_to)) {
          pst.transitions.push_back(PstTransition{
              .pst_name = pst.name,
              .from_state = mname,
              .to_state = dst,
              .is_illegal = true,
          });
        }
      }
    } else if (op == "create_power_switch_rule" || op == "update_power_switch_rule") {
      const std::string rname = flag_val("-name").value_or("");
      const std::string dom = flag_val("-domain").value_or("");
      PowerSwitch* sw = nullptr;
      for (PowerSwitch& s : out.switches) {
        if ((!rname.empty() && s.name == rname) || (!dom.empty() && s.domain == dom)) {
          sw = &s;
          break;
        }
      }
      if (sw == nullptr) {
        out.switches.push_back(
            PowerSwitch{.name = rname.empty() ? ("SW_" + dom) : rname, .domain = dom});
        sw = &out.switches.back();
      } else if (!rname.empty()) {
        sw->name = rname;
      }
      if (auto ext_p = flag_val("-external_power_net"); ext_p.has_value()) {
        sw->input_supply = *ext_p;
      }
      if (auto ack = flag_val("-acknowledge_receiver"); ack.has_value()) {
        sw->ack_port = *ack;
      }
    } else if (op == "create_isolation_rule" || op == "update_isolation_rules") {
      const std::string rname = flag_val("-name").value_or(flag_val("-names").value_or(""));
      IsolationRule* rule = nullptr;
      for (IsolationRule& r : out.isolations) {
        if (r.name == rname) {
          rule = &r;
          break;
        }
      }
      if (rule == nullptr) {
        out.isolations.push_back(IsolationRule{.name = rname});
        rule = &out.isolations.back();
      }
      if (auto from_d = flag_val("-from"); from_d.has_value()) {
        rule->domain = *from_d;
      } else if (auto doms = flag_val("-domains"); doms.has_value()) {
        const auto parts = SplitWhitespace(*doms);
        if (!parts.empty()) {
          rule->domain = parts[0];
        }
      }
      if (auto cond = flag_val("-isolation_condition"); cond.has_value()) {
        bool active_high = true;
        rule->isolation_signal = StripNegationPrefix(*cond, active_high);
        rule->sense = active_high ? IsolationSense::kHigh : IsolationSense::kLow;
      }
      if (auto out_v = flag_val("-isolation_output"); out_v.has_value()) {
        if (*out_v == "high" || *out_v == "1") {
          rule->clamp_value = ClampValue::kOne;
        } else if (*out_v == "hold" || *out_v == "latch") {
          rule->clamp_value = ClampValue::kLatch;
        } else {
          rule->clamp_value = ClampValue::kZero;
        }
      }
      if (auto loc = flag_val("-location"); loc.has_value()) {
        rule->location = (*loc == "from") ? "self" : ((*loc == "to") ? "parent" : *loc);
      }
      if (auto pins = flag_val("-pins"); pins.has_value()) {
        rule->elements = SplitWhitespace(*pins);
      }
    } else if (op == "create_state_retention_rule" || op == "update_state_retention_rules") {
      const std::string rname = flag_val("-name").value_or(flag_val("-names").value_or(""));
      RetentionRule* rule = nullptr;
      for (RetentionRule& r : out.retentions) {
        if (r.name == rname) {
          rule = &r;
          break;
        }
      }
      if (rule == nullptr) {
        out.retentions.push_back(RetentionRule{.name = rname});
        rule = &out.retentions.back();
      }
      if (auto dom = flag_val("-domain"); dom.has_value()) {
        rule->domain = *dom;
      }
      if (auto save = flag_val("-save_edge").value_or(flag_val("-save_level").value_or(""));
          !save.empty()) {
        rule->save_signal = StripNegationPrefix(save, rule->save_active_high);
      }
      if (auto rest = flag_val("-restore_edge").value_or(flag_val("-restore_level").value_or(""));
          !rest.empty()) {
        rule->restore_signal = StripNegationPrefix(rest, rule->restore_active_high);
      }
      if (auto insts = flag_val("-instances"); insts.has_value()) {
        rule->elements = SplitWhitespace(*insts);
      }
    } else if (op == "create_level_shifter_rule" || op == "update_level_shifter_rules") {
      const std::string rname = flag_val("-name").value_or(flag_val("-names").value_or(""));
      LevelShifterRule* rule = nullptr;
      for (LevelShifterRule& r : out.level_shifters) {
        if (r.name == rname) {
          rule = &r;
          break;
        }
      }
      if (rule == nullptr) {
        out.level_shifters.push_back(LevelShifterRule{.name = rname});
        rule = &out.level_shifters.back();
      }
      if (auto from_d = flag_val("-from"); from_d.has_value()) {
        rule->domain = *from_d;
      } else if (auto to_d = flag_val("-to"); to_d.has_value() && rule->domain.empty()) {
        rule->domain = *to_d;
      }
      if (auto loc = flag_val("-location"); loc.has_value()) {
        rule->location = (*loc == "from") ? "self" : ((*loc == "to") ? "parent" : *loc);
      }
      if (auto pins = flag_val("-pins"); pins.has_value()) {
        rule->elements = SplitWhitespace(*pins);
      }
    }
  }

  if (!seen_end_design && diags != nullptr) {
    diags->EmitWarning(DiagnosticCode::kElabGeneral,
                       "CPF 2.0 script did not contain a terminating 'end_design'", {});
  }
  return out;
}

Result<PowerIntent> ParseCpfFile(const std::filesystem::path& path, DiagnosticBag* diags) {
  std::ifstream ifs(path);
  if (!ifs.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("failed to open CPF file '{}'", path.string())));
  }
  std::ostringstream ss;
  ss << ifs.rdbuf();
  return ParseCpf(ss.str(), diags);
}

std::vector<LpViolation> ValidatePowerIntent(const PowerIntent& intent,
                                             const sema::ElaboratedDesign* design,
                                             const ir_rtl::Netlist* /*nl*/) {
  std::vector<LpViolation> violations;

  std::set<std::string> known_instances;
  if (design != nullptr) {
    for (const sema::ElaboratedInstance& root : design->roots) {
      CollectInstancePaths(root, known_instances);
    }
  }

  // 1. Verify domain elements resolve when an elaborated design is provided.
  for (const PowerDomain& pd : intent.domains) {
    if (pd.primary_supply_set.empty() && pd.primary_power_net.empty()) {
      violations.push_back(LpViolation{
          .rule_id = "LP-DOM-001",
          .severity = LpViolationSeverity::kWarning,
          .domain = pd.name,
          .target = pd.name,
          .message = sv::Format("power domain '{}' has no primary supply set or primary power net",
                                pd.name),
      });
    }
    if (!known_instances.empty()) {
      for (const std::string& el : pd.elements) {
        if (el == ".") {
          continue;
        }
        bool matched = known_instances.contains(el);
        if (!matched) {
          for (const std::string& p : known_instances) {
            if (p.ends_with("." + el)) {
              matched = true;
              break;
            }
          }
        }
        if (!matched) {
          violations.push_back(LpViolation{
              .rule_id = "LP-DOM-002",
              .severity = LpViolationSeverity::kError,
              .domain = pd.name,
              .target = el,
              .message =
                  sv::Format("power domain '{}' references unknown instance '{}'", pd.name, el),
          });
        }
      }
    }
  }

  // 2. Switchable domains require isolation rules (`LP-ISO-001`) and safe isolation supply
  // (`LP-ISO-002`: isolation supply cannot be the switched domain's own primary supply).
  for (const PowerSwitch& sw : intent.switches) {
    const PowerDomain* pd = intent.FindDomain(sw.domain);
    if (pd == nullptr) {
      violations.push_back(LpViolation{
          .rule_id = "LP-SW-001",
          .severity = LpViolationSeverity::kError,
          .domain = sw.domain,
          .target = sw.name,
          .message = sv::Format("power switch '{}' references unknown power domain '{}'", sw.name,
                                sw.domain),
      });
      continue;
    }
    bool has_iso = false;
    for (const IsolationRule& iso : intent.isolations) {
      if (iso.domain == sw.domain) {
        has_iso = true;
        if (!iso.isolation_power_net.empty() && iso.isolation_power_net == sw.output_supply) {
          violations.push_back(LpViolation{
              .rule_id = "LP-ISO-002",
              .severity = LpViolationSeverity::kError,
              .domain = sw.domain,
              .target = iso.name,
              .message = sv::Format("isolation rule '{}' on switchable domain '{}' is powered by "
                                    "its own switched output supply '{}'",
                                    iso.name, sw.domain, sw.output_supply),
          });
        }
        if (!iso.isolation_supply_set.empty() && !pd->primary_supply_set.empty() &&
            iso.isolation_supply_set == pd->primary_supply_set) {
          violations.push_back(LpViolation{
              .rule_id = "LP-ISO-002",
              .severity = LpViolationSeverity::kError,
              .domain = sw.domain,
              .target = iso.name,
              .message = sv::Format("isolation rule '{}' on switchable domain '{}' uses the "
                                    "domain's own primary supply set '{}'",
                                    iso.name, sw.domain, pd->primary_supply_set),
          });
        }
      }
    }
    if (!has_iso) {
      violations.push_back(LpViolation{
          .rule_id = "LP-ISO-001",
          .severity = LpViolationSeverity::kError,
          .domain = sw.domain,
          .target = sw.domain,
          .message =
              sv::Format("switchable power domain '{}' has no set_isolation rule", sw.domain),
      });
    }
  }

  // 3. Retention rules must specify both save & restore control signals (`LP-RET-001`).
  for (const RetentionRule& ret : intent.retentions) {
    if (ret.save_signal.empty() || ret.restore_signal.empty()) {
      violations.push_back(LpViolation{
          .rule_id = "LP-RET-001",
          .severity = LpViolationSeverity::kError,
          .domain = ret.domain,
          .target = ret.name,
          .message = sv::Format("retention rule '{}' on domain '{}' is missing save/restore signal",
                                ret.name, ret.domain),
      });
    }
  }

  // 4. Power State Table (PST) semantic validation (`UPF-02`: `LP-PST-001`..`LP-PST-005`).
  {
    std::unordered_set<std::string> known_supplies;
    for (const SupplyPort& sp : intent.supply_ports) {
      known_supplies.insert(sp.name);
    }
    for (const SupplyNet& sn : intent.supply_nets) {
      known_supplies.insert(sn.name);
    }
    for (const SupplySet& ss : intent.supply_sets) {
      known_supplies.insert(ss.name);
      if (!ss.power_net.empty()) {
        known_supplies.insert(ss.power_net);
        known_supplies.insert(ss.name + ".power");
      }
      if (!ss.ground_net.empty()) {
        known_supplies.insert(ss.ground_net);
        known_supplies.insert(ss.name + ".ground");
      }
    }
    for (const PowerDomain& pd : intent.domains) {
      known_supplies.insert(pd.name);
      if (!pd.primary_power_net.empty()) {
        known_supplies.insert(pd.primary_power_net);
      }
      if (!pd.primary_ground_net.empty()) {
        known_supplies.insert(pd.primary_ground_net);
      }
      if (!pd.primary_supply_set.empty()) {
        known_supplies.insert(pd.primary_supply_set);
      }
    }
    for (const PowerSwitch& sw : intent.switches) {
      if (!sw.input_supply.empty()) {
        known_supplies.insert(sw.input_supply);
      }
      if (!sw.output_supply.empty()) {
        known_supplies.insert(sw.output_supply);
      }
    }
    std::unordered_set<std::string> all_declared_states;
    std::unordered_map<std::string, std::unordered_set<std::string>> supply_declared_states;
    for (const PowerState& ps : intent.power_states) {
      known_supplies.insert(ps.object_name);
      if (!ps.state_name.empty()) {
        all_declared_states.insert(ps.state_name);
        supply_declared_states[ps.object_name].insert(ps.state_name);
        if (const SupplySet* ss = intent.FindSupplySet(ps.object_name); ss != nullptr) {
          if (!ss->power_net.empty()) {
            supply_declared_states[ss->power_net].insert(ps.state_name);
            supply_declared_states[ss->name + ".power"].insert(ps.state_name);
          }
          if (!ss->ground_net.empty()) {
            supply_declared_states[ss->ground_net].insert(ps.state_name);
            supply_declared_states[ss->name + ".ground"].insert(ps.state_name);
          }
        }
      }
    }

    for (const auto& [pname, sname] : intent.orphan_pst_states) {
      violations.push_back(LpViolation{
          .rule_id = "LP-PST-004",
          .severity = LpViolationSeverity::kError,
          .domain = pname,
          .target = sname,
          .message = sv::Format("add_pst_state '{}' references undefined PST '{}'", sname, pname),
      });
    }
    for (const PstTransition& tr : intent.orphan_pst_transitions) {
      violations.push_back(LpViolation{
          .rule_id = "LP-PST-004",
          .severity = LpViolationSeverity::kError,
          .domain = tr.pst_name,
          .target = tr.from_state + "->" + tr.to_state,
          .message = sv::Format("PST transition '{} -> {}' references undefined PST '{}'",
                                tr.from_state, tr.to_state, tr.pst_name),
      });
    }

    for (const PowerStateTable& pst : intent.psts) {
      for (const std::string& sup : pst.supplies) {
        std::string base_sup = sup;
        if (const size_t dot = sup.find('.'); dot != std::string::npos) {
          base_sup = sup.substr(0u, dot);
        }
        if (!known_supplies.contains(sup) && !known_supplies.contains(base_sup)) {
          violations.push_back(LpViolation{
              .rule_id = "LP-PST-002",
              .severity = LpViolationSeverity::kError,
              .domain = pst.name,
              .target = sup,
              .message = sv::Format("PST '{}' references undefined supply '{}'", pst.name, sup),
          });
        }
      }

      std::unordered_set<std::string> defined_row_names;
      for (const PstRow& row : pst.rows) {
        if (!defined_row_names.insert(row.state_name).second) {
          violations.push_back(LpViolation{
              .rule_id = "LP-PST-005",
              .severity = LpViolationSeverity::kError,
              .domain = pst.name,
              .target = row.state_name,
              .message =
                  sv::Format("duplicate PST state '{}' in table '{}'", row.state_name, pst.name),
          });
        }
        if (row.supply_states.size() != pst.supplies.size()) {
          violations.push_back(LpViolation{
              .rule_id = "LP-PST-001",
              .severity = LpViolationSeverity::kError,
              .domain = pst.name,
              .target = row.state_name,
              .message = sv::Format(
                  "PST state '{}' in table '{}' has {} supply state(s), expected {} to match "
                  "create_pst -supplies",
                  row.state_name, pst.name, row.supply_states.size(), pst.supplies.size()),
          });
          continue;
        }
        for (size_t i = 0; i < row.supply_states.size(); ++i) {
          const std::string& st = row.supply_states[i];
          const std::string& sup = pst.supplies[i];
          if (st == "*" || st == "-") {
            continue;
          }
          const auto sit = supply_declared_states.find(sup);
          const bool has_per_supply_multi =
              (sit != supply_declared_states.end() && sit->second.size() >= 2u);
          const bool known_globally = all_declared_states.contains(st);
          const bool known_for_supply =
              (sit != supply_declared_states.end() && sit->second.contains(st));
          if (!known_globally || (has_per_supply_multi && !known_for_supply)) {
            violations.push_back(LpViolation{
                .rule_id = "LP-PST-003",
                .severity = LpViolationSeverity::kError,
                .domain = pst.name,
                .target = row.state_name,
                .message = sv::Format("PST state '{}' in table '{}' references undefined supply "
                                      "state '{}' for supply '{}'",
                                      row.state_name, pst.name, st, sup),
            });
          }
        }
      }

      for (const PstTransition& tr : pst.transitions) {
        if (!defined_row_names.contains(tr.from_state) ||
            !defined_row_names.contains(tr.to_state)) {
          violations.push_back(LpViolation{
              .rule_id = "LP-PST-004",
              .severity = LpViolationSeverity::kError,
              .domain = pst.name,
              .target = tr.from_state + "->" + tr.to_state,
              .message = sv::Format("PST transition '{} -> {}' in table '{}' references undefined "
                                    "PST state",
                                    tr.from_state, tr.to_state, pst.name),
          });
        }
      }
    }
  }

  // 5. Level-shifter checks across voltage-domain crossings (`UPF-05`: `LP-LS-001`..`LP-LS-003`).
  {
    std::unordered_map<std::string, double> domain_voltages;
    for (const PowerDomain& pd : intent.domains) {
      if (const std::optional<double> v = ResolveDomainNominalVoltage(intent, pd); v.has_value()) {
        domain_voltages[pd.name] = *v;
      }
    }

    auto has_ls_for_crossing = [&](const std::string& da, double va, const std::string& db,
                                   double vb) -> bool {
      for (const LevelShifterRule& ls : intent.level_shifters) {
        if (ls.domain != da && ls.domain != db) {
          continue;
        }
        if (ls.rule == "both") {
          return true;
        }
        const double v_dom = (ls.domain == da) ? va : vb;
        const double v_other = (ls.domain == da) ? vb : va;
        if (ls.rule == "low_to_high") {
          if ((ls.applies_to == "outputs" && v_dom < v_other) ||
              (ls.applies_to == "inputs" && v_other < v_dom) || ls.applies_to == "both") {
            return true;
          }
        } else if (ls.rule == "high_to_low") {
          if ((ls.applies_to == "outputs" && v_dom > v_other) ||
              (ls.applies_to == "inputs" && v_other > v_dom) || ls.applies_to == "both") {
            return true;
          }
        }
      }
      return false;
    };

    // LP-LS-001: Missing level shifter across distinct-voltage domain crossings.
    for (size_t i = 0; i < intent.domains.size(); ++i) {
      const auto vit_a = domain_voltages.find(intent.domains[i].name);
      if (vit_a == domain_voltages.end()) {
        continue;
      }
      for (size_t j = i + 1u; j < intent.domains.size(); ++j) {
        const auto vit_b = domain_voltages.find(intent.domains[j].name);
        if (vit_b == domain_voltages.end()) {
          continue;
        }
        if (std::fabs(vit_a->second - vit_b->second) > 1e-6) {
          if (!has_ls_for_crossing(intent.domains[i].name, vit_a->second, intent.domains[j].name,
                                   vit_b->second)) {
            violations.push_back(LpViolation{
                .rule_id = "LP-LS-001",
                .severity = LpViolationSeverity::kError,
                .domain = intent.domains[j].name,
                .target = intent.domains[i].name + "->" + intent.domains[j].name,
                .message = sv::Format(
                    "voltage-domain crossing between '{}' ({}V) and '{}' ({}V) is missing a "
                    "level shifter rule",
                    intent.domains[i].name, vit_a->second, intent.domains[j].name, vit_b->second),
            });
          }
        }
      }
    }

    // LP-LS-002 (redundant same-voltage LS) and LP-LS-003 (unknown domain / invalid direction).
    for (const LevelShifterRule& ls : intent.level_shifters) {
      if (intent.FindDomain(ls.domain) == nullptr) {
        violations.push_back(LpViolation{
            .rule_id = "LP-LS-003",
            .severity = LpViolationSeverity::kError,
            .domain = ls.domain,
            .target = ls.name,
            .message = sv::Format("level shifter rule '{}' references unknown power domain '{}'",
                                  ls.name, ls.domain),
        });
        continue;
      }
      const auto vit = domain_voltages.find(ls.domain);
      if (vit == domain_voltages.end() || domain_voltages.size() < 2u) {
        continue;
      }
      bool any_diff_voltage = false;
      bool any_higher = false;
      bool any_lower = false;
      for (const auto& [other_dom, other_v] : domain_voltages) {
        if (other_dom == ls.domain) {
          continue;
        }
        if (std::fabs(other_v - vit->second) > 1e-6) {
          any_diff_voltage = true;
          if (other_v > vit->second) {
            any_higher = true;
          } else {
            any_lower = true;
          }
        }
      }
      if (!any_diff_voltage) {
        violations.push_back(LpViolation{
            .rule_id = "LP-LS-002",
            .severity = LpViolationSeverity::kWarning,
            .domain = ls.domain,
            .target = ls.name,
            .message = sv::Format(
                "level shifter rule '{}' on domain '{}' ({}V) is redundant because all domains "
                "share the same nominal voltage",
                ls.name, ls.domain, vit->second),
        });
      } else if (ls.applies_to == "outputs") {
        if (ls.rule == "low_to_high" && !any_higher) {
          violations.push_back(LpViolation{
              .rule_id = "LP-LS-003",
              .severity = LpViolationSeverity::kError,
              .domain = ls.domain,
              .target = ls.name,
              .message = sv::Format(
                  "level shifter rule '{}' on domain '{}' ({}V) specifies 'low_to_high' but no "
                  "communicating domain has a higher voltage",
                  ls.name, ls.domain, vit->second),
          });
        } else if (ls.rule == "high_to_low" && !any_lower) {
          violations.push_back(LpViolation{
              .rule_id = "LP-LS-003",
              .severity = LpViolationSeverity::kError,
              .domain = ls.domain,
              .target = ls.name,
              .message = sv::Format(
                  "level shifter rule '{}' on domain '{}' ({}V) specifies 'high_to_low' but no "
                  "communicating domain has a lower voltage",
                  ls.name, ls.domain, vit->second),
          });
        }
      }
    }
  }

  return violations;
}

std::string DumpPowerIntentJson(const PowerIntent& intent) {
  std::string out;
  out.reserve(1024);
  out += "{\n";
  out += sv::Format("  \"upf_version\": {},\n", EscapeJson(intent.upf_version));
  out += sv::Format("  \"top_scope\": {},\n", EscapeJson(intent.top_scope));

  out += "  \"domains\": [";
  for (size_t i = 0; i < intent.domains.size(); ++i) {
    if (i > 0) {
      out += ", ";
    }
    const PowerDomain& d = intent.domains[i];
    out += sv::Format(
        "{\"name\": {}, \"scope\": {}, \"primary_supply_set\": {}, "
        "\"primary_power_net\": {}, \"switchable\": {}}",
        EscapeJson(d.name), EscapeJson(d.scope), EscapeJson(d.primary_supply_set),
        EscapeJson(d.primary_power_net), intent.HasSwitchableDomain(d.name) ? "true" : "false");
  }
  out += "],\n";

  out += sv::Format(
      "  \"counts\": {\"supply_ports\": {}, \"supply_nets\": {}, "
      "\"supply_sets\": {}, \"switches\": {}, \"isolations\": {}, "
      "\"retentions\": {}, \"level_shifters\": {}, \"power_states\": {}, "
      "\"psts\": {}}\n",
      intent.supply_ports.size(), intent.supply_nets.size(), intent.supply_sets.size(),
      intent.switches.size(), intent.isolations.size(), intent.retentions.size(),
      intent.level_shifters.size(), intent.power_states.size(), intent.psts.size());
  out += "}\n";
  return out;
}

}  // namespace sv::ir_power
