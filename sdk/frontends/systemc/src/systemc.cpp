/// @file
/// @brief SystemC (`SC_MODULE`, `sc_in`/`sc_out`, TLM-2.0 sockets) structural extractor and graph
/// projector.
///
/// Invariant: lightweight token-level parser with zero external SystemC header dependencies.

#include "sv/ir_sc/systemc.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "sv/base/format.hpp"
#include "sv/base/ids.hpp"
#include "sv/base/logic4.hpp"
#include "sv/spine/overlay.hpp"

namespace sv::ir_sc {

namespace {

using ir_rtl::AsyncReset;
using ir_rtl::ClockSpec;
using ir_rtl::Edge;
using ir_rtl::Netlist;
using ir_rtl::NetOp;
using ir_rtl::State;
using ir_rtl::StateId;
using ir_rtl::TopPort;
using ir_rtl::ValueId;
using ir_rtl::ValueKind;
using ir_rtl::ValueNode;

std::string_view Trim(std::string_view s) noexcept {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1);
  }
  return s;
}

bool IsIdentStart(char c) noexcept {
  const auto u = static_cast<unsigned char>(c);
  return std::isalpha(u) != 0 || c == '_';
}

bool IsIdentChar(char c) noexcept {
  const auto u = static_cast<unsigned char>(c);
  return std::isalnum(u) != 0 || c == '_';
}

bool IsValidIdent(std::string_view s) noexcept {
  if (s.empty() || !IsIdentStart(s.front())) {
    return false;
  }
  for (const char c : s) {
    if (!IsIdentChar(c)) {
      return false;
    }
  }
  return true;
}

std::optional<uint32_t> ParseUint32(std::string_view s) noexcept {
  s = Trim(s);
  if (s.empty()) {
    return std::nullopt;
  }
  uint32_t val = 0;
  const char* begin = s.data();
  const char* end = s.data() + s.size();
  const auto res = std::from_chars(begin, end, val, 10);
  if (res.ec != std::errc{} || res.ptr != end) {
    return std::nullopt;
  }
  return val;
}

std::optional<uint64_t> ParseHexU64(std::string_view s) noexcept {
  s = Trim(s);
  if (s.starts_with("0x") || s.starts_with("0X")) {
    s.remove_prefix(2);
  }
  while (!s.empty() && (s.back() == 'u' || s.back() == 'U' || s.back() == 'l' || s.back() == 'L')) {
    s.remove_suffix(1);
  }
  if (s.empty()) {
    return std::nullopt;
  }
  uint64_t val = 0;
  const char* begin = s.data();
  const char* end = s.data() + s.size();
  const auto res = std::from_chars(begin, end, val, 16);
  if (res.ec != std::errc{} || res.ptr != end) {
    return std::nullopt;
  }
  return val;
}

std::string ScTypeFor(uint32_t width, bool is_signed) {
  const uint32_t w = width == 0u ? 1u : width;
  if (w == 1u && !is_signed) {
    return "bool";
  }
  if (w <= 64u) {
    return sv::Format("{}<{}>", is_signed ? "sc_int" : "sc_uint", w);
  }
  return sv::Format("{}<{}>", is_signed ? "sc_bigint" : "sc_biguint", w);
}

std::string SanitizeIdent(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 1u);
  for (const char c : s) {
    if (IsIdentChar(c)) {
      out.push_back(c);
    } else {
      out.push_back('_');
    }
  }
  if (out.empty() || std::isdigit(static_cast<unsigned char>(out.front())) != 0) {
    out.insert(out.begin(), '_');
  }
  return out;
}

std::string FormatConstHex(const Logic4& v) {
  if (v.Width() <= 64u) {
    if (const auto u = v.ToU64(); u.has_value()) {
      std::array<char, 24> buf{};
      const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), *u, 16);
      if (res.ec == std::errc{}) {
        std::string out = "0x";
        out.append(buf.data(), static_cast<size_t>(res.ptr - buf.data()));
        out.append("ULL");
        return out;
      }
    }
  }
  std::string bin = "\"0b";
  bin.reserve(4u + v.Width());
  for (uint32_t i = v.Width(); i > 0u; --i) {
    bin.push_back(v.Bit(i - 1u) == Bit4::kOne ? '1' : '0');
  }
  bin.push_back('"');
  return bin;
}

std::string EmitOpExprSc(const ValueNode& n) {
  auto arg = [&](size_t i) -> std::string {
    return i < n.args.size() ? sv::Format("v{}", n.args[i].raw) : std::string("0");
  };
  switch (n.op) {
    case NetOp::kAdd:
      return sv::Format("({} + {})", arg(0), arg(1));
    case NetOp::kSub:
      return sv::Format("({} - {})", arg(0), arg(1));
    case NetOp::kMul:
      return sv::Format("({} * {})", arg(0), arg(1));
    case NetOp::kUDiv:
    case NetOp::kSDiv:
      return sv::Format("({} != 0 ? ({} / {}) : 0)", arg(1), arg(0), arg(1));
    case NetOp::kUMod:
    case NetOp::kSMod:
      return sv::Format("({} != 0 ? ({} % {}) : 0)", arg(1), arg(0), arg(1));
    case NetOp::kBitAnd:
      return sv::Format("({} & {})", arg(0), arg(1));
    case NetOp::kBitOr:
      return sv::Format("({} | {})", arg(0), arg(1));
    case NetOp::kBitXor:
      return sv::Format("({} ^ {})", arg(0), arg(1));
    case NetOp::kBitNot:
      return sv::Format("(~{})", arg(0));
    case NetOp::kShl:
      return sv::Format("({} << {})", arg(0), arg(1));
    case NetOp::kLShr:
    case NetOp::kAShr:
      return sv::Format("({} >> {})", arg(0), arg(1));
    case NetOp::kEq:
    case NetOp::kCaseEq:
      return sv::Format("({} == {})", arg(0), arg(1));
    case NetOp::kNeq:
    case NetOp::kCaseNeq:
      return sv::Format("({} != {})", arg(0), arg(1));
    case NetOp::kULt:
    case NetOp::kSLt:
      return sv::Format("({} < {})", arg(0), arg(1));
    case NetOp::kULe:
    case NetOp::kSLe:
      return sv::Format("({} <= {})", arg(0), arg(1));
    case NetOp::kUGt:
    case NetOp::kSGt:
      return sv::Format("({} > {})", arg(0), arg(1));
    case NetOp::kUGe:
    case NetOp::kSGe:
      return sv::Format("({} >= {})", arg(0), arg(1));
    case NetOp::kMux:
      return sv::Format("({} ? {} : {})", arg(0), arg(1), arg(2));
    case NetOp::kSlice:
      return sv::Format("sv_sc_slice<{}, {}>({})", n.slice_hi, n.slice_lo, arg(0));
    case NetOp::kZeroExt:
      return sv::Format("sv_sc_zext<{}>({})", n.width, arg(0));
    case NetOp::kSignExt:
      return sv::Format("sv_sc_sext<{}>({})", n.width, arg(0));
    case NetOp::kConcat: {
      std::string out = "sv_sc_concat(";
      for (size_t i = 0; i < n.args.size(); ++i) {
        if (i > 0u) {
          out += ", ";
        }
        out += arg(i);
      }
      out.push_back(')');
      return out;
    }
    case NetOp::kRedOr:
      return sv::Format("sv_sc_redor({})", arg(0));
    case NetOp::kRedAnd:
      return sv::Format("sv_sc_redand({})", arg(0));
    case NetOp::kRedXor:
      return sv::Format("sv_sc_redxor({})", arg(0));
    case NetOp::kLogNot:
      return sv::Format("(!{})", arg(0));
    case NetOp::kLogAnd:
      return sv::Format("({} && {})", arg(0), arg(1));
    case NetOp::kLogOr:
      return sv::Format("({} || {})", arg(0), arg(1));
    case NetOp::kIsUnknown:
      return sv::Format("sv_sc_isunknown({})", arg(0));
  }
  return "0";
}

// =============================================================================
// SystemC Type & Helper Parsing
// =============================================================================

struct ParsedScType {
  uint32_t width = 1;
  bool is_signed = false;
};

std::string_view StripScNamespace(std::string_view t) noexcept {
  t = Trim(t);
  if (t.starts_with("::")) {
    t.remove_prefix(2);
  }
  if (t.starts_with("sc_core::")) {
    t.remove_prefix(9);
  } else if (t.starts_with("sc_dt::")) {
    t.remove_prefix(7);
  } else if (t.starts_with("std::")) {
    t.remove_prefix(5);
  }
  return Trim(t);
}

