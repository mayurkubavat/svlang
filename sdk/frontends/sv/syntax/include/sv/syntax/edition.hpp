/// @file
/// @brief Table-Driven IEEE 1364/1800 Edition Policy & Features
///
///
/// DESIGN PATTERN ARCHITECTURE
/// ---------------------------
/// Supporting IEEE 1364-1995 through IEEE 1800-2023 while allowing any older
/// edition to be disabled cleanly (at compile time OR at runtime) uses three
/// cooperating clean-room patterns:
///
///   1. Declarative Descriptor Table + Composable Delta Bitmasks (Flyweight):
///      Every edition is described once in `EditionDescriptor` with composable
///      keyword-group bitmasks (`KeywordGroupMask`) and 64-bit capability masks
///      (`LrmFeatureMask`). No lexer, preprocessor, parser, or elaboration file
///      duplicates keyword sets or hardcodes ad-hoc version arithmetic.
///   2. Value-Type Strategy / Policy Object (`EditionPolicy`):
///      Passed cleanly across Preprocessor, Lexer, Parser, and Sema with zero
///      virtual dispatch (`-fno-exceptions -fno-rtti` safe). Retiring older
///      editions at runtime is a single call (`EditionPolicy::MinEdition(...)`,
///      `EditionPolicy::Only(...)`, or `policy.Disable(...)`).
///   3. Compile-Time Floor Stripping (`SV_MIN_IEEE_EDITION`):
///      Setting `-DSVLANG_MIN_IEEE_EDITION=2012` (or `2005`, `2009`, `2017`,
///      `2023`) enforces a monotonic compile-time floor via `if constexpr` so
///      disabled legacy editions cannot be re-enabled at runtime.

#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#ifndef SV_MIN_IEEE_EDITION
/// Preprocessor macro `SV_MIN_IEEE_EDITION`.
#define SV_MIN_IEEE_EDITION 1364
#endif

