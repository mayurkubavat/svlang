/// @file
/// @brief Microkernel `PluginRegistry`, manifest JSON loader, and built-in plugin registrations.
///
/// Invariant: plugin listings and pass execution order are strictly deterministic (sorted by plugin
/// ID).

#include "sv/plugin/registry.hpp"

#include <cctype>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/format.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/source.hpp"

namespace sv::plugin {

namespace {

std::string NormalizeExtension(std::string_view ext) {
  std::string out;
  out.reserve(ext.size() + 1);
  if (!ext.empty() && ext.front() != '.') {
    out.push_back('.');
  }
  for (const char ch : ext) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return out;
}

uint32_t ParseCapabilityName(std::string_view name) noexcept {
  if (name == "frontend" || name == "kFrontend") {
    return static_cast<uint32_t>(PluginCapability::kFrontend);
  }
  if (name == "overlay_schema" || name == "overlay" || name == "kOverlaySchema") {
    return static_cast<uint32_t>(PluginCapability::kOverlaySchema);
  }
  if (name == "pass" || name == "kPass") {
    return static_cast<uint32_t>(PluginCapability::kPass);
  }
  if (name == "backend" || name == "kBackend") {
    return static_cast<uint32_t>(PluginCapability::kBackend);
  }
  if (name == "sidecar" || name == "kSidecar") {
    return static_cast<uint32_t>(PluginCapability::kSidecar);
  }
  if (name == "projection" || name == "kProjection") {
    return static_cast<uint32_t>(PluginCapability::kProjection);
  }
  return 0u;
}

// Minimal, strict, zero-dependency RFC 8259 JSON parser for `PluginManifest`.
class ManifestJsonParser {
 public:
  explicit ManifestJsonParser(std::string_view input) : s_(input) {}

  Result<PluginManifest> Parse() {
    SkipWs();
    if (!Consume('{')) {
      return Fail("manifest JSON must start with '{'");
    }
    PluginManifest manifest;
    bool has_id = false;

    SkipWs();
    if (!Consume('}')) {
      while (true) {
        SkipWs();
        SV_ASSIGN_OR_RETURN(std::string key, ParseString());
        SkipWs();
        if (!Consume(':')) {
          return Fail("expected ':' after object key in manifest JSON");
        }
        SkipWs();

        if (key == "id") {
          SV_ASSIGN_OR_RETURN(manifest.id, ParseString());
          has_id = true;
        } else if (key == "name") {
          SV_ASSIGN_OR_RETURN(manifest.name, ParseString());
        } else if (key == "version") {
          SV_ASSIGN_OR_RETURN(manifest.version, ParseString());
        } else if (key == "abi_version") {
          SV_ASSIGN_OR_RETURN(const uint64_t val, ParseUint());
          if (val > std::numeric_limits<uint32_t>::max()) {
            return Fail("abi_version exceeds uint32_t range");
          }
          manifest.abi_version = static_cast<uint32_t>(val);
        } else if (key == "capabilities") {
          if (Peek() == '[') {
            SV_ASSIGN_OR_RETURN(const std::vector<std::string> caps, ParseStringArray());
            uint32_t mask = 0u;
            for (const std::string& cap_name : caps) {
              const uint32_t bit = ParseCapabilityName(cap_name);
              if (bit == 0u) {
                return Fail(sv::Format("unknown plugin capability '{}'", cap_name));
              }
              mask |= bit;
            }
            manifest.capabilities = mask;
          } else {
            SV_ASSIGN_OR_RETURN(const uint64_t val, ParseUint());
            if (val > std::numeric_limits<uint32_t>::max()) {
              return Fail("capabilities bitmask exceeds uint32_t range");
            }
            manifest.capabilities = static_cast<uint32_t>(val);
          }
        } else if (key == "extensions") {
          SV_ASSIGN_OR_RETURN(manifest.extensions, ParseStringArray());
        } else if (key == "overlay_schemas") {
          SV_ASSIGN_OR_RETURN(manifest.overlay_schemas, ParseStringArray());
        } else if (key == "mcp_tools") {
          SV_ASSIGN_OR_RETURN(manifest.mcp_tools, ParseStringArray());
        } else if (key == "library_path") {
          SV_ASSIGN_OR_RETURN(manifest.library_path, ParseString());
        } else {
          SV_RETURN_IF_ERROR(SkipValue(0));
        }

        SkipWs();
        if (Consume('}')) {
          break;
        }
        if (!Consume(',')) {
          return Fail("expected ',' or '}' in manifest JSON object");
        }
      }
    }

    SkipWs();
    if (pos_ != s_.size()) {
      return Fail("unexpected trailing characters after manifest JSON object");
    }
    if (!has_id || manifest.id.empty()) {
      return Fail("plugin manifest missing required non-empty 'id' field");
    }
    return manifest;
  }