std::optional<ParsedScType> ParseScType(std::string_view t) {
  t = StripScNamespace(t);
  if (t == "bool" || t == "sc_bit" || t == "sc_logic") {
    return ParsedScType{.width = 1u, .is_signed = false};
  }
  if (t == "uint8_t") {
    return ParsedScType{.width = 8u, .is_signed = false};
  }
  if (t == "int8_t") {
    return ParsedScType{.width = 8u, .is_signed = true};
  }
  if (t == "uint16_t") {
    return ParsedScType{.width = 16u, .is_signed = false};
  }
  if (t == "int16_t") {
    return ParsedScType{.width = 16u, .is_signed = true};
  }
  if (t == "uint32_t" || t == "unsigned" || t == "unsigned int") {
    return ParsedScType{.width = 32u, .is_signed = false};
  }
  if (t == "int32_t" || t == "int") {
    return ParsedScType{.width = 32u, .is_signed = true};
  }
  if (t == "uint64_t") {
    return ParsedScType{.width = 64u, .is_signed = false};
  }
  if (t == "int64_t") {
    return ParsedScType{.width = 64u, .is_signed = true};
  }

  const auto parse_template = [&](std::string_view prefix,
                                  bool is_signed) -> std::optional<ParsedScType> {
    if (!t.starts_with(prefix)) {
      return std::nullopt;
    }
    const size_t lt = t.find('<');
    const size_t gt = t.rfind('>');
    if (lt == std::string_view::npos || gt == std::string_view::npos || gt <= lt + 1u) {
      return std::nullopt;
    }
    const std::string_view head = Trim(t.substr(0, lt));
    if (head != prefix) {
      return std::nullopt;
    }
    const auto w = ParseUint32(t.substr(lt + 1u, gt - lt - 1u));
    if (!w.has_value() || *w == 0u) {
      return std::nullopt;
    }
    return ParsedScType{.width = *w, .is_signed = is_signed};
  };

  if (auto r = parse_template("sc_uint", false)) {
    return r;
  }
  if (auto r = parse_template("sc_biguint", false)) {
    return r;
  }
  if (auto r = parse_template("sc_bv", false)) {
    return r;
  }
  if (auto r = parse_template("sc_lv", false)) {
    return r;
  }
  if (auto r = parse_template("sc_int", true)) {
    return r;
  }
  if (auto r = parse_template("sc_bigint", true)) {
    return r;
  }
  return std::nullopt;
}

size_t FindMatchingAngle(std::string_view s, size_t lt) noexcept {
  int depth = 0;
  for (size_t i = lt; i < s.size(); ++i) {
    if (s[i] == '<') {
      ++depth;
    } else if (s[i] == '>') {
      --depth;
      if (depth == 0) {
        return i;
      }
    }
  }
  return std::string_view::npos;
}

std::vector<std::string_view> SplitTopLevelComma(std::string_view s) {
  std::vector<std::string_view> parts;
  int angle = 0;
  int paren = 0;
  int brace = 0;
  size_t start = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (c == '<') {
      ++angle;
    } else if (c == '>' && angle > 0) {
      --angle;
    } else if (c == '(') {
      ++paren;
    } else if (c == ')' && paren > 0) {
      --paren;
    } else if (c == '{') {
      ++brace;
    } else if (c == '}' && brace > 0) {
      --brace;
    } else if (c == ',' && angle == 0 && paren == 0 && brace == 0) {
      parts.push_back(Trim(s.substr(start, i - start)));
      start = i + 1u;
    }
  }
  const std::string_view tail = Trim(s.substr(start));
  if (!tail.empty()) {
    parts.push_back(tail);
  }
  return parts;
}

std::optional<std::string> ExtractModuleHeaderName(std::string_view header) {
  header = Trim(header);
  if (header.starts_with("SC_MODULE")) {
    const size_t lp = header.find('(');
    const size_t rp = header.find(')');
    if (lp != std::string_view::npos && rp != std::string_view::npos && rp > lp + 1u) {
      const std::string_view name = Trim(header.substr(lp + 1u, rp - lp - 1u));
      if (IsValidIdent(name)) {
        return std::string(name);
      }
    }
    return std::nullopt;
  }

  std::string_view rest = header;
  if (rest.starts_with("struct ") || rest.starts_with("struct\t") || rest.starts_with("struct\n")) {
    rest = Trim(rest.substr(6));
  } else if (rest.starts_with("class ") || rest.starts_with("class\t") ||
             rest.starts_with("class\n")) {
    rest = Trim(rest.substr(5));
  } else {
    return std::nullopt;
  }

  const size_t colon = rest.find(':');
  if (colon == std::string_view::npos) {
    return std::nullopt;
  }
  const std::string_view name_part = Trim(rest.substr(0, colon));
  const std::string_view bases = Trim(rest.substr(colon + 1u));
  if (bases.find("sc_module") == std::string_view::npos) {
    return std::nullopt;
  }
  // Handle optional `final` or attributes after class name.
  size_t name_end = 0;
  while (name_end < name_part.size() && IsIdentChar(name_part[name_end])) {
    ++name_end;
  }
  const std::string_view name = name_part.substr(0, name_end);
  if (!IsValidIdent(name)) {
    return std::nullopt;
  }
  return std::string(name);
}

// =============================================================================
// Lightweight SystemC `SC_MODULE` RTL Parser -> `sv::ir_rtl::Netlist`
// =============================================================================

class ScParser {
 public:
  explicit ScParser(std::string_view src) : src_(src) {}