namespace sv::syntax {

/// IEEE 1364 (Verilog) and IEEE 1800 (SystemVerilog) standard editions.
enum class LrmEdition : uint16_t {
  kVerilog1995 = 1995,
  kVerilog2001 = 2001,
  kVerilog2001NoConfig = 2002,
  kVerilog2005 = 2004,
  kSv2005 = 2005,
  kSv2009 = 2009,
  kSv2012 = 2012,
  kSv2017 = 2017,
  kSv2023 = 2023,
};

/// Dense 0-based edition index used for bitmask policies and descriptor lookup.
[[nodiscard]] constexpr uint8_t LrmEditionOrdinal(LrmEdition edition) noexcept {
  switch (edition) {
    case LrmEdition::kVerilog1995:
      return 0;
    case LrmEdition::kVerilog2001:
      return 1;
    case LrmEdition::kVerilog2001NoConfig:
      return 2;
    case LrmEdition::kVerilog2005:
      return 3;
    case LrmEdition::kSv2005:
      return 4;
    case LrmEdition::kSv2009:
      return 5;
    case LrmEdition::kSv2012:
      return 6;
    case LrmEdition::kSv2017:
      return 7;
    case LrmEdition::kSv2023:
      return 8;
  }
  return 8;
}

/// Returns the canonical human-readable standard name (e.g. `"IEEE 1800-2012"`).
[[nodiscard]] constexpr std::string_view LrmEditionName(LrmEdition edition) noexcept {
  switch (edition) {
    case LrmEdition::kVerilog1995:
      return "IEEE 1364-1995";
    case LrmEdition::kVerilog2001:
      return "IEEE 1364-2001";
    case LrmEdition::kVerilog2001NoConfig:
      return "IEEE 1364-2001-noconfig";
    case LrmEdition::kVerilog2005:
      return "IEEE 1364-2005";
    case LrmEdition::kSv2005:
      return "IEEE 1800-2005";
    case LrmEdition::kSv2009:
      return "IEEE 1800-2009";
    case LrmEdition::kSv2012:
      return "IEEE 1800-2012";
    case LrmEdition::kSv2017:
      return "IEEE 1800-2017";
    case LrmEdition::kSv2023:
      return "IEEE 1800-2023";
  }
  return "IEEE 1800-2023";
}

/// Returns the IEEE 1800 §22.14 `` `begin_keywords `` specifier string (e.g. `"1800-2009"`).
[[nodiscard]] constexpr std::string_view LrmEditionSpecifier(LrmEdition edition) noexcept {
  switch (edition) {
    case LrmEdition::kVerilog1995:
      return "1364-1995";
    case LrmEdition::kVerilog2001:
      return "1364-2001";
    case LrmEdition::kVerilog2001NoConfig:
      return "1364-2001-noconfig";
    case LrmEdition::kVerilog2005:
      return "1364-2005";
    case LrmEdition::kSv2005:
      return "1800-2005";
    case LrmEdition::kSv2009:
      return "1800-2009";
    case LrmEdition::kSv2012:
      return "1800-2012";
    case LrmEdition::kSv2017:
      return "1800-2017";
    case LrmEdition::kSv2023:
      return "1800-2023";
  }
  return "1800-2023";
}

/// Parses either a `` `begin_keywords `` specifier (`"1800-2012"`, `"1364-2001-noconfig"`)
/// or a short CLI alias (`"2005"`, `"2009"`, `"2012"`, `"2017"`, `"2023"`).
[[nodiscard]] constexpr std::optional<LrmEdition> ParseLrmEdition(std::string_view text) noexcept {
  if (text == "1364-1995") {
    return LrmEdition::kVerilog1995;
  }
  if (text == "1364-2001") {
    return LrmEdition::kVerilog2001;
  }
  if (text == "1364-2001-noconfig") {
    return LrmEdition::kVerilog2001NoConfig;
  }
  if (text == "1364-2005") {
    return LrmEdition::kVerilog2005;
  }
  if (text == "1800-2005" || text == "2005" || text == "sv2005") {
    return LrmEdition::kSv2005;
  }
  if (text == "1800-2009" || text == "2009" || text == "sv2009") {
    return LrmEdition::kSv2009;
  }
  if (text == "1800-2012" || text == "2012" || text == "sv2012") {
    return LrmEdition::kSv2012;
  }
  if (text == "1800-2017" || text == "2017" || text == "sv2017") {
    return LrmEdition::kSv2017;
  }
  if (text == "1800-2023" || text == "2023" || text == "sv2023") {
    return LrmEdition::kSv2023;
  }
  return std::nullopt;
}

/// Composable keyword delta groups per IEEE 1800-2023 Table 22-1 / Annex B.
enum class KeywordGroup : uint8_t {
  kNone = 0u,
  kV1364_1995 = 1u << 0u,
  kV1364_2001Rest = 1u << 1u,
  kV1364_2001Config = 1u << 2u,
  kV1364_2005Uwire = 1u << 3u,
  kSv1800_2005 = 1u << 4u,
  kSv1800_2009 = 1u << 5u,
  kSv1800_2012 = 1u << 6u,
};

/// Type alias `KeywordGroupMask`.
using KeywordGroupMask = uint16_t;

/// Bit.
[[nodiscard]] constexpr KeywordGroupMask Bit(KeywordGroup g) noexcept {
  return static_cast<KeywordGroupMask>(g);
}

/// Named capability flags representing IEEE 1800-2005 through 1800-2023 language deltas.
enum class LrmFeature : uint32_t {
  kNone = 0u,
  // IEEE 1800-2005 baseline capabilities
  kSv2005Core = uint32_t{1} << 0u,
  kSv2005NetAlias = uint32_t{1} << 1u,
  kSv2005ExternDesignElem = uint32_t{1} << 2u,
  kSv2005Defparam = uint32_t{1} << 3u,
  // IEEE 1800-2009 additions
  kSv2009Checker = uint32_t{1} << 4u,
  kSv2009Let = uint32_t{1} << 5u,
  kSv2009Unique0 = uint32_t{1} << 6u,
  kSv2009GlobalClocking = uint32_t{1} << 7u,
  kSv2009DefaultDisableIff = uint32_t{1} << 8u,
  kSv2009PackageExport = uint32_t{1} << 9u,
  kSv2009SvaLtl = uint32_t{1} << 10u,
  kSv2009InferredClockDisable = uint32_t{1} << 11u,
  // IEEE 1800-2012 additions
  kSv2012InterfaceClass = uint32_t{1} << 12u,
  kSv2012NettypeInterconnect = uint32_t{1} << 13u,
  kSv2012SoftUniqueConstraints = uint32_t{1} << 14u,
  kSv2012DeferredFinalAssert = uint32_t{1} << 15u,
  // IEEE 1800-2017 clarifications & refinements
  kSv2017Clarifications = uint32_t{1} << 16u,
  // IEEE 1800-2023 additions
  kSv2023TripleQuoteStrings = uint32_t{1} << 17u,
  kSv2023OverrideSpecifiers = uint32_t{1} << 18u,
  kSv2023DefaultCtorForwarding = uint32_t{1} << 19u,
  kSv2023IfdefBoolExpr = uint32_t{1} << 20u,
  kSv2023WeakReference = uint32_t{1} << 21u,
  kSv2023ArrayMap = uint32_t{1} << 22u,
  kSv2023RestrictedTypeParams = uint32_t{1} << 23u,
  kSv2023SoftPackedUnion = uint32_t{1} << 24u,
  kSv2023DistDefault = uint32_t{1} << 25u,
  kSv2023CovergroupExtends = uint32_t{1} << 26u,
  kSv2023TypeOperatorExpr = uint32_t{1} << 27u,
};

/// Type alias `LrmFeatureMask`.
using LrmFeatureMask = uint64_t;

/// Feature bit.
[[nodiscard]] constexpr LrmFeatureMask FeatureBit(LrmFeature f) noexcept {
  return static_cast<LrmFeatureMask>(f);
}

/// Static flyweight descriptor for a single IEEE edition.
struct EditionDescriptor {
  /// Edition.
  LrmEdition edition = LrmEdition::kSv2023;
  /// Floor bucket.
  uint16_t floor_bucket = 2023;
  /// Canonical name.
  std::string_view canonical_name = "IEEE 1800-2023";
  /// Specifier.
  std::string_view specifier = "1800-2023";
  /// Keyword groups.
  KeywordGroupMask keyword_groups = 0;
  /// Features.
  LrmFeatureMask features = 0;
  /// Deprecated features.
  LrmFeatureMask deprecated_features = 0;
};

/// Returns the flyweight descriptor for `edition`.
[[nodiscard]] const EditionDescriptor& GetEditionDescriptor(LrmEdition edition) noexcept;

/// Returns the minimum IEEE edition that introduced `feature`.
[[nodiscard]] constexpr LrmEdition FeatureMinEdition(LrmFeature feature) noexcept {
  switch (feature) {
    case LrmFeature::kNone:
    case LrmFeature::kSv2005Core:
    case LrmFeature::kSv2005NetAlias:
    case LrmFeature::kSv2005ExternDesignElem:
    case LrmFeature::kSv2005Defparam:
      return LrmEdition::kSv2005;
    case LrmFeature::kSv2009Checker:
    case LrmFeature::kSv2009Let:
    case LrmFeature::kSv2009Unique0:
    case LrmFeature::kSv2009GlobalClocking:
    case LrmFeature::kSv2009DefaultDisableIff:
    case LrmFeature::kSv2009PackageExport:
    case LrmFeature::kSv2009SvaLtl:
    case LrmFeature::kSv2009InferredClockDisable:
      return LrmEdition::kSv2009;
    case LrmFeature::kSv2012InterfaceClass:
    case LrmFeature::kSv2012NettypeInterconnect:
    case LrmFeature::kSv2012SoftUniqueConstraints:
    case LrmFeature::kSv2012DeferredFinalAssert:
      return LrmEdition::kSv2012;
    case LrmFeature::kSv2017Clarifications:
      return LrmEdition::kSv2017;
    case LrmFeature::kSv2023TripleQuoteStrings:
    case LrmFeature::kSv2023OverrideSpecifiers:
    case LrmFeature::kSv2023DefaultCtorForwarding:
    case LrmFeature::kSv2023IfdefBoolExpr:
    case LrmFeature::kSv2023WeakReference:
    case LrmFeature::kSv2023ArrayMap:
    case LrmFeature::kSv2023RestrictedTypeParams:
    case LrmFeature::kSv2023SoftPackedUnion:
    case LrmFeature::kSv2023DistDefault:
    case LrmFeature::kSv2023CovergroupExtends:
    case LrmFeature::kSv2023TypeOperatorExpr:
      return LrmEdition::kSv2023;
  }
  return LrmEdition::kSv2023;
}

/// Returns which keyword delta group owns `word`, or `KeywordGroup::kNone` if it is not a
/// reserved IEEE 1364/1800 keyword in any edition.
[[nodiscard]] KeywordGroup KeywordGroupOfWord(std::string_view word) noexcept;

/// Returns true if `word` is a reserved keyword under IEEE edition `edition`.
[[nodiscard]] bool IsKeywordInEdition(LrmEdition edition, std::string_view word) noexcept;

/// Bitmask over `LrmEditionOrdinal(edition)` for O(1) edition policy evaluation.
using EditionMask = uint16_t;

/// Edition bit.
[[nodiscard]] constexpr EditionMask EditionBit(LrmEdition edition) noexcept {
  return static_cast<EditionMask>(1u << LrmEditionOrdinal(edition));
}

/// Pluggable Strategy/Policy governing which IEEE 1364/1800 editions and legacy features are
/// enabled at compile time (`SV_MIN_IEEE_EDITION`) and runtime.
struct EditionPolicy {
  /// Constant `kCompileTimeMinBucket` (compile time min bucket).
  static constexpr uint16_t kCompileTimeMinBucket = static_cast<uint16_t>(SV_MIN_IEEE_EDITION);

