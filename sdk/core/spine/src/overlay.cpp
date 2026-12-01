#include "sv/spine/overlay.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "sv/base/format.hpp"

namespace sv::spine {

namespace {

std::string EscapeJsonString(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  out.push_back('"');
  for (const char ch : s) {
    const auto u = static_cast<unsigned char>(ch);
    switch (ch) {
      case '"':
        out.append("\\\"");
        break;
      case '\\':
        out.append("\\\\");
        break;
      case '\b':
        out.append("\\b");
        break;
      case '\f':
        out.append("\\f");
        break;
      case '\n':
        out.append("\\n");
        break;
      case '\r':
        out.append("\\r");
        break;
      case '\t':
        out.append("\\t");
        break;
      default:
        if (u < 0x20u) {
          out.append("\\u00");
          out.append(sv::FormatHex2(u));
        } else {
          out.push_back(ch);
        }
        break;
    }
  }
  out.push_back('"');
  return out;
}

bool IsStrongerOpinion(const OverlayOpinion& a, const OverlayOpinion& b) noexcept {
  const auto pa = static_cast<uint8_t>(a.precedence);
  const auto pb = static_cast<uint8_t>(b.precedence);
  if (pa != pb) {
    return pa > pb;
  }
  return a.layer_id.raw > b.layer_id.raw;
}

std::string FormatOpinionJson(const OverlayOpinion& op) {
  std::string out;
  out.reserve(128);
  out.append("{\"layer_id\":");
  out.append(std::to_string(op.layer_id.raw));
  out.append(",\"layer_name\":");
  out.append(EscapeJsonString(op.layer_name));
  out.append(",\"precedence\":");
  out.append(EscapeJsonString(LayerPrecedenceName(op.precedence)));
  out.append(",\"value\":");
  out.append(OverlayValueToJson(op.value));
  out.append(R"(,"source_loc":{"file":)");
  out.append(std::to_string(op.source_loc.file));
  out.append(",\"line\":");
  out.append(std::to_string(op.source_loc.line));
  out.append(",\"column\":");
  out.append(std::to_string(op.source_loc.column));
  out.append("},\"note\":");
  out.append(EscapeJsonString(op.note));
  out.push_back('}');
  return out;
}

}  // namespace

std::string OverlayValueToJson(const OverlayValue& value) {
  return std::visit(
      [](const auto& v) -> std::string {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, bool>) {
          return v ? "true" : "false";
        } else if constexpr (std::is_same_v<T, int64_t> || std::is_same_v<T, uint64_t>) {
          std::array<char, 32> buf{};
          const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), v);
          if (res.ec == std::errc{}) {
            return {buf.data(), static_cast<size_t>(res.ptr - buf.data())};
          }
          return "0";
        } else if constexpr (std::is_same_v<T, double>) {
          if (!std::isfinite(v)) {
            return "null";
          }
          std::array<char, 64> buf{};
          const int written = std::snprintf(buf.data(), buf.size(), "%.17g", v);
          if (written > 0 && static_cast<size_t>(written) < buf.size()) {
            return {buf.data(), static_cast<size_t>(written)};
          }
          return "0";
        } else if constexpr (std::is_same_v<T, std::string>) {
          return EscapeJsonString(v);
        } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
          std::string out;
          out.push_back('[');
          for (size_t i = 0; i < v.size(); ++i) {
            if (i > 0) {
              out.push_back(',');
            }
            out.append(EscapeJsonString(v[i]));
          }
          out.push_back(']');
          return out;
        }
      },
      value);
}

LayerId OverlayRegistry::AddLayer(std::string name, LayerPrecedence precedence,
                                  std::string source_uri) {
  const auto id = LayerId(static_cast<uint32_t>(layers_.size()));
  layers_.push_back(OverlayLayer{
      .id = id,
      .name = std::move(name),
      .precedence = precedence,
      .source_uri = std::move(source_uri),
  });
  return id;
}

const OverlayLayer* OverlayRegistry::GetLayer(LayerId layer_id) const noexcept {
  if (!layer_id.IsValid() || layer_id.Index() >= layers_.size()) {
    return nullptr;
  }
  return &layers_[layer_id.Index()];
}

void OverlayRegistry::ApplyOpinion(LayerId layer_id, EntityId entity, std::string_view schema,
                                   std::string_view property, OverlayValue value, SourceLoc loc,
                                   std::string note) {
  const OverlayLayer* layer = GetLayer(layer_id);
  if (layer == nullptr || !entity.IsValid() || schema.empty() || property.empty()) {
    return;
  }

  SchemaMap& entity_schemas = opinions_[entity];
  auto schema_it = entity_schemas.find(schema);
  if (schema_it == entity_schemas.end()) {
    schema_it = entity_schemas.emplace(std::string(schema), PropertyMap{}).first;
  }
  auto prop_it = schema_it->second.find(property);
  if (prop_it == schema_it->second.end()) {
    prop_it = schema_it->second.emplace(std::string(property), std::vector<OverlayOpinion>{}).first;
  }

  OverlayOpinion opinion{
      .layer_id = layer_id,
      .layer_name = layer->name,
      .precedence = layer->precedence,
      .value = std::move(value),
      .source_loc = loc,
      .note = std::move(note),
  };

  // Update in-place if the same layer already authored an opinion for this slot.
  for (OverlayOpinion& existing : prop_it->second) {
    if (existing.layer_id == layer_id) {
      existing = std::move(opinion);
      return;
    }
  }
  prop_it->second.push_back(std::move(opinion));
}