  Result<Netlist> Parse() {
    std::vector<std::string_view> lines;
    size_t pos = 0;
    while (pos < src_.size()) {
      const size_t nl = src_.find('\n', pos);
      if (nl == std::string_view::npos) {
        lines.push_back(src_.substr(pos));
        break;
      }
      lines.push_back(src_.substr(pos, nl - pos));
      pos = nl + 1u;
    }

    enum class Section : uint8_t { kDecl, kComb, kSeq };
    Section sec = Section::kDecl;

    struct PortDeclSc {
      std::string name;
      syntax::PortDir dir = syntax::PortDir::kInput;
      uint32_t width = 1;
      bool is_signed = false;
    };
    std::vector<PortDeclSc> ports;
    std::unordered_map<std::string, StateId> state_by_var;
    std::unordered_map<std::string, ValueId> val_by_var;
    std::unordered_map<std::string, ValueId> output_binding;
    std::optional<ClockSpec> default_clk;

    for (std::string_view raw_line : lines) {
      if (const size_t cpos = raw_line.find("//"); cpos != std::string_view::npos) {
        raw_line = raw_line.substr(0, cpos);
      }
      const std::string_view line = Trim(raw_line);
      if (line.empty()) {
        continue;
      }

      if (nl_.top_name.empty()) {
        std::string_view hdr = line;
        if (const size_t lb = hdr.find('{'); lb != std::string_view::npos) {
          hdr = hdr.substr(0, lb);
        }
        if (auto mod_name = ExtractModuleHeaderName(hdr); mod_name.has_value()) {
          nl_.top_name = std::move(*mod_name);
          continue;
        }
      }
      if (line.find("void eval_comb()") != std::string_view::npos) {
        sec = Section::kComb;
        continue;
      }
      if (line.find("void eval_seq()") != std::string_view::npos) {
        sec = Section::kSeq;
        continue;
      }
      if (line == "}" || line == "};") {
        sec = Section::kDecl;
        continue;
      }

      if (sec == Section::kDecl) {
        auto parse_channel = [&](std::string_view kind, syntax::PortDir dir,
                                 bool is_state) -> bool {
          std::string_view work = StripScNamespace(line);
          if (!work.starts_with(kind)) {
            return false;
          }
          const size_t lt = work.find('<');
          const size_t semi = work.find(';');
          if (lt == std::string_view::npos || semi == std::string_view::npos) {
            return false;
          }
          const size_t gt = FindMatchingAngle(work.substr(0, semi), lt);
          if (gt == std::string_view::npos) {
            return false;
          }
          const auto ty = ParseScType(work.substr(lt + 1u, gt - lt - 1u));
          if (!ty.has_value()) {
            return false;
          }
          std::string_view name_sv = Trim(work.substr(gt + 1u, semi - gt - 1u));
          if (const size_t lb = name_sv.find('{'); lb != std::string_view::npos) {
            name_sv = Trim(name_sv.substr(0, lb));
          }
          const std::string name(name_sv);
          if (name.empty()) {
            return false;
          }
          if (is_state) {
            const StateId sid = nl_.AddState(name, ty->width, ty->is_signed, true);
            state_by_var[name] = sid;
            val_by_var[name] = nl_.states[sid.Index()].value_id;
          } else {
            ports.push_back(PortDeclSc{
                .name = name,
                .dir = dir,
                .width = ty->width,
                .is_signed = ty->is_signed,
            });
            if (dir == syntax::PortDir::kInput || dir == syntax::PortDir::kInout) {
              val_by_var[name] = nl_.AddInput(name, ty->width, ty->is_signed, true);
            }
          }
          return true;
        };

        if (parse_channel("sc_in<", syntax::PortDir::kInput, false) ||
            parse_channel("sc_out<", syntax::PortDir::kOutput, false) ||
            parse_channel("sc_inout<", syntax::PortDir::kInout, false) ||
            parse_channel("sc_signal<", syntax::PortDir::kNone, true)) {
          continue;
        }
        // Parse `sensitive << clk.pos();` or `sensitive << clk.neg();`.
        if (line.starts_with("sensitive <<")) {
          const size_t dot = line.find('.');
          if (dot != std::string_view::npos) {
            const std::string sig(Trim(line.substr(12, dot - 12)));
            if (const auto it = val_by_var.find(sig);
                it != val_by_var.end() && !default_clk.has_value()) {
              const Edge edge =
                  (line.find(".neg()") != std::string_view::npos) ? Edge::kNegedge : Edge::kPosedge;
              default_clk = ClockSpec{.signal = nl_.ToBool(it->second), .edge = edge};
            }
          }
        }
        continue;
      }

      if (sec == Section::kComb) {
        if (const size_t wpos = line.find(".write("); wpos != std::string_view::npos) {
          const std::string pname(Trim(line.substr(0, wpos)));
          const size_t rp = line.find(')', wpos + 7u);
          if (rp != std::string_view::npos) {
            const std::string rhs_var(Trim(line.substr(wpos + 7u, rp - (wpos + 7u))));
            if (const auto vit = val_by_var.find(rhs_var); vit != val_by_var.end()) {
              output_binding[pname] = vit->second;
            }
          }
          continue;
        }
        if (line.starts_with("const ")) {
          const size_t eq = line.find('=');
          const size_t semi = line.rfind(';');
          if (eq == std::string_view::npos || semi == std::string_view::npos || semi <= eq) {
            continue;
          }
          const std::string_view lhs_part = Trim(line.substr(6, eq - 6));
          const size_t sp = lhs_part.rfind(' ');
          if (sp == std::string_view::npos) {
            continue;
          }
          const auto ty = ParseScType(lhs_part.substr(0, sp));
          const std::string var_name(Trim(lhs_part.substr(sp + 1u)));
          const std::string_view rhs_str = Trim(line.substr(eq + 1u, semi - eq - 1u));
          if (!ty.has_value()) {
            continue;
          }
          SV_ASSIGN_OR_RETURN(ValueId vid, ParseSsaRhs(rhs_str, *ty, val_by_var));
          val_by_var[var_name] = vid;
        }
        continue;
      }

      if (sec == Section::kSeq) {
        if (line.starts_with("if (")) {
          const size_t rp = line.find(')');
          const size_t epos = line.find("else ");
          if (rp != std::string_view::npos && epos != std::string_view::npos) {
            std::string_view rst_cond = Trim(line.substr(4, rp - 4));
            bool active_high = true;
            if (!rst_cond.empty() && rst_cond.front() == '!') {
              active_high = false;
              rst_cond = Trim(rst_cond.substr(1));
            }
            const std::string_view then_part = Trim(line.substr(rp + 1u, epos - (rp + 1u)));
            const std::string_view else_part = Trim(line.substr(epos + 5u));
            const auto parse_write =
                [](std::string_view s) -> std::optional<std::pair<std::string, std::string>> {
              const size_t wp = s.find(".write(");
              const size_t cl = s.find(')', wp == std::string_view::npos ? 0u : wp + 7u);
              if (wp == std::string_view::npos || cl == std::string_view::npos) {
                return std::nullopt;
              }
              return std::make_pair(std::string(Trim(s.substr(0, wp))),
                                    std::string(Trim(s.substr(wp + 7u, cl - (wp + 7u)))));
            };
            const auto tw = parse_write(then_part);
            const auto ew = parse_write(else_part);
            if (tw.has_value() && ew.has_value()) {
              if (const auto sit = state_by_var.find(tw->first); sit != state_by_var.end()) {
                State& st = nl_.states[sit->second.Index()];
                if (default_clk.has_value()) {
                  st.clock = default_clk;
                }
                if (const auto nit = val_by_var.find(ew->second); nit != val_by_var.end()) {
                  st.next = nl_.Resize(nit->second, st.width, st.is_signed);
                }
                if (const auto rsig = val_by_var.find(std::string(rst_cond));
                    rsig != val_by_var.end()) {
                  if (const auto rval = val_by_var.find(tw->second); rval != val_by_var.end()) {
                    st.async_reset = AsyncReset{
                        .signal = nl_.ToBool(rsig->second),
                        .active_high = active_high,
                        .value = nl_.Resize(rval->second, st.width, st.is_signed),
                    };
                  }
                }
              }
            }
          }
        } else if (const size_t wpos = line.find(".write("); wpos != std::string_view::npos) {
          const std::string svar(Trim(line.substr(0, wpos)));
          const size_t rp = line.find(')', wpos + 7u);
          if (rp != std::string_view::npos) {
            const std::string nvar(Trim(line.substr(wpos + 7u, rp - (wpos + 7u))));
            if (const auto sit = state_by_var.find(svar); sit != state_by_var.end()) {
              if (const auto nit = val_by_var.find(nvar); nit != val_by_var.end()) {
                State& st = nl_.states[sit->second.Index()];
                if (default_clk.has_value()) {
                  st.clock = default_clk;
                }
                st.next = nl_.Resize(nit->second, st.width, st.is_signed);
              }
            }
          }
        }
      }
    }

    if (nl_.top_name.empty()) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "no SC_MODULE(...) declaration found in SystemC source"));
    }

    // Backfill default clock parsed in `SC_CTOR(...)` (which appears after `eval_seq()`).
    if (default_clk.has_value()) {
      for (State& st : nl_.states) {
        if (!st.clock.has_value()) {
          st.clock = default_clk;
        }
      }
    }

    for (const PortDeclSc& p : ports) {
      ValueId vid = ValueId::Invalid();
      if (p.dir == syntax::PortDir::kInput) {
        vid = val_by_var.at(p.name);
      } else if (const auto oit = output_binding.find(p.name); oit != output_binding.end()) {
        vid = nl_.Resize(oit->second, p.width, p.is_signed);
      } else if (const auto iit = val_by_var.find(p.name); iit != val_by_var.end()) {
        vid = iit->second;
      } else {
        vid = nl_.AddConstU64(p.width, 0u, p.is_signed);
      }
      nl_.ports.push_back(TopPort{
          .name = p.name,
          .dir = p.dir,
          .width = p.width,
          .is_signed = p.is_signed,
          .four_state = true,
          .value = vid,
      });
    }

    SV_RETURN_IF_ERROR(nl_.VerifyTopology());
    return std::move(nl_);
  }

 private:
  Result<ValueId> ParseSsaRhs(std::string_view rhs, const ParsedScType& ty,
                              const std::unordered_map<std::string, ValueId>& env) {
    rhs = Trim(rhs);
    // Port or state read: `<name>.read()`
    if (rhs.ends_with(".read()")) {
      const std::string sym(Trim(rhs.substr(0, rhs.size() - 7u)));
      if (const auto it = env.find(sym); it != env.end()) {
        return it->second;
      }
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, sv::Format("unknown SystemC symbol '{}'", sym)));
    }
    // Literal: `0x...ULL` or `"0b..."`
    if (rhs.starts_with("0x") || rhs.starts_with("0X")) {
      const uint64_t u = ParseHexU64(rhs).value_or(0u);
      return nl_.AddConstU64(ty.width, u, ty.is_signed);
    }
    if (rhs.size() >= 4u && rhs.starts_with("\"0b") && rhs.ends_with('"')) {
      const std::string_view bits = rhs.substr(3, rhs.size() - 4u);
      Logic4 val = Logic4::Zero(ty.width, ty.is_signed);
      for (size_t i = 0; i < bits.size() && i < ty.width; ++i) {
        const char ch = bits[bits.size() - 1u - i];
        val.SetBit(static_cast<uint32_t>(i), ch == '1' ? Bit4::kOne : Bit4::kZero);
      }
      return nl_.AddConst(std::move(val));
    }

    // Helper calls (supporting both `sv_sc_*` and legacy `svcc_*` prefixes).
    const auto strip_helper_prefix =
        [](std::string_view s, std::string_view suffix) -> std::optional<std::string_view> {
      if (s.starts_with("sv_sc_")) {
        const std::string_view rest = s.substr(6);
        if (rest.starts_with(suffix)) {
          return rest.substr(suffix.size());
        }
      } else if (s.starts_with("svcc_")) {
        const std::string_view rest = s.substr(5);
        if (rest.starts_with(suffix)) {
          return rest.substr(suffix.size());
        }
      }
      return std::nullopt;
    };

    if (const auto rest = strip_helper_prefix(rhs, "slice<"); rest.has_value()) {
      const size_t comma = rest->find(',');
      const size_t gt = rest->find('>');
      const size_t lp = rest->find('(', gt);
      const size_t rp = rest->rfind(')');
      if (comma != std::string_view::npos && gt != std::string_view::npos &&
          lp != std::string_view::npos && rp != std::string_view::npos) {
        const uint32_t hi = ParseUint32(rest->substr(0, comma)).value_or(0u);
        const uint32_t lo = ParseUint32(rest->substr(comma + 1u, gt - comma - 1u)).value_or(0u);
        const std::string arg(Trim(rest->substr(lp + 1u, rp - lp - 1u)));
        if (const auto it = env.find(arg); it != env.end()) {
          return nl_.AddSlice(it->second, hi, lo);
        }
      }
    }
    if (const auto rest_z = strip_helper_prefix(rhs, "zext<"),
        rest_s = strip_helper_prefix(rhs, "sext<");
        rest_z.has_value() || rest_s.has_value()) {
      const bool is_s = rest_s.has_value();
      const std::string_view rest = is_s ? *rest_s : *rest_z;
      const size_t lp = rest.find('(');
      const size_t rp = rest.rfind(')');
      if (lp != std::string_view::npos && rp != std::string_view::npos) {
        const std::string arg(Trim(rest.substr(lp + 1u, rp - lp - 1u)));
        if (const auto it = env.find(arg); it != env.end()) {
          return nl_.AddOp(is_s ? NetOp::kSignExt : NetOp::kZeroExt, ty.width, ty.is_signed,
                           {it->second});
        }
      }
    }
    if (const auto rest = strip_helper_prefix(rhs, "concat(");
        rest.has_value() && rest->ends_with(')')) {
      const std::string_view inside = rest->substr(0, rest->size() - 1u);
      std::vector<ValueId> parts;
      for (const std::string_view tok : SplitTopLevelComma(inside)) {
        if (const auto it = env.find(std::string(tok)); it != env.end()) {
          parts.push_back(it->second);
        }
      }
      return nl_.AddConcat(std::move(parts));
    }
    static constexpr std::array<std::pair<std::string_view, NetOp>, 4> kUnaryHelpers{{
        {"redor(", NetOp::kRedOr},
        {"redand(", NetOp::kRedAnd},
        {"redxor(", NetOp::kRedXor},
        {"isunknown(", NetOp::kIsUnknown},
    }};
    for (const auto& [fn, op] : kUnaryHelpers) {
      if (const auto rest = strip_helper_prefix(rhs, fn);
          rest.has_value() && rest->ends_with(')')) {
        const std::string arg(Trim(rest->substr(0, rest->size() - 1u)));
        if (const auto it = env.find(arg); it != env.end()) {
          return nl_.AddOp(op, 1u, false, {it->second});
        }
      }
    }

    // Strip outer parens for unary/binary/ternary ops.
    if (rhs.size() >= 2u && rhs.front() == '(' && rhs.back() == ')') {
      rhs = Trim(rhs.substr(1, rhs.size() - 2u));
    }
    // Guarded div/mod: `v1 != 0 ? (v0 / v1) : 0`
    if (const size_t qm = rhs.find(" != 0 ? ("); qm != std::string_view::npos) {
      const size_t cp = rhs.find(')', qm + 9u);
      if (cp != std::string_view::npos) {
        const std::string_view inner = Trim(rhs.substr(qm + 9u, cp - (qm + 9u)));
        const size_t divp = inner.find(" / ");
        const size_t modp = inner.find(" % ");
        const size_t op_pos = (divp != std::string_view::npos) ? divp : modp;
        if (op_pos != std::string_view::npos) {
          const std::string lhs_v(Trim(inner.substr(0, op_pos)));
          const std::string rhs_v(Trim(inner.substr(op_pos + 3u)));
          if (env.contains(lhs_v) && env.contains(rhs_v)) {
            const NetOp op = (divp != std::string_view::npos)
                                 ? (ty.is_signed ? NetOp::kSDiv : NetOp::kUDiv)
                                 : (ty.is_signed ? NetOp::kSMod : NetOp::kUMod);
            return nl_.AddOp(op, ty.width, ty.is_signed, {env.at(lhs_v), env.at(rhs_v)});
          }
        }
      }
    }
    // Ternary mux: `c ? t : f`
    if (const size_t q = rhs.find(" ? "); q != std::string_view::npos) {
      const size_t col = rhs.find(" : ", q + 3u);
      if (col != std::string_view::npos) {
        const std::string c(Trim(rhs.substr(0, q)));
        const std::string t(Trim(rhs.substr(q + 3u, col - (q + 3u))));
        const std::string f(Trim(rhs.substr(col + 3u)));
        if (env.contains(c) && env.contains(t) && env.contains(f)) {
          return nl_.AddMux(env.at(c), env.at(t), env.at(f));
        }
      }
    }
    // Unary `~v` / `!v`
    if (rhs.starts_with('~')) {
      const std::string a(Trim(rhs.substr(1)));
      if (env.contains(a)) {
        return nl_.AddOp(NetOp::kBitNot, ty.width, ty.is_signed, {env.at(a)});
      }
    }
    if (rhs.starts_with('!')) {
      const std::string a(Trim(rhs.substr(1)));
      if (env.contains(a)) {
        return nl_.AddOp(NetOp::kLogNot, 1u, false, {env.at(a)});
      }
    }
    // Binary ops.
    static constexpr std::array<std::pair<std::string_view, NetOp>, 16> kBinOps{{
        {" == ", NetOp::kEq},
        {" != ", NetOp::kNeq},
        {" <= ", NetOp::kULe},
        {" >= ", NetOp::kUGe},
        {" << ", NetOp::kShl},
        {" >> ", NetOp::kLShr},
        {" && ", NetOp::kLogAnd},
        {" || ", NetOp::kLogOr},
        {" + ", NetOp::kAdd},
        {" - ", NetOp::kSub},
        {" * ", NetOp::kMul},
        {" & ", NetOp::kBitAnd},
        {" | ", NetOp::kBitOr},
        {" ^ ", NetOp::kBitXor},
        {" < ", NetOp::kULt},
        {" > ", NetOp::kUGt},
    }};
    for (const auto& [tok, base_op] : kBinOps) {
      if (const size_t p = rhs.find(tok); p != std::string_view::npos) {
        const std::string a(Trim(rhs.substr(0, p)));
        const std::string b(Trim(rhs.substr(p + tok.size())));
        if (env.contains(a) && env.contains(b)) {
          const ValueId la = env.at(a);
          const ValueId rb = env.at(b);
          const bool operands_signed =
              nl_.values[la.Index()].is_signed && nl_.values[rb.Index()].is_signed;
          NetOp op = base_op;
          if (operands_signed) {
            if (op == NetOp::kULt) {
              op = NetOp::kSLt;
            } else if (op == NetOp::kULe) {
              op = NetOp::kSLe;
            } else if (op == NetOp::kUGt) {
              op = NetOp::kSGt;
            } else if (op == NetOp::kUGe) {
              op = NetOp::kSGe;
            } else if (op == NetOp::kLShr) {
              op = NetOp::kAShr;
            }
          }
          return nl_.AddOp(op, ty.width, ty.is_signed, {la, rb});
        }
      }
    }
    if (const auto it = env.find(std::string(rhs)); it != env.end()) {
      return it->second;
    }
    return nl_.AddConstU64(ty.width, 0u, ty.is_signed);
  }

  std::string_view src_;
  Netlist nl_;
};