  /// Enabled editions.
  EditionMask enabled_editions = CompileTimeEnabledMask();
  /// Default edition.
  LrmEdition default_edition = LrmEdition::kSv2023;
  /// Disabled features.
  LrmFeatureMask disabled_features = 0;

  /// Compile-time minimum enabled edition enforced by `SV_MIN_IEEE_EDITION`.
  [[nodiscard]] static constexpr LrmEdition CompileTimeMinEdition() noexcept {
    if constexpr (kCompileTimeMinBucket >= 2023) {
      return LrmEdition::kSv2023;
    } else if constexpr (kCompileTimeMinBucket >= 2017) {
      return LrmEdition::kSv2017;
    } else if constexpr (kCompileTimeMinBucket >= 2012) {
      return LrmEdition::kSv2012;
    } else if constexpr (kCompileTimeMinBucket >= 2009) {
      return LrmEdition::kSv2009;
    } else if constexpr (kCompileTimeMinBucket >= 2005) {
      return LrmEdition::kSv2005;
    } else {
      return LrmEdition::kVerilog1995;
    }
  }

  /// Compile-time mask of all editions permitted by `SV_MIN_IEEE_EDITION`.
  [[nodiscard]] static constexpr EditionMask CompileTimeEnabledMask() noexcept {
    EditionMask mask = 0;
    const uint8_t min_ord = LrmEditionOrdinal(CompileTimeMinEdition());
    for (uint8_t ord = min_ord; ord <= LrmEditionOrdinal(LrmEdition::kSv2023); ++ord) {
      mask = static_cast<EditionMask>(mask | static_cast<EditionMask>(1u << ord));
    }
    return mask;
  }