bool OverlayRegistry::HasSchema(EntityId entity, std::string_view schema) const {
  const auto ent_it = opinions_.find(entity);
  if (ent_it == opinions_.end()) {
    return false;
  }
  return ent_it->second.find(schema) != ent_it->second.end();
}

std::optional<OverlayValue> OverlayRegistry::GetValue(EntityId entity, std::string_view schema,
                                                      std::string_view property) const {
  const auto ent_it = opinions_.find(entity);
  if (ent_it == opinions_.end()) {
    return std::nullopt;
  }
  const auto schema_it = ent_it->second.find(schema);
  if (schema_it == ent_it->second.end()) {
    return std::nullopt;
  }
  const auto prop_it = schema_it->second.find(property);
  if (prop_it == schema_it->second.end() || prop_it->second.empty()) {
    return std::nullopt;
  }
  const OverlayOpinion* best = &prop_it->second.front();
  for (size_t i = 1; i < prop_it->second.size(); ++i) {
    if (IsStrongerOpinion(prop_it->second[i], *best)) {
      best = &prop_it->second[i];
    }
  }
  return best->value;
}

ValueExplanation OverlayRegistry::ExplainValueSource(EntityId entity, std::string_view schema,
                                                     std::string_view property) const {
  ValueExplanation explanation{
      .entity = entity,
      .schema = std::string(schema),
      .property = std::string(property),
      .winner = std::nullopt,
      .shadowed = {},
  };

  const auto ent_it = opinions_.find(entity);
  if (ent_it == opinions_.end()) {
    return explanation;
  }
  const auto schema_it = ent_it->second.find(schema);
  if (schema_it == ent_it->second.end()) {
    return explanation;
  }
  const auto prop_it = schema_it->second.find(property);
  if (prop_it == schema_it->second.end() || prop_it->second.empty()) {
    return explanation;
  }

  std::vector<OverlayOpinion> ranked = prop_it->second;
  std::ranges::sort(ranked, IsStrongerOpinion);
  explanation.winner = std::move(ranked.front());
  explanation.shadowed.reserve(ranked.size() - 1);
  for (size_t i = 1; i < ranked.size(); ++i) {
    explanation.shadowed.push_back(std::move(ranked[i]));
  }
  return explanation;
}

std::vector<std::string> OverlayRegistry::SchemasForEntity(EntityId entity) const {
  std::vector<std::string> out;
  const auto ent_it = opinions_.find(entity);
  if (ent_it == opinions_.end()) {
    return out;
  }
  out.reserve(ent_it->second.size());
  for (const auto& [schema_name, _] : ent_it->second) {
    out.push_back(schema_name);
  }
  return out;
}

std::string OverlayRegistry::DumpEntityOverlaysJson(EntityId entity) const {
  std::string out;
  out.reserve(256);
  out.append("{\"entity\":");
  out.append(std::to_string(entity.raw));
  out.append(",\"schemas\":{");

  const auto ent_it = opinions_.find(entity);
  if (ent_it != opinions_.end()) {
    bool first_schema = true;
    for (const auto& [schema_name, prop_map] : ent_it->second) {
      if (!first_schema) {
        out.push_back(',');
      }
      first_schema = false;
      out.append(EscapeJsonString(schema_name));
      out.append(":{");

      bool first_prop = true;
      for (const auto& [prop_name, ops] : prop_map) {
        if (ops.empty()) {
          continue;
        }
        const OverlayOpinion* best = &ops.front();
        for (size_t i = 1; i < ops.size(); ++i) {
          if (IsStrongerOpinion(ops[i], *best)) {
            best = &ops[i];
          }
        }
        if (!first_prop) {
          out.push_back(',');
        }
        first_prop = false;
        out.append(EscapeJsonString(prop_name));
        out.push_back(':');
        out.append(OverlayValueToJson(best->value));
      }
      out.push_back('}');
    }
  }

  out.append("}}");
  return out;
}

std::string OverlayRegistry::DumpExplanationJson(const ValueExplanation& explanation) const {
  std::string out;
  out.reserve(256);
  out.append("{\"entity\":");
  out.append(std::to_string(explanation.entity.raw));
  out.append(",\"schema\":");
  out.append(EscapeJsonString(explanation.schema));
  out.append(",\"property\":");
  out.append(EscapeJsonString(explanation.property));
  out.append(",\"winner\":");
  if (explanation.winner.has_value()) {
    out.append(FormatOpinionJson(*explanation.winner));
  } else {
    out.append("null");
  }
  out.append(",\"shadowed\":[");
  for (size_t i = 0; i < explanation.shadowed.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    out.append(FormatOpinionJson(explanation.shadowed[i]));
  }
  out.append("]}");
  return out;
}

}  // namespace sv::spine