// =============================================================================
// SystemC 3.0 & TLM-2.0 Structural Hierarchy Extractor
// =============================================================================

std::string StripCommentsAndPreprocessor(std::string_view src) {
  std::string out;
  out.reserve(src.size());
  size_t i = 0;
  bool at_line_start = true;
  while (i < src.size()) {
    const char c = src[i];
    if (at_line_start && (c == ' ' || c == '\t')) {
      out.push_back(c);
      ++i;
      continue;
    }
    if (at_line_start && c == '#') {
      // Skip preprocessor directive (including backslash line continuations).
      bool escaped = false;
      while (i < src.size()) {
        if (src[i] == '\\') {
          escaped = true;
          ++i;
        } else if (src[i] == '\n') {
          out.push_back('\n');
          ++i;
          if (!escaped) {
            break;
          }
          escaped = false;
        } else {
          if (src[i] != '\r') {
            escaped = false;
          }
          ++i;
        }
      }
      at_line_start = true;
      continue;
    }
    if (c == '/' && i + 1u < src.size() && src[i + 1u] == '/') {
      i += 2u;
      while (i < src.size() && src[i] != '\n') {
        ++i;
      }
      continue;
    }
    if (c == '/' && i + 1u < src.size() && src[i + 1u] == '*') {
      i += 2u;
      while (i + 1u < src.size() && (src[i] != '*' || src[i + 1u] != '/')) {
        if (src[i] == '\n') {
          out.push_back('\n');
        }
        ++i;
      }
      if (i + 1u < src.size()) {
        i += 2u;
      } else {
        i = src.size();
      }
      out.push_back(' ');
      continue;
    }
    if (c == '"' || c == '\'') {
      const char quote = c;
      out.push_back(c);
      ++i;
      while (i < src.size()) {
        const char sc = src[i++];
        out.push_back(sc);
        if (sc == '\\' && i < src.size()) {
          out.push_back(src[i++]);
        } else if (sc == quote) {
          break;
        }
      }
      at_line_start = false;
      continue;
    }
    out.push_back(c);
    at_line_start = (c == '\n');
    ++i;
  }
  return out;
}

void AppendUnique(std::vector<std::string>& vec, std::string val) {
  if (val.empty()) {
    return;
  }
  if (std::ranges::find(vec, val) == vec.end()) {
    vec.push_back(std::move(val));
  }
}

