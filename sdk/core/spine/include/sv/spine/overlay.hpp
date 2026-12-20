/// @file
/// @brief OpenUSD-Style Layered Applied Domain Overlays
///
///
/// Lets multiple domain frontends and analysis passes (UPF power intent, SDC
/// timing constraints, SystemC/TLM metadata, what-if overrides) attach typed
/// opinions to universal `EntityId`s without mutating core RTL/AST nodes.
///
/// Composition semantics:
///   - Single-apply schemas: `"upf.power_domain"`, `"upf.isolation"`, `"sc.object"`
///   - Multi-apply named schemas: `"sdc.clock:func_mode"`, `"sdc.clock:test_mode"`
///   - Deterministic resolution: higher `LayerPrecedence` wins; within equal
///     precedence, higher `LayerId` (later sublayer) wins.
///   - Full provenance: `ExplainValueSource` reports the winning opinion and
///     all shadowed lower-precedence opinions in descending strength order.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include "sv/base/error.hpp"
#include "sv/base/ids.hpp"

namespace sv::spine {

/// Composition precedence tier (higher value overrides lower value).
enum class LayerPrecedence : uint8_t {
  kFunctionalDefault = 0,
  kIpSublayer = 1,
  kSocSublayer = 2,
  kModeOverlay = 3,
  kWhatIfOverride = 4,
};

/// Returns the canonical lowercase string name for a `LayerPrecedence` tier.
[[nodiscard]] constexpr std::string_view LayerPrecedenceName(LayerPrecedence p) noexcept {
  switch (p) {
    case LayerPrecedence::kFunctionalDefault:
      return "functional_default";
    case LayerPrecedence::kIpSublayer:
      return "ip_sublayer";
    case LayerPrecedence::kSocSublayer:
      return "soc_sublayer";
    case LayerPrecedence::kModeOverlay:
      return "mode_overlay";
    case LayerPrecedence::kWhatIfOverride:
      return "what_if_override";
  }
  return "functional_default";
}

/// Registered overlay layer in the composition stack.
struct OverlayLayer {
  /// Unique identifier.
  LayerId id = LayerId::Invalid();
  /// Identifier name.
  std::string name;
  /// Overlay layer precedence tier.
  LayerPrecedence precedence = LayerPrecedence::kFunctionalDefault;
  /// Source uri.
  std::string source_uri;
};

/// Typed scalar or string-list overlay property value.
using OverlayValue =
    std::variant<bool, int64_t, uint64_t, double, std::string, std::vector<std::string>>;

/// Serializes an `OverlayValue` into valid RFC 8259 JSON.
[[nodiscard]] std::string OverlayValueToJson(const OverlayValue& value);

/// Single opinion contributed by one layer on an `(entity, schema, property)` slot.
struct OverlayOpinion {
  /// Layer id.
  LayerId layer_id = LayerId::Invalid();
  /// Overlay layer name.
  std::string layer_name;
  /// Overlay layer precedence tier.
  LayerPrecedence precedence = LayerPrecedence::kFunctionalDefault;
  /// Associated value payload.
  OverlayValue value = false;
  /// Source loc.
  SourceLoc source_loc = SourceLoc::Unknown();
  /// Optional human-readable provenance note.
  std::string note;
};

/// Provenance report showing the winning opinion and every shadowed opinion.
struct ValueExplanation {
  /// Entity.
  EntityId entity = EntityId::Invalid();
  /// Overlay schema identifier.
  std::string schema;
  /// Property.
  std::string property;
  /// Winner.
  std::optional<OverlayOpinion> winner;
  /// Shadowed.
  std::vector<OverlayOpinion> shadowed;
};

/// Layered multi-schema overlay store attached to `DesignGraph` entities.
class OverlayRegistry {
 public:
  OverlayRegistry() = default;

  /// Registers a new overlay layer and returns its dense `LayerId`.
  [[nodiscard]] LayerId AddLayer(std::string name, LayerPrecedence precedence,
                                 std::string source_uri = {});

  /// Returns the number of registered overlay layers.
  [[nodiscard]] size_t LayerCount() const noexcept { return layers_.size(); }

  /// Returns the layer descriptor for `layer_id`, or `nullptr` if invalid.
  [[nodiscard]] const OverlayLayer* GetLayer(LayerId layer_id) const noexcept;

  /// Returns all registered layers in `LayerId` order.
  [[nodiscard]] const std::vector<OverlayLayer>& Layers() const noexcept { return layers_; }

  /// Applies an opinion from `layer_id` onto `(entity, schema, property)`.
  ///
  /// Both single-apply schemas (`"upf.power_domain"`) and multi-apply named
  /// schemas (`"sdc.clock:func_mode"`) are supported natively.
  void ApplyOpinion(LayerId layer_id, EntityId entity, std::string_view schema,
                    std::string_view property, OverlayValue value,
                    SourceLoc loc = SourceLoc::Unknown(), std::string note = {});

  /// Returns true iff `entity` has at least one opinion under exact `schema`.
  [[nodiscard]] bool HasSchema(EntityId entity, std::string_view schema) const;

  /// Resolves the strongest opinion value for `(entity, schema, property)`.
  [[nodiscard]] std::optional<OverlayValue> GetValue(EntityId entity, std::string_view schema,
                                                     std::string_view property) const;

  /// Resolves the winning opinion and all shadowed opinions in descending strength order.
  [[nodiscard]] ValueExplanation ExplainValueSource(EntityId entity, std::string_view schema,
                                                    std::string_view property) const;

  /// Returns all applied schema names for `entity` in deterministic lexicographical order.
  [[nodiscard]] std::vector<std::string> SchemasForEntity(EntityId entity) const;

  /// Emits deterministic RFC 8259 JSON of all resolved schemas/properties for `entity`.
  [[nodiscard]] std::string DumpEntityOverlaysJson(EntityId entity) const;

  /// Emits deterministic RFC 8259 JSON for a `ValueExplanation`.
  [[nodiscard]] std::string DumpExplanationJson(const ValueExplanation& explanation) const;

 private:
  using PropertyMap = std::map<std::string, std::vector<OverlayOpinion>, std::less<>>;
  using SchemaMap = std::map<std::string, PropertyMap, std::less<>>;

  std::vector<OverlayLayer> layers_;
  std::unordered_map<EntityId, SchemaMap> opinions_;
};

}  // namespace sv::spine
