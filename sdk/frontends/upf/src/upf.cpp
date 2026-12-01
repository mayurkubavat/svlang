#include "sv/ir_power/upf.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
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
      PowerState ps;
      ps.object_name = positional_name();
      if (auto st = flag_val("-state"); st.has_value()) {
        const auto parts = SplitWhitespace(*st);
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
          } else if (std::isdigit(static_cast<unsigned char>(parts[k][0])) != 0) {
            ps.voltage_nom = std::strtod(parts[k].c_str(), nullptr);
          }
        }
      }
      if (!ps.object_name.empty()) {
        out.power_states.push_back(std::move(ps));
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
      for (PowerStateTable& pst : out.psts) {
        if (pst.name == pname) {
          pst.rows.push_back(PstRow{.state_name = sname, .supply_states = SplitWhitespace(st_str)});
          break;
        }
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