void ScanProcessRegistrations(std::string_view body, std::vector<std::string>& processes) {
  static constexpr std::array<std::string_view, 3> kMacros{
      "SC_METHOD",
      "SC_THREAD",
      "SC_CTHREAD",
  };
  for (const std::string_view macro : kMacros) {
    size_t pos = 0;
    while ((pos = body.find(macro, pos)) != std::string_view::npos) {
      const bool left_ok = (pos == 0u) || !IsIdentChar(body[pos - 1u]);
      const size_t after = pos + macro.size();
      const bool right_ok = (after >= body.size()) || !IsIdentChar(body[after]);
      pos = after;
      if (!left_ok || !right_ok) {
        continue;
      }
      size_t cur = after;
      while (cur < body.size() && std::isspace(static_cast<unsigned char>(body[cur])) != 0) {
        ++cur;
      }
      if (cur >= body.size() || body[cur] != '(') {
        continue;
      }
      const size_t rp = body.find(')', cur + 1u);
      if (rp == std::string_view::npos) {
        continue;
      }
      std::string_view arg = Trim(body.substr(cur + 1u, rp - cur - 1u));
      if (const size_t comma = arg.find(','); comma != std::string_view::npos) {
        arg = Trim(arg.substr(0, comma));
      }
      if (IsValidIdent(arg)) {
        AppendUnique(processes, std::string(arg));
      }
    }
  }
}

std::string_view StripAccessLabels(std::string_view s) noexcept {
  while (true) {
    s = Trim(s);
    if (s.starts_with("public:")) {
      s.remove_prefix(7);
    } else if (s.starts_with("private:")) {
      s.remove_prefix(8);
    } else if (s.starts_with("protected:")) {
      s.remove_prefix(10);
    } else {
      break;
    }
  }
  return Trim(s);
}

std::string ExtractDeclaratorIdent(std::string_view decl) {
  decl = Trim(decl);
  // Strip pointer/reference qualifiers (`*`, `&`).
  while (!decl.empty() && (decl.front() == '*' || decl.front() == '&')) {
    decl.remove_prefix(1);
    decl = Trim(decl);
  }
  // Cut at `=`, `{`, `(`, `[`.
  size_t cut = decl.size();
  for (size_t i = 0; i < decl.size(); ++i) {
    const char c = decl[i];
    if (c == '=' || c == '{' || c == '(' || c == '[') {
      cut = i;
      break;
    }
  }
  decl = Trim(decl.substr(0, cut));
  if (!IsValidIdent(decl)) {
    return {};
  }
  return std::string(decl);
}

bool HasTopLevelParen(std::string_view s) noexcept {
  int angle = 0;
  for (const char c : s) {
    if (c == '<') {
      ++angle;
    } else if (c == '>' && angle > 0) {
      --angle;
    } else if (c == '(' && angle == 0) {
      return true;
    }
  }
  return false;
}

bool IsNonModuleType(std::string_view raw_type) noexcept {
  const std::string_view base = Trim(raw_type);
  if (base.empty()) {
    return true;
  }
  if (base.starts_with("std::") || base.starts_with("sc_dt::") || base.starts_with("tlm::") ||
      base.starts_with("tlm_utils::")) {
    return true;
  }
  const std::string_view unqualified = StripScNamespace(base);
  static constexpr std::array<std::string_view, 54> kExcluded{{
      "void",
      "bool",
      "char",
      "signed",
      "unsigned",
      "short",
      "int",
      "long",
      "float",
      "double",
      "size_t",
      "ssize_t",
      "ptrdiff_t",
      "int8_t",
      "int16_t",
      "int32_t",
      "int64_t",
      "uint8_t",
      "uint16_t",
      "uint32_t",
      "uint64_t",
      "string",
      "string_view",
      "vector",
      "array",
      "map",
      "unordered_map",
      "set",
      "deque",
      "queue",
      "optional",
      "sc_uint",
      "sc_int",
      "sc_biguint",
      "sc_bigint",
      "sc_bv",
      "sc_lv",
      "sc_logic",
      "sc_bit",
      "sc_time",
      "sc_event",
      "sc_event_queue",
      "sc_mutex",
      "sc_semaphore",
      "sc_trace_file",
      "sc_module_name",
      "sc_port",
      "sc_export",
      "tlm_generic_payload",
      "tlm_phase",
      "tlm_sync_enum",
      "tlm_dmi",
      "tlm_quantumkeeper",
      "auto",
  }};
  return std::ranges::find(kExcluded, unqualified) != kExcluded.end();
}

void ParseMemberDeclaration(std::string_view raw_stmt, ScModuleSummary& mod) {
  std::string_view stmt = StripAccessLabels(raw_stmt);
  if (stmt.empty()) {
    return;
  }
  // Skip non-member keywords / function declarations / macros.
  static constexpr std::array<std::string_view, 12> kSkipPrefixes{{
      "typedef ",
      "using ",
      "friend ",
      "static_assert",
      "enum ",
      "struct ",
      "class ",
      "union ",
      "virtual ",
      "inline ",
      "return ",
      "SC_HAS_PROCESS",
  }};
  for (const std::string_view pref : kSkipPrefixes) {
    if (stmt.starts_with(pref)) {
      return;
    }
  }
  // Strip leading `static ` / `mutable ` / `const ` qualifiers.
  while (true) {
    if (stmt.starts_with("static ")) {
      stmt = Trim(stmt.substr(7));
    } else if (stmt.starts_with("mutable ")) {
      stmt = Trim(stmt.substr(8));
    } else if (stmt.starts_with("const ")) {
      stmt = Trim(stmt.substr(6));
    } else if (stmt.starts_with("constexpr ")) {
      return;
    } else {
      break;
    }
  }
  if (HasTopLevelParen(stmt)) {
    return;
  }

  // Split into type part and declarator list.
  // Walk type token (including namespace `::` and optional `<...>` template args).
  size_t pos = 0;
  while (pos < stmt.size() && (IsIdentChar(stmt[pos]) || stmt[pos] == ':')) {
    ++pos;
  }
  if (pos == 0u) {
    return;
  }
  const std::string_view type_head = stmt.substr(0, pos);
  std::string_view template_args;
  bool has_template = false;

  size_t after_type = pos;
  while (after_type < stmt.size() &&
         std::isspace(static_cast<unsigned char>(stmt[after_type])) != 0) {
    ++after_type;
  }
  if (after_type < stmt.size() && stmt[after_type] == '<') {
    const size_t gt = FindMatchingAngle(stmt, after_type);
    if (gt == std::string_view::npos) {
      return;
    }
    has_template = true;
    template_args = Trim(stmt.substr(after_type + 1u, gt - after_type - 1u));
    after_type = gt + 1u;
  }

  const std::string_view decls_str = Trim(stmt.substr(after_type));
  if (decls_str.empty()) {
    return;
  }
  const std::vector<std::string_view> decls = SplitTopLevelComma(decls_str);
  if (decls.empty()) {
    return;
  }

  // Unqualified leaf type name (after last `::`).
  std::string_view leaf_type = type_head;
  if (const size_t sep = leaf_type.rfind("::"); sep != std::string_view::npos) {
    leaf_type = leaf_type.substr(sep + 2u);
  }

  // 1. SystemC ports (`sc_in`, `sc_out`, `sc_inout`, `sc_in_clk`, `sc_out_clk`).
  if (leaf_type == "sc_in" || leaf_type == "sc_out" || leaf_type == "sc_inout" ||
      leaf_type == "sc_in_clk" || leaf_type == "sc_out_clk") {
    std::string dir = "in";
    if (leaf_type == "sc_out" || leaf_type == "sc_out_clk") {
      dir = "out";
    } else if (leaf_type == "sc_inout") {
      dir = "inout";
    }
    uint32_t width = 1u;
    if (has_template) {
      if (const auto parsed_ty = ParseScType(template_args); parsed_ty.has_value()) {
        width = parsed_ty->width;
      }
    }
    for (const std::string_view d : decls) {
      std::string name = ExtractDeclaratorIdent(d);
      if (!name.empty()) {
        mod.ports.push_back(ScPort{
            .name = std::move(name),
            .direction = dir,
            .width = width,
        });
      }
    }
    return;
  }

  // 2. TLM-2.0 sockets (`tlm::tlm_*_socket`, `tlm_utils::simple_*_socket`, `multi_passthrough_*`).
  const bool is_tlm_initiator =
      leaf_type == "tlm_initiator_socket" || leaf_type == "tlm_initiator_socket_b" ||
      leaf_type == "simple_initiator_socket" || leaf_type == "simple_initiator_socket_tagged" ||
      leaf_type == "multi_passthrough_initiator_socket";
  const bool is_tlm_target =
      leaf_type == "tlm_target_socket" || leaf_type == "tlm_target_socket_b" ||
      leaf_type == "simple_target_socket" || leaf_type == "simple_target_socket_tagged" ||
      leaf_type == "multi_passthrough_target_socket";
  if (is_tlm_initiator || is_tlm_target) {
    const std::string kind = is_tlm_initiator ? "initiator" : "target";
    std::string bus_width = "32";
    if (has_template && !template_args.empty()) {
      const std::vector<std::string_view> targs = SplitTopLevelComma(template_args);
      const bool takes_module_first =
          leaf_type.starts_with("simple_") || leaf_type.starts_with("multi_passthrough_");
      if (takes_module_first) {
        if (targs.size() >= 2u && !targs[1].empty()) {
          bus_width = std::string(targs[1]);
        } else if (targs.size() == 1u && ParseUint32(targs[0]).has_value()) {
          bus_width = std::string(targs[0]);
        }
      } else if (!targs.empty() && !targs[0].empty()) {
        bus_width = std::string(targs[0]);
      }
    }
    for (const std::string_view d : decls) {
      std::string name = ExtractDeclaratorIdent(d);
      if (!name.empty()) {
        mod.sockets.push_back(ScSocket{
            .name = std::move(name),
            .kind = kind,
            .bus_width = bus_width,
        });
      }
    }
    return;
  }

  // 3. SystemC signals / channels (`sc_signal`, `sc_buffer`, `sc_fifo`, `sc_clock`).
  if (leaf_type == "sc_signal" || leaf_type == "sc_buffer" || leaf_type == "sc_fifo" ||
      leaf_type == "sc_clock") {
    for (const std::string_view d : decls) {
      std::string name = ExtractDeclaratorIdent(d);
      if (!name.empty()) {
        mod.signals.push_back(std::move(name));
      }
    }
    return;
  }

  // 4. Child SystemC module member instantiation (direct, pointer, or smart pointer).
  std::string_view candidate_type = type_head;
  if ((type_head == "std::unique_ptr" || type_head == "std::shared_ptr" ||
       type_head == "unique_ptr" || type_head == "shared_ptr") &&
      has_template) {
    const std::vector<std::string_view> targs = SplitTopLevelComma(template_args);
    if (!targs.empty()) {
      candidate_type = Trim(targs[0]);
    }
  }
  // Ignore multi-word C++ primitive declarations like `unsigned int foo;`.
  if (IsNonModuleType(candidate_type)) {
    return;
  }
  for (const std::string_view d : decls) {
    std::string inst_name = ExtractDeclaratorIdent(d);
    if (!inst_name.empty()) {
      mod.sub_instances.push_back(ScSubInstance{
          .type_name = std::string(candidate_type),
          .inst_name = std::move(inst_name),
      });
    }
  }
}

}  // namespace