  /// Enables every edition allowed by the compile-time floor.
  [[nodiscard]] static constexpr EditionPolicy All(
      LrmEdition default_ed = LrmEdition::kSv2023) noexcept {
    return EditionPolicy{
        .enabled_editions = CompileTimeEnabledMask(),
        .default_edition = default_ed,
        .disabled_features = 0,
    };
  }

  /// Disables every edition strictly older than `min_edition` in a single call.
  [[nodiscard]] static constexpr EditionPolicy MinEdition(
      LrmEdition min_edition, LrmEdition default_ed = LrmEdition::kSv2023) noexcept {
    EditionMask mask = 0;
    const uint8_t min_ord = LrmEditionOrdinal(min_edition);
    for (uint8_t ord = min_ord; ord <= LrmEditionOrdinal(LrmEdition::kSv2023); ++ord) {
      mask = static_cast<EditionMask>(mask | static_cast<EditionMask>(1u << ord));
    }
    return EditionPolicy{
        .enabled_editions = static_cast<EditionMask>(mask & CompileTimeEnabledMask()),
        .default_edition = default_ed,
        .disabled_features = 0,
    };
  }

  /// Permits strictly one edition (if allowed by the compile-time floor).
  [[nodiscard]] static constexpr EditionPolicy Only(LrmEdition edition) noexcept {
    return EditionPolicy{
        .enabled_editions =
            static_cast<EditionMask>(EditionBit(edition) & CompileTimeEnabledMask()),
        .default_edition = edition,
        .disabled_features = 0,
    };
  }