 private:
  static constexpr uint32_t kMaxDepth = 64u;

  std::unexpected<Error> Fail(std::string_view msg) const {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption, sv::Format("manifest JSON error at offset {}: {}", pos_, msg)));
  }

  void SkipWs() noexcept {
    while (pos_ < s_.size()) {
      const char ch = s_[pos_];
      if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
        ++pos_;
      } else {
        break;
      }
    }
  }

  [[nodiscard]] char Peek() const noexcept { return (pos_ < s_.size()) ? s_[pos_] : '\0'; }

  bool Consume(char expected) noexcept {
    if (pos_ < s_.size() && s_[pos_] == expected) {
      ++pos_;
      return true;
    }
    return false;
  }

  Result<std::string> ParseString() {
    if (!Consume('"')) {
      return Fail("expected string literal");
    }
    std::string out;
    while (pos_ < s_.size()) {
      const char ch = s_[pos_++];
      if (ch == '"') {
        return out;
      }
      if (static_cast<unsigned char>(ch) < 0x20u) {
        return Fail("unescaped control character in JSON string");
      }
      if (ch == '\\') {
        if (pos_ >= s_.size()) {
          return Fail("unterminated escape sequence in JSON string");
        }
        const char esc = s_[pos_++];
        switch (esc) {
          case '"':
            out.push_back('"');
            break;
          case '\\':
            out.push_back('\\');
            break;
          case '/':
            out.push_back('/');
            break;
          case 'b':
            out.push_back('\b');
            break;
          case 'f':
            out.push_back('\f');
            break;
          case 'n':
            out.push_back('\n');
            break;
          case 'r':
            out.push_back('\r');
            break;
          case 't':
            out.push_back('\t');
            break;
          case 'u': {
            if (pos_ + 4 > s_.size()) {
              return Fail("incomplete \\uXXXX escape in JSON string");
            }
            uint32_t cp = 0;
            for (int i = 0; i < 4; ++i) {
              const char h = s_[pos_++];
              cp <<= 4u;
              if (h >= '0' && h <= '9') {
                cp |= static_cast<uint32_t>(h - '0');
              } else if (h >= 'a' && h <= 'f') {
                cp |= static_cast<uint32_t>(10 + (h - 'a'));
              } else if (h >= 'A' && h <= 'F') {
                cp |= static_cast<uint32_t>(10 + (h - 'A'));
              } else {
                return Fail("invalid hex digit in \\uXXXX escape");
              }
            }
            if (cp <= 0x7Fu) {
              out.push_back(static_cast<char>(cp));
            } else if (cp <= 0x7FFu) {
              out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
              out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            } else {
              out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
              out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
              out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
            break;
          }
          default:
            return Fail("invalid escape character in JSON string");
        }
      } else {
        out.push_back(ch);
      }
    }
    return Fail("unterminated JSON string");
  }

  Result<uint64_t> ParseUint() {
    if (pos_ >= s_.size() || std::isdigit(static_cast<unsigned char>(s_[pos_])) == 0) {
      return Fail("expected unsigned integer");
    }
    if (s_[pos_] == '0' && pos_ + 1 < s_.size() &&
        std::isdigit(static_cast<unsigned char>(s_[pos_ + 1])) != 0) {
      return Fail("leading zero not permitted in JSON integer");
    }
    uint64_t val = 0;
    while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_])) != 0) {
      const auto digit = static_cast<uint64_t>(s_[pos_] - '0');
      if (val > (std::numeric_limits<uint64_t>::max() - digit) / 10u) {
        return Fail("integer overflow in JSON manifest");
      }
      val = (val * 10u) + digit;
      ++pos_;
    }
    return val;
  }

  Result<std::vector<std::string>> ParseStringArray() {
    if (!Consume('[')) {
      return Fail("expected '[' for string array");
    }
    std::vector<std::string> out;
    SkipWs();
    if (Consume(']')) {
      return out;
    }
    while (true) {
      SkipWs();
      SV_ASSIGN_OR_RETURN(std::string item, ParseString());
      out.push_back(std::move(item));
      SkipWs();
      if (Consume(']')) {
        return out;
      }
      if (!Consume(',')) {
        return Fail("expected ',' or ']' in string array");
      }
    }
  }

  Status SkipValue(uint32_t depth) {
    if (depth > kMaxDepth) {
      return Fail("JSON nesting depth exceeded limit");
    }
    SkipWs();
    if (pos_ >= s_.size()) {
      return Fail("unexpected end of JSON input");
    }
    const char ch = s_[pos_];
    if (ch == '"') {
      SV_ASSIGN_OR_RETURN(const std::string ignored, ParseString());
      (void)ignored;
      return OkStatus();
    }
    if (ch == '{') {
      ++pos_;
      SkipWs();
      if (Consume('}')) {
        return OkStatus();
      }
      while (true) {
        SkipWs();
        SV_ASSIGN_OR_RETURN(const std::string ignored_key, ParseString());
        (void)ignored_key;
        SkipWs();
        if (!Consume(':')) {
          return Fail("expected ':' in nested JSON object");
        }
        SV_RETURN_IF_ERROR(SkipValue(depth + 1u));
        SkipWs();
        if (Consume('}')) {
          return OkStatus();
        }
        if (!Consume(',')) {
          return Fail("expected ',' or '}' in nested JSON object");
        }
      }
    }
    if (ch == '[') {
      ++pos_;
      SkipWs();
      if (Consume(']')) {
        return OkStatus();
      }
      while (true) {
        SV_RETURN_IF_ERROR(SkipValue(depth + 1u));
        SkipWs();
        if (Consume(']')) {
          return OkStatus();
        }
        if (!Consume(',')) {
          return Fail("expected ',' or ']' in nested JSON array");
        }
      }
    }
    if (s_.substr(pos_).starts_with("true")) {
      pos_ += 4;
      return OkStatus();
    }
    if (s_.substr(pos_).starts_with("false")) {
      pos_ += 5;
      return OkStatus();
    }
    if (s_.substr(pos_).starts_with("null")) {
      pos_ += 4;
      return OkStatus();
    }
    if (ch == '-' || std::isdigit(static_cast<unsigned char>(ch)) != 0) {
      if (ch == '-') {
        ++pos_;
      }
      if (pos_ >= s_.size() || std::isdigit(static_cast<unsigned char>(s_[pos_])) == 0) {
        return Fail("malformed JSON number");
      }
      while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_])) != 0) {
        ++pos_;
      }
      if (pos_ < s_.size() && s_[pos_] == '.') {
        ++pos_;
        if (pos_ >= s_.size() || std::isdigit(static_cast<unsigned char>(s_[pos_])) == 0) {
          return Fail("malformed JSON fractional number");
        }
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_])) != 0) {
          ++pos_;
        }
      }
      if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
        ++pos_;
        if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) {
          ++pos_;
        }
        if (pos_ >= s_.size() || std::isdigit(static_cast<unsigned char>(s_[pos_])) == 0) {
          return Fail("malformed JSON exponent");
        }
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_])) != 0) {
          ++pos_;
        }
      }
      return OkStatus();
    }
    return Fail("unexpected JSON token");
  }

  std::string_view s_;
  size_t pos_ = 0;
};

}  // namespace