Result<std::string> EmitSystemC(const Netlist& nl, const EmitSystemCOptions& options) {
  SV_RETURN_IF_ERROR(nl.VerifyTopology());

  std::string out;
  out.reserve(2048u + nl.values.size() * 64u);
  out += "// Generated by svlang::ir_sc (IEEE 1666-2023 SystemC 3.0)\n";
  if (options.emit_metadata) {
    out += sv::Format("// @svlang.sc.module {}\n", SanitizeIdent(nl.top_name));
    out += sv::Format("// @svlang.sc.ports {} @svlang.sc.states {} @svlang.sc.values {}\n",
                      nl.ports.size(), nl.states.size(), nl.values.size());
  }
  out += "#pragma once\n";
  if (options.include_systemc_header) {
    out += "#include <systemc>\n";
    out += "using namespace sc_core;\n";
    out += "using namespace sc_dt;\n\n";
  }

  // Inline bit-exact helper templates (compilable under SystemC 3.0 / C++17+).
  out += "template <unsigned HI, unsigned LO, typename T>\n";
  out += "static inline sc_uint<HI - LO + 1> sv_sc_slice(const T& v) {\n";
  out += "  return v.range(HI, LO);\n";
  out += "}\n";
  out += "template <unsigned W, typename T>\n";
  out += "static inline sc_uint<W> sv_sc_zext(const T& v) { return static_cast<sc_uint<W>>(v); }\n";
  out += "template <unsigned W, typename T>\n";
  out += "static inline sc_int<W> sv_sc_sext(const T& v) { return static_cast<sc_int<W>>(v); }\n";
  out += "template <typename T> static inline T sv_sc_concat(const T& v) { return v; }\n";
  out += "template <typename A, typename... Rest>\n";
  out += "static inline auto sv_sc_concat(const A& a, const Rest&... rest) {\n";
  out += "  return (a, sv_sc_concat(rest...));\n";
  out += "}\n";
  out +=
      "template <typename T> static inline bool sv_sc_redor(const T& v) { return v.or_reduce(); "
      "}\n";
  out +=
      "template <typename T> static inline bool sv_sc_redand(const T& v) { return v.and_reduce(); "
      "}\n";
  out +=
      "template <typename T> static inline bool sv_sc_redxor(const T& v) { return v.xor_reduce(); "
      "}\n";
  out += "template <typename T> static inline bool sv_sc_isunknown(const T&) { return false; }\n\n";

  const std::string mod_name = SanitizeIdent(nl.top_name);
  out += "SC_MODULE(" + mod_name + ") {\n";

  // Ports.
  for (const TopPort& p : nl.ports) {
    std::string_view ch = "sc_out";
    if (p.dir == syntax::PortDir::kInput) {
      ch = "sc_in";
    } else if (p.dir == syntax::PortDir::kInout) {
      ch = "sc_inout";
    }
    out += sv::Format("  {}<{}> {};\n", ch, ScTypeFor(p.width, p.is_signed), p.name);
  }
  // States.
  std::vector<std::string> state_vars;
  state_vars.reserve(nl.states.size());
  for (size_t si = 0; si < nl.states.size(); ++si) {
    const State& st = nl.states[si];
    const std::string sv_name = sv::Format("s{}_{}", si, SanitizeIdent(st.name));
    state_vars.push_back(sv_name);
    out += sv::Format("  sc_signal<{}> {};\n", ScTypeFor(st.width, st.is_signed), sv_name);
  }
  out.push_back('\n');

  // Combinational evaluation method.
  out += "  void eval_comb() {\n";
  for (size_t vi = 0; vi < nl.values.size(); ++vi) {
    const ValueNode& n = nl.values[vi];
    const std::string ty = ScTypeFor(n.width, n.is_signed);
    switch (n.kind) {
      case ValueKind::kConst:
        out += sv::Format("    const {} v{} = {};\n", ty, vi, FormatConstHex(n.const_val));
        break;
      case ValueKind::kInput:
        out += sv::Format("    const {} v{} = {}.read();\n", ty, vi, n.name);
        break;
      case ValueKind::kState:
        out +=
            sv::Format("    const {} v{} = {}.read();\n", ty, vi, state_vars[n.state_id.Index()]);
        break;
      case ValueKind::kOp:
        out += sv::Format("    const {} v{} = {};\n", ty, vi, EmitOpExprSc(n));
        break;
      case ValueKind::kMemRead:
      case ValueKind::kAnySeq:
      case ValueKind::kAnyConst:
        out += sv::Format("    const {} v{} = 0x0ULL;\n", ty, vi);
        break;
    }
  }
  for (const TopPort& p : nl.ports) {
    if (p.dir == syntax::PortDir::kOutput) {
      out += sv::Format("    {}.write(v{});\n", p.name, p.value.raw);
    }
  }
  out += "  }\n\n";

  // Clocked sequential update method.
  if (!nl.states.empty()) {
    out += "  void eval_seq() {\n";
    for (size_t si = 0; si < nl.states.size(); ++si) {
      const State& st = nl.states[si];
      if (st.async_reset.has_value()) {
        out += sv::Format("    if ({}v{}) {}.write(v{}); else {}.write(v{});\n",
                          st.async_reset->active_high ? "" : "!", st.async_reset->signal.raw,
                          state_vars[si], st.async_reset->value.raw, state_vars[si], st.next.raw);
      } else {
        out += sv::Format("    {}.write(v{});\n", state_vars[si], st.next.raw);
      }
    }
    out += "  }\n\n";
  }

  // Constructor.
  out += "  SC_CTOR(" + mod_name + ") {\n";
  out += "    SC_METHOD(eval_comb);\n";
  for (const TopPort& p : nl.ports) {
    if (p.dir == syntax::PortDir::kInput || p.dir == syntax::PortDir::kInout) {
      out += sv::Format("    sensitive << {};\n", p.name);
    }
  }
  for (const std::string& sv_name : state_vars) {
    out += sv::Format("    sensitive << {};\n", sv_name);
  }
  if (!nl.states.empty()) {
    out += "    SC_METHOD(eval_seq);\n";
    if (const std::optional<ClockSpec>& clk = nl.states[0].clock; clk.has_value()) {
      const ValueId cval = clk->signal;
      if (cval.Index() < nl.values.size() && !nl.values[cval.Index()].name.empty()) {
        out += sv::Format("    sensitive << {}.{}();\n", nl.values[cval.Index()].name,
                          clk->edge == Edge::kNegedge ? "neg" : "pos");
      }
    }
  }
  out += "  }\n";
  out += "};\n";
  return out;
}

Result<Netlist> ParseSystemCModule(std::string_view sc_source) {
  ScParser parser(sc_source);
  return parser.Parse();
}