  /// Shortcut for strict IEEE 1800-2023-only mode.
  [[nodiscard]] static constexpr EditionPolicy Sv2023Only() noexcept {
    return Only(LrmEdition::kSv2023);
  }

  /// Surgically disables a single edition at runtime.
  constexpr EditionPolicy& Disable(LrmEdition edition) noexcept {
    const unsigned bit = EditionBit(edition);
    enabled_editions = static_cast<EditionMask>(static_cast<unsigned>(enabled_editions) & ~bit);
    return *this;
  }

  /// Disables every edition strictly older than `min_edition`.
  constexpr EditionPolicy& DisableOlderThan(LrmEdition min_edition) noexcept {
    const uint8_t min_ord = LrmEditionOrdinal(min_edition);
    for (uint8_t ord = 0; ord < min_ord; ++ord) {
      const unsigned bit = 1u << static_cast<unsigned>(ord);
      enabled_editions = static_cast<EditionMask>(static_cast<unsigned>(enabled_editions) & ~bit);
    }
    return *this;
  }

  /// Disables an individual legacy feature (e.g., `LrmFeature::kSv2005Defparam`) without
  /// retiring an entire edition.
  constexpr EditionPolicy& DisableFeature(LrmFeature feature) noexcept {
    disabled_features |= FeatureBit(feature);
    return *this;
  }

  /// Returns true iff `edition` is enabled under both compile-time floor and runtime policy.
  [[nodiscard]] constexpr bool IsEditionEnabled(LrmEdition edition) const noexcept {
    const auto effective = static_cast<EditionMask>(enabled_editions & CompileTimeEnabledMask());
    return (effective & EditionBit(edition)) != 0u;
  }

  /// Returns true iff `active_edition` is enabled AND supports `feature` AND `feature` has not
  /// been explicitly disabled by this policy.
  [[nodiscard]] bool Supports(LrmEdition active_edition, LrmFeature feature) const noexcept {
    if (!IsEditionEnabled(active_edition)) {
      return false;
    }
    if ((disabled_features & FeatureBit(feature)) != 0u) {
      return false;
    }
    return (GetEditionDescriptor(active_edition).features & FeatureBit(feature)) != 0u;
  }

  /// Returns true iff `word` is a reserved keyword under `active_edition`.
  [[nodiscard]] bool IsKeyword(LrmEdition active_edition, std::string_view word) const noexcept {
    return IsKeywordInEdition(active_edition, word);
  }

  /// Equality comparison operator.
  constexpr bool operator==(const EditionPolicy&) const noexcept = default;
};

}  // namespace sv::syntax