std::string_view PluginCapabilityName(PluginCapability cap) noexcept {
  switch (cap) {
    case PluginCapability::kNone:
      return "none";
    case PluginCapability::kFrontend:
      return "frontend";
    case PluginCapability::kOverlaySchema:
      return "overlay_schema";
    case PluginCapability::kPass:
      return "pass";
    case PluginCapability::kBackend:
      return "backend";
    case PluginCapability::kSidecar:
      return "sidecar";
    case PluginCapability::kProjection:
      return "projection";
  }
  return "none";
}

Result<PluginManifest> ParsePluginManifestJson(std::string_view json) {
  ManifestJsonParser parser(json);
  return parser.Parse();
}

Status PluginRegistry::RegisterPlugin(PluginDescriptor descriptor) {
  if (descriptor.manifest.id.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "cannot register plugin with empty id"));
  }
  if (descriptor.manifest.abi_version != kPluginAbiVersion) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        sv::Format("plugin '{}' ABI version {} does not match host ABI version {}",
                   descriptor.manifest.id, descriptor.manifest.abi_version, kPluginAbiVersion)));
  }
  if (plugins_.contains(descriptor.manifest.id)) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption, sv::Format("duplicate plugin id '{}'", descriptor.manifest.id)));
  }
  std::string key = descriptor.manifest.id;
  plugins_.emplace(std::move(key), std::move(descriptor));
  return OkStatus();
}