Result<std::string> EmitSystemVerilog(const Netlist& nl) {
  SV_RETURN_IF_ERROR(nl.VerifyTopology());

  std::string out;
  out.reserve(2048u + nl.values.size() * 48u);
  out += "// Generated by svlang::ir_sc over sv::ir_rtl\n";
  out += sv::Format("module {} (\n", SanitizeIdent(nl.top_name));
  for (size_t i = 0; i < nl.ports.size(); ++i) {
    const TopPort& p = nl.ports[i];
    std::string_view dir = "output";
    if (p.dir == syntax::PortDir::kInput) {
      dir = "input ";
    } else if (p.dir == syntax::PortDir::kInout) {
      dir = "inout ";
    }
    const std::string_view sgn = p.is_signed ? " signed" : "";
    const std::string rng = (p.width > 1u) ? sv::Format(" [{}:0]", p.width - 1u) : "";
    out += sv::Format("  {} logic{}{} {}{}\n", dir, sgn, rng, p.name,
                      (i + 1u < nl.ports.size()) ? "," : "");
  }
  out += ");\n";

  for (size_t vi = 0; vi < nl.values.size(); ++vi) {
    const ValueNode& n = nl.values[vi];
    const std::string_view sgn = n.is_signed ? " signed" : "";
    const std::string rng = (n.width > 1u) ? sv::Format(" [{}:0]", n.width - 1u) : "";
    out += sv::Format("  logic{}{} v{};\n", sgn, rng, vi);
  }
  for (size_t vi = 0; vi < nl.values.size(); ++vi) {
    const ValueNode& n = nl.values[vi];
    if (n.kind == ValueKind::kConst) {
      out += sv::Format("  assign v{} = {};\n", vi, n.const_val.FormatCompactSv());
    } else if (n.kind == ValueKind::kInput) {
      out += sv::Format("  assign v{} = {};\n", vi, n.name);
    } else if (n.kind == ValueKind::kOp) {
      auto arg = [&](size_t i) -> std::string {
        return i < n.args.size() ? sv::Format("v{}", n.args[i].raw) : std::string("1'b0");
      };
      std::string expr = "1'b0";
      switch (n.op) {
        case NetOp::kAdd:
          expr = sv::Format("{} + {}", arg(0), arg(1));
          break;
        case NetOp::kSub:
          expr = sv::Format("{} - {}", arg(0), arg(1));
          break;
        case NetOp::kMul:
          expr = sv::Format("{} * {}", arg(0), arg(1));
          break;
        case NetOp::kUDiv:
        case NetOp::kSDiv:
          expr = sv::Format("{} / {}", arg(0), arg(1));
          break;
        case NetOp::kUMod:
        case NetOp::kSMod:
          expr = sv::Format("{} % {}", arg(0), arg(1));
          break;
        case NetOp::kBitAnd:
          expr = sv::Format("{} & {}", arg(0), arg(1));
          break;
        case NetOp::kBitOr:
          expr = sv::Format("{} | {}", arg(0), arg(1));
          break;
        case NetOp::kBitXor:
          expr = sv::Format("{} ^ {}", arg(0), arg(1));
          break;
        case NetOp::kBitNot:
          expr = sv::Format("~{}", arg(0));
          break;
        case NetOp::kShl:
          expr = sv::Format("{} << {}", arg(0), arg(1));
          break;
        case NetOp::kLShr:
          expr = sv::Format("{} >> {}", arg(0), arg(1));
          break;
        case NetOp::kAShr:
          expr = sv::Format("{} >>> {}", arg(0), arg(1));
          break;
        case NetOp::kEq:
        case NetOp::kCaseEq:
          expr = sv::Format("{} == {}", arg(0), arg(1));
          break;
        case NetOp::kNeq:
        case NetOp::kCaseNeq:
          expr = sv::Format("{} != {}", arg(0), arg(1));
          break;
        case NetOp::kULt:
        case NetOp::kSLt:
          expr = sv::Format("{} < {}", arg(0), arg(1));
          break;
        case NetOp::kULe:
        case NetOp::kSLe:
          expr = sv::Format("{} <= {}", arg(0), arg(1));
          break;
        case NetOp::kUGt:
        case NetOp::kSGt:
          expr = sv::Format("{} > {}", arg(0), arg(1));
          break;
        case NetOp::kUGe:
        case NetOp::kSGe:
          expr = sv::Format("{} >= {}", arg(0), arg(1));
          break;
        case NetOp::kMux:
          expr = sv::Format("{} ? {} : {}", arg(0), arg(1), arg(2));
          break;
        case NetOp::kSlice:
          expr = sv::Format("{}[{}:{}]", arg(0), n.slice_hi, n.slice_lo);
          break;
        case NetOp::kConcat: {
          expr = "{";
          for (size_t i = 0; i < n.args.size(); ++i) {
            if (i > 0u) {
              expr += ", ";
            }
            expr += arg(i);
          }
          expr.push_back('}');
          break;
        }
        case NetOp::kZeroExt:
        case NetOp::kSignExt:
          expr = arg(0);
          break;
        case NetOp::kRedOr:
          expr = sv::Format("|{}", arg(0));
          break;
        case NetOp::kRedAnd:
          expr = sv::Format("&{}", arg(0));
          break;
        case NetOp::kRedXor:
          expr = sv::Format("^{}", arg(0));
          break;
        case NetOp::kLogNot:
          expr = sv::Format("!{}", arg(0));
          break;
        case NetOp::kLogAnd:
          expr = sv::Format("{} && {}", arg(0), arg(1));
          break;
        case NetOp::kLogOr:
          expr = sv::Format("{} || {}", arg(0), arg(1));
          break;
        case NetOp::kIsUnknown:
          expr = "1'b0";
          break;
      }
      out += sv::Format("  assign v{} = {};\n", vi, expr);
    }
  }
  for (const State& st : nl.states) {
    const std::string clk_str =
        st.clock.has_value()
            ? sv::Format("{} v{}", ir_rtl::EdgeName(st.clock->edge), st.clock->signal.raw)
            : std::string("posedge v0");
    if (st.async_reset.has_value()) {
      out += sv::Format("  always_ff @({} or {} v{}) if ({}v{}) v{} <= v{}; else v{} <= v{};\n",
                        clk_str, st.async_reset->active_high ? "posedge" : "negedge",
                        st.async_reset->signal.raw, st.async_reset->active_high ? "" : "!",
                        st.async_reset->signal.raw, st.value_id.raw, st.async_reset->value.raw,
                        st.value_id.raw, st.next.raw);
    } else {
      out += sv::Format("  always_ff @({}) v{} <= v{};\n", clk_str, st.value_id.raw, st.next.raw);
    }
  }
  for (const TopPort& p : nl.ports) {
    if (p.dir == syntax::PortDir::kOutput) {
      out += sv::Format("  assign {} = v{};\n", p.name, p.value.raw);
    }
  }
  out += "endmodule\n";
  return out;
}

Result<std::vector<ScModuleSummary>> ExtractSystemCHierarchy(std::string_view sc_source) {
  const std::string clean = StripCommentsAndPreprocessor(sc_source);
  const std::string_view s(clean);

  std::vector<ScModuleSummary> modules;
  std::unordered_map<std::string, size_t> mod_index_by_name;

  bool in_module = false;
  int brace_depth = 0;
  int module_body_depth = 0;
  ScModuleSummary current_mod;

  bool in_method_body = false;
  int method_body_start_depth = 0;
  size_t method_body_offset = 0;

  bool in_brace_init = false;
  int brace_init_depth = 0;

  std::string out_of_line_owner;
  bool in_out_of_line_body = false;
  int out_of_line_depth = 0;
  size_t out_of_line_offset = 0;

  std::string buf;
  size_t i = 0;
  while (i < s.size()) {
    const char c = s[i];

    // Skip over string and character literals without interpreting braces/semicolons inside them.
    if (c == '"' || c == '\'') {
      const char quote = c;
      if (!in_method_body && !in_out_of_line_body) {
        buf.push_back(c);
      }
      ++i;
      while (i < s.size()) {
        const char sc = s[i++];
        if (!in_method_body && !in_out_of_line_body) {
          buf.push_back(sc);
        }
        if (sc == '\\' && i < s.size()) {
          const char esc = s[i++];
          if (!in_method_body && !in_out_of_line_body) {
            buf.push_back(esc);
          }
        } else if (sc == quote) {
          break;
        }
      }
      continue;
    }

    if (in_method_body) {
      if (c == '{') {
        ++brace_depth;
      } else if (c == '}') {
        --brace_depth;
        if (brace_depth == method_body_start_depth) {
          ScanProcessRegistrations(s.substr(method_body_offset, i - method_body_offset),
                                   current_mod.processes);
          in_method_body = false;
          buf.clear();
        }
      }
      ++i;
      continue;
    }

    if (in_out_of_line_body) {
      if (c == '{') {
        ++brace_depth;
      } else if (c == '}') {
        --brace_depth;
        if (brace_depth == out_of_line_depth) {
          if (const auto it = mod_index_by_name.find(out_of_line_owner);
              it != mod_index_by_name.end()) {
            ScanProcessRegistrations(s.substr(out_of_line_offset, i - out_of_line_offset),
                                     modules[it->second].processes);
          }
          in_out_of_line_body = false;
          out_of_line_owner.clear();
          buf.clear();
        }
      }
      ++i;
      continue;
    }

    if (in_brace_init) {
      buf.push_back(c);
      if (c == '{') {
        ++brace_depth;
      } else if (c == '}') {
        --brace_depth;
        if (brace_depth == brace_init_depth) {
          in_brace_init = false;
        }
      }
      ++i;
      continue;
    }

    if (c == '{') {
      const std::string_view header = StripAccessLabels(buf);
      if (!in_module) {
        if (auto mod_name = ExtractModuleHeaderName(header); mod_name.has_value()) {
          in_module = true;
          ++brace_depth;
          module_body_depth = brace_depth;
          current_mod = ScModuleSummary{};
          current_mod.name = std::move(*mod_name);
          buf.clear();
          ++i;
          continue;
        }
        // Check for out-of-line method/ctor belonging to a previously parsed module:
        // e.g. `Top::Top(sc_module_name n) { SC_METHOD(...); }`
        if (const size_t sep = header.find("::"); sep != std::string_view::npos) {
          size_t owner_end = sep;
          size_t owner_start = owner_end;
          while (owner_start > 0u && IsIdentChar(header[owner_start - 1u])) {
            --owner_start;
          }
          const std::string owner(header.substr(owner_start, owner_end - owner_start));
          if (mod_index_by_name.contains(owner)) {
            out_of_line_owner = owner;
            out_of_line_depth = brace_depth;
            ++brace_depth;
            in_out_of_line_body = true;
            out_of_line_offset = i + 1u;
            buf.clear();
            ++i;
            continue;
          }
        }
        ++brace_depth;
        buf.clear();
        ++i;
        continue;
      }

      // Inside a module at `module_body_depth`: distinguish method/ctor body, nested type block,
      // and member brace-initializer (`sc_in<bool> clk{"clk"};`).
      if (brace_depth == module_body_depth) {
        const bool is_nested_type = header.starts_with("enum ") || header.starts_with("struct ") ||
                                    header.starts_with("class ") || header.starts_with("union ");
        if (HasTopLevelParen(header) || is_nested_type) {
          method_body_start_depth = brace_depth;
          ++brace_depth;
          in_method_body = true;
          method_body_offset = i + 1u;
          buf.clear();
        } else {
          brace_init_depth = brace_depth;
          ++brace_depth;
          in_brace_init = true;
          buf.push_back(c);
        }
      } else {
        ++brace_depth;
      }
      ++i;
      continue;
    }

    if (c == '}') {
      if (brace_depth > 0) {
        --brace_depth;
      }
      if (in_module && brace_depth < module_body_depth) {
        const size_t idx = modules.size();
        mod_index_by_name[current_mod.name] = idx;
        modules.push_back(std::move(current_mod));
        current_mod = ScModuleSummary{};
        in_module = false;
        buf.clear();
      } else {
        buf.clear();
      }
      ++i;
      continue;
    }

    if (c == ';') {
      if (in_module && brace_depth == module_body_depth) {
        ParseMemberDeclaration(buf, current_mod);
      }
      buf.clear();
      ++i;
      continue;
    }

    buf.push_back(c);
    ++i;
  }

  if (in_module) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        sv::Format("unterminated SystemC module '{}' (missing closing '}')", current_mod.name)));
  }

  return modules;
}

Status IngestSystemCToGraph(spine::DesignGraph& graph, std::string_view source_uri,
                            std::string_view sc_source, const CancellationToken& cancel) {
  SV_RETURN_IF_ERROR(cancel.Check("IngestSystemCToGraph"));
  SV_ASSIGN_OR_RETURN(const std::vector<ScModuleSummary> modules,
                      ExtractSystemCHierarchy(sc_source));
  SV_RETURN_IF_ERROR(cancel.Check("IngestSystemCToGraph"));

  if (modules.empty()) {
    return OkStatus();
  }

  EntityId root = graph.FindByPath("/").value_or(EntityId::Invalid());
  if (!root.IsValid()) {
    root = graph.AddEntity(EntityId::Invalid(), spine::EntityKind::kRoot, "");
  }

  const std::string uri_str(source_uri);
  const std::string layer_name = source_uri.empty()
                                     ? std::string("svlang.frontend.systemc")
                                     : sv::Format("svlang.frontend.systemc:{}", source_uri);
  const LayerId sc_layer =
      graph.Overlays().AddLayer(layer_name, spine::LayerPrecedence::kFunctionalDefault, uri_str);

  std::unordered_map<std::string, EntityId> mod_entities;
  std::vector<std::pair<EntityId, std::string>> pending_inst_edges;

  for (const ScModuleSummary& mod : modules) {
    SV_RETURN_IF_ERROR(cancel.Check("IngestSystemCToGraph"));

    const EntityId mod_id = graph.AddEntity(root, spine::EntityKind::kScModule, mod.name);
    mod_entities[mod.name] = mod_id;
    graph.Overlays().ApplyOpinion(sc_layer, mod_id, "sc.object", "kind", std::string("sc_module"));
    graph.Overlays().ApplyOpinion(sc_layer, mod_id, "sc.object", "source_uri", uri_str);

    for (const ScPort& port : mod.ports) {
      const EntityId port_id =
          graph.AddEntity(mod_id, spine::EntityKind::kPort, port.name, port.width);
      graph.Overlays().ApplyOpinion(sc_layer, port_id, "sc.object", "kind", std::string("sc_port"));
      graph.Overlays().ApplyOpinion(sc_layer, port_id, "sc.object", "direction", port.direction);
      graph.Overlays().ApplyOpinion(sc_layer, port_id, "sc.object", "source_uri", uri_str);
    }

    for (const ScSocket& sock : mod.sockets) {
      const uint32_t width = ParseUint32(sock.bus_width).value_or(32u);
      const EntityId sock_id =
          graph.AddEntity(mod_id, spine::EntityKind::kScSocket, sock.name, width);
      graph.Overlays().ApplyOpinion(sc_layer, sock_id, "sc.object", "kind",
                                    std::string("tlm_socket"));
      graph.Overlays().ApplyOpinion(sc_layer, sock_id, "sc.object", "socket_role", sock.kind);
      graph.Overlays().ApplyOpinion(sc_layer, sock_id, "sc.object", "bus_width", sock.bus_width);
      graph.Overlays().ApplyOpinion(sc_layer, sock_id, "sc.object", "source_uri", uri_str);
    }

    for (const std::string& sig : mod.signals) {
      const EntityId sig_id = graph.AddEntity(mod_id, spine::EntityKind::kVar, sig);
      graph.Overlays().ApplyOpinion(sc_layer, sig_id, "sc.object", "kind",
                                    std::string("sc_signal"));
      graph.Overlays().ApplyOpinion(sc_layer, sig_id, "sc.object", "source_uri", uri_str);
    }

    for (const std::string& proc : mod.processes) {
      const EntityId proc_id = graph.AddEntity(mod_id, spine::EntityKind::kProcess, proc);
      graph.Overlays().ApplyOpinion(sc_layer, proc_id, "sc.object", "kind",
                                    std::string("sc_process"));
      graph.Overlays().ApplyOpinion(sc_layer, proc_id, "sc.object", "source_uri", uri_str);
    }

    for (const ScSubInstance& inst : mod.sub_instances) {
      const EntityId inst_id =
          graph.AddEntity(mod_id, spine::EntityKind::kInstance, inst.inst_name);
      graph.Overlays().ApplyOpinion(sc_layer, inst_id, "sc.object", "kind",
                                    std::string("sc_instance"));
      graph.Overlays().ApplyOpinion(sc_layer, inst_id, "sc.object", "module_type", inst.type_name);
      graph.Overlays().ApplyOpinion(sc_layer, inst_id, "sc.object", "source_uri", uri_str);
      pending_inst_edges.emplace_back(inst_id, inst.type_name);
    }
  }

  for (const auto& [inst_id, target_type] : pending_inst_edges) {
    if (const auto it = mod_entities.find(target_type); it != mod_entities.end()) {
      graph.AddEdge(inst_id, it->second, "instantiates");
    }
  }

  return OkStatus();
}

Status RegisterSystemCPlugin(plugin::PluginRegistry& registry) {
  plugin::PluginDescriptor desc;
  desc.manifest = plugin::PluginManifest{
      .id = "svlang.frontend.systemc",
      .name = "IEEE 1666-2023 SystemC 3.0 & TLM-2.0 Frontend",
      .version = "0.8.0",
      .abi_version = plugin::kPluginAbiVersion,
      .capabilities =
          plugin::PluginCapability::kFrontend | plugin::PluginCapability::kOverlaySchema,
      .extensions = {".sc.h", ".sc.hpp", ".sysc.h"},
      .overlay_schemas = {"sc.object"},
      .mcp_tools = {},
      .library_path = "",
  };
  desc.is_builtin = true;
  desc.on_frontend = [](spine::DesignGraph& graph, std::string_view source_uri,
                        std::string_view content, const CancellationToken& cancel) -> Status {
    return IngestSystemCToGraph(graph, source_uri, content, cancel);
  };
  return registry.RegisterPlugin(std::move(desc));
}

}  // namespace sv::ir_sc