Status PluginRegistry::RegisterCoreBuiltins() {
  // 1. Built-in IEEE 1800-2023 SystemVerilog frontend.
  PluginDescriptor sv_fe;
  sv_fe.manifest = PluginManifest{
      .id = "svlang.frontend.sv",
      .name = "SystemVerilog 1800-2023 Frontend",
      .version = "0.6.2",
      .abi_version = kPluginAbiVersion,
      .capabilities = static_cast<uint32_t>(PluginCapability::kFrontend),
      .extensions = {".sv", ".svh", ".v", ".vh"},
      .overlay_schemas = {},
      .mcp_tools = {},
      .library_path = "",
  };
  sv_fe.is_builtin = true;
  sv_fe.on_frontend = [](spine::DesignGraph& graph, std::string_view source_uri,
                         std::string_view content, const CancellationToken& cancel) -> Status {
    SV_RETURN_IF_ERROR(cancel.Check("svlang.frontend.sv"));
    syntax::SourceManager sm;
    const std::string vpath = source_uri.empty() ? "inline.sv" : std::string(source_uri);
    SV_ASSIGN_OR_RETURN(syntax::CompilationUnit unit,
                        syntax::ParseSourceString(sm, vpath, std::string(content)));
    SV_RETURN_IF_ERROR(cancel.Check("svlang.frontend.sv"));
    SV_ASSIGN_OR_RETURN(sema::ElaboratedDesign elab, sema::Elaborate(unit));
    SV_RETURN_IF_ERROR(cancel.Check("svlang.frontend.sv"));
    auto nl = ir_rtl::LowerToNetlist(elab);
    const ir_rtl::Netlist* nl_ptr = nl.has_value() ? &*nl : nullptr;
    return graph.MergeDesign(&elab, nl_ptr, cancel);
  };
  SV_RETURN_IF_ERROR(RegisterPlugin(std::move(sv_fe)));

  // 2. Built-in IEEE 1801-2024 UPF power intent overlay frontend.
  PluginDescriptor upf_fe;
  upf_fe.manifest = PluginManifest{
      .id = "svlang.overlay.upf",
      .name = "IEEE 1801-2024 UPF Overlay Frontend",
      .version = "0.6.2",
      .abi_version = kPluginAbiVersion,
      .capabilities = PluginCapability::kFrontend | PluginCapability::kOverlaySchema,
      .extensions = {".upf"},
      .overlay_schemas = {"upf.power_domain", "upf.power_switch", "upf.isolation", "upf.retention"},
      .mcp_tools = {},
      .library_path = "",
  };
  upf_fe.is_builtin = true;
  upf_fe.on_frontend = [](spine::DesignGraph& graph, std::string_view source_uri,
                          std::string_view content, const CancellationToken& cancel) -> Status {
    SV_RETURN_IF_ERROR(cancel.Check("svlang.overlay.upf"));
    SV_ASSIGN_OR_RETURN(ir_power::PowerIntent intent, ir_power::ParseUpf(content));
    return graph.ApplyPowerIntent(intent, std::string(source_uri), cancel);
  };
  SV_RETURN_IF_ERROR(RegisterPlugin(std::move(upf_fe)));

  // 3. Built-in power-domain crossing analysis pass.
  PluginDescriptor pwr_pass;
  pwr_pass.manifest = PluginManifest{
      .id = "svlang.pass.power_crossings",
      .name = "Power Domain Crossing Analyzer",
      .version = "0.6.2",
      .abi_version = kPluginAbiVersion,
      .capabilities = PluginCapability::kPass | PluginCapability::kOverlaySchema,
      .extensions = {},
      .overlay_schemas = {"analysis.power_crossing"},
      .mcp_tools = {},
      .library_path = "",
  };
  pwr_pass.is_builtin = true;
  pwr_pass.on_pass = [](spine::DesignGraph& graph, const CancellationToken& cancel) -> Status {
    SV_RETURN_IF_ERROR(cancel.Check("svlang.pass.power_crossings"));
    const std::vector<spine::PowerCrossing> crossings = graph.FindPowerCrossings();
    if (crossings.empty()) {
      return OkStatus();
    }
    const LayerId pass_layer = graph.Overlays().AddLayer("pass:svlang.pass.power_crossings",
                                                         spine::LayerPrecedence::kModeOverlay,
                                                         "builtin://svlang.pass.power_crossings");
    for (const spine::PowerCrossing& cx : crossings) {
      SV_RETURN_IF_ERROR(cancel.Check("svlang.pass.power_crossings"));
      const std::string schema = sv::Format("analysis.power_crossing:{}", cx.dst_domain);
      graph.Overlays().ApplyOpinion(pass_layer, cx.src, schema, "src_domain", cx.src_domain);
      graph.Overlays().ApplyOpinion(pass_layer, cx.src, schema, "dst_domain", cx.dst_domain);
      graph.Overlays().ApplyOpinion(pass_layer, cx.src, schema, "has_isolation", cx.has_isolation);
      graph.Overlays().ApplyOpinion(pass_layer, cx.src, schema, "isolation_rule",
                                    cx.isolation_rule);
    }
    return OkStatus();
  };
  SV_RETURN_IF_ERROR(RegisterPlugin(std::move(pwr_pass)));

  return OkStatus();
}

const PluginDescriptor* PluginRegistry::FindById(std::string_view id) const noexcept {
  const auto it = plugins_.find(id);
  if (it == plugins_.end()) {
    return nullptr;
  }
  return &it->second;
}

std::vector<const PluginDescriptor*> PluginRegistry::FindByCapability(
    PluginCapability capability) const {
  std::vector<const PluginDescriptor*> out;
  for (const auto& [_, desc] : plugins_) {
    if (HasCapability(desc.manifest.capabilities, capability)) {
      out.push_back(&desc);
    }
  }
  return out;
}

const PluginDescriptor* PluginRegistry::FindFrontendForExtension(
    std::string_view ext) const noexcept {
  if (ext.empty()) {
    return nullptr;
  }
  const std::string needle = NormalizeExtension(ext);
  for (const auto& [_, desc] : plugins_) {
    if (!HasCapability(desc.manifest.capabilities, PluginCapability::kFrontend)) {
      continue;
    }
    for (const std::string& supported : desc.manifest.extensions) {
      if (NormalizeExtension(supported) == needle) {
        return &desc;
      }
    }
  }
  return nullptr;
}

std::vector<const PluginDescriptor*> PluginRegistry::ListPlugins() const {
  std::vector<const PluginDescriptor*> out;
  out.reserve(plugins_.size());
  for (const auto& [_, desc] : plugins_) {
    out.push_back(&desc);
  }
  return out;
}

Status PluginRegistry::RunFrontend(std::string_view ext_or_id, spine::DesignGraph& graph,
                                   std::string_view source_uri, std::string_view content,
                                   const CancellationToken& cancel) const {
  SV_RETURN_IF_ERROR(cancel.Check("PluginRegistry::RunFrontend"));
  const PluginDescriptor* plugin = FindById(ext_or_id);
  if (plugin == nullptr) {
    plugin = FindFrontendForExtension(ext_or_id);
  }
  if (plugin == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    sv::Format("no frontend plugin registered for '{}'", ext_or_id)));
  }
  if (!HasCapability(plugin->manifest.capabilities, PluginCapability::kFrontend) ||
      !plugin->on_frontend) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    sv::Format("plugin '{}' does not provide an executable frontend callback",
                               plugin->manifest.id)));
  }
  return plugin->on_frontend(graph, source_uri, content, cancel);
}

Status PluginRegistry::RunPasses(spine::DesignGraph& graph, const CancellationToken& cancel) const {
  SV_RETURN_IF_ERROR(cancel.Check("PluginRegistry::RunPasses"));
  for (const auto& [_, desc] : plugins_) {
    if (!HasCapability(desc.manifest.capabilities, PluginCapability::kPass)) {
      continue;
    }
    SV_RETURN_IF_ERROR(cancel.Check("PluginRegistry::RunPasses"));
    if (desc.on_pass) {
      SV_RETURN_IF_ERROR(desc.on_pass(graph, cancel));
    }
  }
  return OkStatus();
}

Status PluginRegistry::LoadDynamicManifest(const PluginManifest& manifest,
                                           const DynamicLoaderFn& host_loader) {
  if (manifest.id.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "dynamic plugin manifest missing id"));
  }
  if (manifest.abi_version != kPluginAbiVersion) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        sv::Format("dynamic plugin '{}' ABI version {} does not match host ABI version {}",
                   manifest.id, manifest.abi_version, kPluginAbiVersion)));
  }
  if (plugins_.contains(manifest.id)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    sv::Format("dynamic plugin '{}' is already registered", manifest.id)));
  }
  if (!host_loader) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        sv::Format("no host dynamic loader callback supplied for plugin '{}'", manifest.id)));
  }

  SV_ASSIGN_OR_RETURN(PluginDescriptor desc, host_loader(manifest));
  if (desc.manifest.id.empty()) {
    desc.manifest = manifest;
  } else if (desc.manifest.id != manifest.id) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    sv::Format("host loader returned mismatched plugin id '{}' (expected '{}')",
                               desc.manifest.id, manifest.id)));
  }
  desc.is_builtin = false;
  return RegisterPlugin(std::move(desc));
}

}  // namespace sv::plugin
