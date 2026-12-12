//! Table-driven IEEE 1364 / IEEE 1800 edition metadata and runtime + compile-time
//! [`EditionPolicy`].
//!
//! Compile-time availability is controlled by additive Cargo features
//! (`edition-1364`, `edition-2005`, `edition-2009`, `edition-2012`, `edition-2017`);
//! IEEE 1800-2023 is always compiled in. Runtime narrowing is layered on top via
//! [`EditionPolicy`].

use std::ops::{BitAnd, BitAndAssign, BitOr, BitOrAssign, Not};

use crate::{is_keyword_in, KeywordVersion};

/// Bitflag set of IEEE 1364 / IEEE 1800 language features introduced across editions.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub struct LrmFeature(u64);

impl LrmFeature {
    /// Empty feature set.
    pub const NONE: Self = Self(0);

    // IEEE 1364 milestones
    /// IEEE 1364-1995 core Verilog constructs.
    pub const VERILOG_1995: Self = Self(1 << 0);
    /// IEEE 1364-2001 ANSI port/parameter lists, signed arithmetic, `localparam`, `automatic`.
    pub const VERILOG_2001_ANSI: Self = Self(1 << 1);
    /// IEEE 1364-2001 `generate` / `genvar` constructs.
    pub const VERILOG_2001_GENERATE: Self = Self(1 << 2);
    /// IEEE 1364-2001 `config` / `library` / `liblist` configuration blocks.
    pub const VERILOG_2001_CONFIG: Self = Self(1 << 3);
    /// IEEE 1364-2005 `uwire` net type.
    pub const VERILOG_2005_UWIRE: Self = Self(1 << 4);

    // IEEE 1800-2005 milestones
    /// IEEE 1800-2005 SystemVerilog data types (`logic`, `bit`, `enum`, `struct`, `union`, `typedef`, `string`).
    pub const SV2005_DATA_TYPES: Self = Self(1 << 5);
    /// IEEE 1800-2005 `interface`, `program`, `package`, `alias`, `extern` modules.
    pub const SV2005_DESIGN_UNITS: Self = Self(1 << 6);
    /// IEEE 1800-2005 classes, constraints, and covergroups.
    pub const SV2005_CLASSES: Self = Self(1 << 7);
    /// IEEE 1800-2005 concurrent and immediate assertions (`assert`, `assume`, `cover`, `property`, `sequence`).
    pub const SV2005_ASSERTIONS: Self = Self(1 << 8);

    // IEEE 1800-2009 milestones
    /// IEEE 1800-2009 `checker` / `endchecker` and `let` declarations.
    pub const SV2009_CHECKERS: Self = Self(1 << 9);
    /// IEEE 1800-2009 LTL SVA operators (`accept_on`, `reject_on`, `until`, `eventually`, `nexttime`, `implies`, `strong`/`weak`, `default disable iff`).
    pub const SV2009_SVA_LTL: Self = Self(1 << 10);
    /// IEEE 1800-2009 `unique0` priority modifier.
    pub const SV2009_UNIQUE0: Self = Self(1 << 11);
    /// IEEE 1800-2009 package `export` declarations.
    pub const SV2009_PACKAGE_EXPORT: Self = Self(1 << 12);

    // IEEE 1800-2012 milestones
    /// IEEE 1800-2012 `interface class` and `implements`.
    pub const SV2012_INTERFACE_CLASSES: Self = Self(1 << 13);
    /// IEEE 1800-2012 user-defined `nettype` and `interconnect` nets.
    pub const SV2012_NETTYPE: Self = Self(1 << 14);
    /// IEEE 1800-2012 `soft` and `unique` constraints.
    pub const SV2012_SOFT_CONSTRAINTS: Self = Self(1 << 15);

    // IEEE 1800-2017 milestones
    /// IEEE 1800-2017 deferred assertion refinements (`assert #0`, `assert final`) and static cast clarifications.
    pub const SV2017_DEFERRED_ASSERTIONS: Self = Self(1 << 16);

    // IEEE 1800-2023 milestones
    /// IEEE 1800-2023 triple-quoted multiline string literals (`"""..."""`).
    pub const SV2023_TRIPLE_QUOTED_STRINGS: Self = Self(1 << 17);
    /// IEEE 1800-2023 boolean expressions in `` `ifdef `` / `` `elsif `` directives.
    pub const SV2023_COND_EXPR_IFDEF: Self = Self(1 << 18);
    /// IEEE 1800-2023 class method/class override specifiers (`:initial`, `:extends`, `:final`) and `new(default)`.
    pub const SV2023_CLASS_OVERRIDES: Self = Self(1 << 19);
    /// IEEE 1800-2023 built-in `weak_reference` class.
    pub const SV2023_WEAK_REFERENCE: Self = Self(1 << 20);
    /// IEEE 1800-2023 `array::map` locator method.
    pub const SV2023_ARRAY_MAP: Self = Self(1 << 21);
    /// IEEE 1800-2023 `type()` comparisons and restricted type parameters (`parameter type struct T`).
    pub const SV2023_TYPE_OPERATORS: Self = Self(1 << 22);
    /// IEEE 1800-2023 `union soft packed` declarations.
    pub const SV2023_SOFT_PACKED_UNION: Self = Self(1 << 23);
    /// IEEE 1800-2023 `dist` `default` weight clause.
    pub const SV2023_DIST_DEFAULT: Self = Self(1 << 24);
    /// IEEE 1800-2023 elaboration severity system tasks (`$error`, `$fatal`, etc.).
    pub const SV2023_ELAB_TASKS: Self = Self(1 << 25);

    /// Returns the raw `u64` bit representation.
    pub const fn bits(self) -> u64 {
        self.0
    }

    /// Constructs a feature set from raw `u64` bits.
    pub const fn from_bits(bits: u64) -> Self {
        Self(bits)
    }

    /// Bitwise union of two feature sets.
    pub const fn union(self, other: Self) -> Self {
        Self(self.0 | other.0)
    }

    /// Bitwise intersection of two feature sets.
    pub const fn intersection(self, other: Self) -> Self {
        Self(self.0 & other.0)
    }

    /// Features in `self` that are not in `other`.
    pub const fn difference(self, other: Self) -> Self {
        Self(self.0 & !other.0)
    }

    /// True when every feature bit in `other` is set in `self`.
    pub const fn contains(self, other: Self) -> bool {
        (self.0 & other.0) == other.0
    }

    /// True when no feature bits are set.
    pub const fn is_empty(self) -> bool {
        self.0 == 0
    }
}

impl BitOr for LrmFeature {
    type Output = Self;
    fn bitor(self, rhs: Self) -> Self::Output {
        self.union(rhs)
    }
}

impl BitOrAssign for LrmFeature {
    fn bitor_assign(&mut self, rhs: Self) {
        self.0 |= rhs.0;
    }
}

impl BitAnd for LrmFeature {
    type Output = Self;
    fn bitand(self, rhs: Self) -> Self::Output {
        self.intersection(rhs)
    }
}

impl BitAndAssign for LrmFeature {
    fn bitand_assign(&mut self, rhs: Self) {
        self.0 &= rhs.0;
    }
}

impl Not for LrmFeature {
    type Output = Self;
    fn not(self) -> Self::Output {
        Self(!self.0)
    }
}

const FEATURES_1364_1995: LrmFeature = LrmFeature::VERILOG_1995;

const FEATURES_1364_2001_NOCONFIG: LrmFeature =
    FEATURES_1364_1995.union(LrmFeature::VERILOG_2001_ANSI).union(LrmFeature::VERILOG_2001_GENERATE);

const FEATURES_1364_2001: LrmFeature = FEATURES_1364_2001_NOCONFIG.union(LrmFeature::VERILOG_2001_CONFIG);

const FEATURES_1364_2005: LrmFeature = FEATURES_1364_2001.union(LrmFeature::VERILOG_2005_UWIRE);

const FEATURES_1800_2005: LrmFeature = FEATURES_1364_2005
    .union(LrmFeature::SV2005_DATA_TYPES)
    .union(LrmFeature::SV2005_DESIGN_UNITS)
    .union(LrmFeature::SV2005_CLASSES)
    .union(LrmFeature::SV2005_ASSERTIONS);

const FEATURES_1800_2009: LrmFeature = FEATURES_1800_2005
    .union(LrmFeature::SV2009_CHECKERS)
    .union(LrmFeature::SV2009_SVA_LTL)
    .union(LrmFeature::SV2009_UNIQUE0)
    .union(LrmFeature::SV2009_PACKAGE_EXPORT);

const FEATURES_1800_2012: LrmFeature = FEATURES_1800_2009
    .union(LrmFeature::SV2012_INTERFACE_CLASSES)
    .union(LrmFeature::SV2012_NETTYPE)
    .union(LrmFeature::SV2012_SOFT_CONSTRAINTS);

const FEATURES_1800_2017: LrmFeature = FEATURES_1800_2012.union(LrmFeature::SV2017_DEFERRED_ASSERTIONS);

const FEATURES_1800_2023: LrmFeature = FEATURES_1800_2017
    .union(LrmFeature::SV2023_TRIPLE_QUOTED_STRINGS)
    .union(LrmFeature::SV2023_COND_EXPR_IFDEF)
    .union(LrmFeature::SV2023_CLASS_OVERRIDES)
    .union(LrmFeature::SV2023_WEAK_REFERENCE)
    .union(LrmFeature::SV2023_ARRAY_MAP)
    .union(LrmFeature::SV2023_TYPE_OPERATORS)
    .union(LrmFeature::SV2023_SOFT_PACKED_UNION)
    .union(LrmFeature::SV2023_DIST_DEFAULT)
    .union(LrmFeature::SV2023_ELAB_TASKS);

/// Static metadata describing a single IEEE 1364 / IEEE 1800 language edition.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct EditionDescriptor {
    /// Keyword version discriminant for this edition.
    pub version: KeywordVersion,
    /// Official IEEE 1800 Clause 22.14 `` `begin_keywords `` specifier string.
    pub specifier: &'static str,
    /// Monotonic edition rank (`0` = 1364-1995 through `7` = 1800-2023).
    pub rank: u8,
    /// Standard publication year.
    pub year: u16,
    /// Bit mask (`version.bit()`) used in [`EditionPolicy`].
    pub bit: u16,
    /// Cumulative [`LrmFeature`] set supported by this edition.
    pub features: LrmFeature,
}

/// Static descriptor table indexed by [`KeywordVersion::index`].
pub const EDITIONS: [EditionDescriptor; 9] = [
    EditionDescriptor {
        version: KeywordVersion::V1364_1995,
        specifier: "1364-1995",
        rank: 0,
        year: 1995,
        bit: KeywordVersion::V1364_1995.bit(),
        features: FEATURES_1364_1995,
    },
    EditionDescriptor {
        version: KeywordVersion::V1364_2001,
        specifier: "1364-2001",
        rank: 1,
        year: 2001,
        bit: KeywordVersion::V1364_2001.bit(),
        features: FEATURES_1364_2001,
    },
    EditionDescriptor {
        version: KeywordVersion::V1364_2001NoConfig,
        specifier: "1364-2001-noconfig",
        rank: 1,
        year: 2001,
        bit: KeywordVersion::V1364_2001NoConfig.bit(),
        features: FEATURES_1364_2001_NOCONFIG,
    },
    EditionDescriptor {
        version: KeywordVersion::V1364_2005,
        specifier: "1364-2005",
        rank: 2,
        year: 2005,
        bit: KeywordVersion::V1364_2005.bit(),
        features: FEATURES_1364_2005,
    },
    EditionDescriptor {
        version: KeywordVersion::V1800_2005,
        specifier: "1800-2005",
        rank: 3,
        year: 2005,
        bit: KeywordVersion::V1800_2005.bit(),
        features: FEATURES_1800_2005,
    },
    EditionDescriptor {
        version: KeywordVersion::V1800_2009,
        specifier: "1800-2009",
        rank: 4,
        year: 2009,
        bit: KeywordVersion::V1800_2009.bit(),
        features: FEATURES_1800_2009,
    },
    EditionDescriptor {
        version: KeywordVersion::V1800_2012,
        specifier: "1800-2012",
        rank: 5,
        year: 2012,
        bit: KeywordVersion::V1800_2012.bit(),
        features: FEATURES_1800_2012,
    },
    EditionDescriptor {
        version: KeywordVersion::V1800_2017,
        specifier: "1800-2017",
        rank: 6,
        year: 2017,
        bit: KeywordVersion::V1800_2017.bit(),
        features: FEATURES_1800_2017,
    },
    EditionDescriptor {
        version: KeywordVersion::V1800_2023,
        specifier: "1800-2023",
        rank: 7,
        year: 2023,
        bit: KeywordVersion::V1800_2023.bit(),
        features: FEATURES_1800_2023,
    },
];

/// Returns the static [`EditionDescriptor`] for `version`.
pub const fn edition_descriptor(version: KeywordVersion) -> &'static EditionDescriptor {
    &EDITIONS[version.index()]
}

/// Bitmask of all [`KeywordVersion`] editions enabled at compile time via
/// `edition-*` Cargo features (`V1800_2023` is always enabled).
pub const fn compile_time_enabled_mask() -> u16 {
    let f1364 = if cfg!(feature = "edition-1364") {
        KeywordVersion::V1364_1995.bit()
            | KeywordVersion::V1364_2001.bit()
            | KeywordVersion::V1364_2001NoConfig.bit()
            | KeywordVersion::V1364_2005.bit()
    } else {
        0
    };
    let f2005 = if cfg!(feature = "edition-2005") { KeywordVersion::V1800_2005.bit() } else { 0 };
    let f2009 = if cfg!(feature = "edition-2009") { KeywordVersion::V1800_2009.bit() } else { 0 };
    let f2012 = if cfg!(feature = "edition-2012") { KeywordVersion::V1800_2012.bit() } else { 0 };
    let f2017 = if cfg!(feature = "edition-2017") { KeywordVersion::V1800_2017.bit() } else { 0 };
    KeywordVersion::V1800_2023.bit() | f1364 | f2005 | f2009 | f2012 | f2017
}

/// Runtime and compile-time policy controlling which IEEE 1364 / IEEE 1800
/// editions and [`LrmFeature`] flags are active.
///
/// Effective edition availability is always the intersection of
/// [`compile_time_enabled_mask`] and [`Self::enabled_mask`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct EditionPolicy {
    /// Active keyword edition when no `` `begin_keywords `` directive is on the stack.
    pub default_edition: KeywordVersion,
    /// Runtime bitmask of permitted editions (each bit is `version.bit()`).
    pub enabled_mask: u16,
    /// Runtime bitmask of explicitly disabled [`LrmFeature`] flags.
    pub disabled_features: LrmFeature,
}

impl Default for EditionPolicy {
    fn default() -> Self {
        Self::all()
    }
}

impl EditionPolicy {
    /// Permits every edition enabled at compile time, defaulting to IEEE 1800-2023.
    pub const fn all() -> Self {
        Self {
            default_edition: KeywordVersion::V1800_2023,
            enabled_mask: compile_time_enabled_mask(),
            disabled_features: LrmFeature::NONE,
        }
    }

    /// Permits `min` and every newer edition (still intersected with compile-time features),
    /// defaulting to IEEE 1800-2023.
    pub const fn min_edition(min: KeywordVersion) -> Self {
        Self::all().disable_older_than(min)
    }

    /// Permits only `ver` (still intersected with compile-time features) and sets
    /// `default_edition` to `ver`.
    pub const fn only(ver: KeywordVersion) -> Self {
        Self {
            default_edition: ver,
            enabled_mask: ver.bit() & compile_time_enabled_mask(),
            disabled_features: LrmFeature::NONE,
        }
    }

    /// Permits only IEEE 1800-2023.
    pub const fn sv2023_only() -> Self {
        Self::only(KeywordVersion::V1800_2023)
    }

    /// Sets the default keyword edition used when no `` `begin_keywords `` block is active.
    #[must_use]
    pub const fn with_default_edition(mut self, ver: KeywordVersion) -> Self {
        self.default_edition = ver;
        self
    }

    /// Disables a single edition at runtime.
    #[must_use]
    pub const fn disable(mut self, ver: KeywordVersion) -> Self {
        self.enabled_mask &= !ver.bit();
        self
    }

    /// Disables every edition strictly older than `min` (by [`EditionDescriptor::rank`]).
    #[must_use]
    pub const fn disable_older_than(mut self, min: KeywordVersion) -> Self {
        let min_rank = edition_descriptor(min).rank;
        let mut i = 0;
        while i < EDITIONS.len() {
            if EDITIONS[i].rank < min_rank {
                self.enabled_mask &= !EDITIONS[i].bit;
            }
            i += 1;
        }
        self
    }

    /// Disables one or more [`LrmFeature`] flags at runtime across all editions.
    #[must_use]
    pub const fn disable_feature(mut self, feat: LrmFeature) -> Self {
        self.disabled_features = self.disabled_features.union(feat);
        self
    }

    /// Effective bitmask after intersecting runtime and compile-time masks.
    pub const fn effective_enabled_mask(&self) -> u16 {
        self.enabled_mask & compile_time_enabled_mask()
    }

    /// True when `ver` is enabled both at compile time (`edition-*` Cargo features)
    /// and in this runtime policy.
    pub const fn is_edition_enabled(&self, ver: KeywordVersion) -> bool {
        (self.effective_enabled_mask() & ver.bit()) != 0
    }

    /// True when `ver` is enabled and provides every bit in `feat`, with none of those
    /// bits disabled via [`Self::disable_feature`].
    pub const fn supports(&self, ver: KeywordVersion, feat: LrmFeature) -> bool {
        self.is_edition_enabled(ver)
            && edition_descriptor(ver).features.contains(feat)
            && self.disabled_features.intersection(feat).is_empty()
    }

    /// True when `ver` is enabled under this policy and `word` is a reserved keyword in `ver`.
    pub fn is_keyword(&self, ver: KeywordVersion, word: &str) -> bool {
        self.is_edition_enabled(ver) && is_keyword_in(ver, word)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn descriptor_table_matches_enum_order_and_specifiers() {
        for (idx, ver) in KeywordVersion::ALL.iter().copied().enumerate() {
            let desc = edition_descriptor(ver);
            assert_eq!(ver.index(), idx);
            assert_eq!(desc.version, ver);
            assert_eq!(desc.specifier, ver.specifier());
            assert_eq!(desc.bit, ver.bit());
            assert_eq!(KeywordVersion::from_specifier(desc.specifier), Some(ver));
        }
    }

    #[test]
    fn compile_time_feature_mask_enforced_by_policy() {
        let all = EditionPolicy::all();
        assert!(all.is_edition_enabled(KeywordVersion::V1800_2023));
        assert_eq!(all.is_edition_enabled(KeywordVersion::V1364_1995), cfg!(feature = "edition-1364"));
        assert_eq!(all.is_edition_enabled(KeywordVersion::V1364_2001), cfg!(feature = "edition-1364"));
        assert_eq!(all.is_edition_enabled(KeywordVersion::V1364_2001NoConfig), cfg!(feature = "edition-1364"));
        assert_eq!(all.is_edition_enabled(KeywordVersion::V1364_2005), cfg!(feature = "edition-1364"));
        assert_eq!(all.is_edition_enabled(KeywordVersion::V1800_2005), cfg!(feature = "edition-2005"));
        assert_eq!(all.is_edition_enabled(KeywordVersion::V1800_2009), cfg!(feature = "edition-2009"));
        assert_eq!(all.is_edition_enabled(KeywordVersion::V1800_2012), cfg!(feature = "edition-2012"));
        assert_eq!(all.is_edition_enabled(KeywordVersion::V1800_2017), cfg!(feature = "edition-2017"));

        // Even if someone manually sets every bit in `enabled_mask`, compile-time gating still wins.
        let forced = EditionPolicy {
            default_edition: KeywordVersion::V1800_2023,
            enabled_mask: u16::MAX,
            disabled_features: LrmFeature::NONE,
        };
        assert_eq!(forced.effective_enabled_mask(), compile_time_enabled_mask());
        assert_eq!(forced.is_edition_enabled(KeywordVersion::V1800_2005), cfg!(feature = "edition-2005"));
        assert_eq!(forced.is_edition_enabled(KeywordVersion::V1800_2009), cfg!(feature = "edition-2009"));
        assert_eq!(forced.is_edition_enabled(KeywordVersion::V1800_2012), cfg!(feature = "edition-2012"));
        assert_eq!(forced.is_edition_enabled(KeywordVersion::V1800_2017), cfg!(feature = "edition-2017"));
        assert!(forced.is_edition_enabled(KeywordVersion::V1800_2023));
    }

    #[test]
    fn runtime_policy_constructors_and_feature_queries() {
        let p_2012 = EditionPolicy::min_edition(KeywordVersion::V1800_2012);
        assert!(!p_2012.is_edition_enabled(KeywordVersion::V1364_2005));
        assert!(!p_2012.is_edition_enabled(KeywordVersion::V1800_2005));
        assert!(!p_2012.is_edition_enabled(KeywordVersion::V1800_2009));
        assert_eq!(p_2012.is_edition_enabled(KeywordVersion::V1800_2012), cfg!(feature = "edition-2012"));
        assert_eq!(p_2012.is_edition_enabled(KeywordVersion::V1800_2017), cfg!(feature = "edition-2017"));
        assert!(p_2012.is_edition_enabled(KeywordVersion::V1800_2023));

        let p_2023 = EditionPolicy::sv2023_only();
        assert_eq!(p_2023.default_edition, KeywordVersion::V1800_2023);
        assert!(p_2023.is_edition_enabled(KeywordVersion::V1800_2023));
        assert!(!p_2023.is_edition_enabled(KeywordVersion::V1800_2017));
        assert!(p_2023.supports(KeywordVersion::V1800_2023, LrmFeature::SV2023_TRIPLE_QUOTED_STRINGS));
        assert!(p_2023.is_keyword(KeywordVersion::V1800_2023, "nettype"));
        assert!(!p_2023.is_keyword(KeywordVersion::V1800_2017, "nettype"));

        let p_no_triple = p_2023.disable_feature(LrmFeature::SV2023_TRIPLE_QUOTED_STRINGS);
        assert!(!p_no_triple.supports(KeywordVersion::V1800_2023, LrmFeature::SV2023_TRIPLE_QUOTED_STRINGS));
        assert!(p_no_triple.supports(KeywordVersion::V1800_2023, LrmFeature::SV2023_ARRAY_MAP));

        if cfg!(feature = "edition-2012") {
            let only_2012 = EditionPolicy::only(KeywordVersion::V1800_2012);
            assert!(only_2012.is_edition_enabled(KeywordVersion::V1800_2012));
            assert!(!only_2012.is_edition_enabled(KeywordVersion::V1800_2023));
            assert!(only_2012.supports(KeywordVersion::V1800_2012, LrmFeature::SV2012_INTERFACE_CLASSES));
            assert!(!only_2012.supports(KeywordVersion::V1800_2012, LrmFeature::SV2023_TRIPLE_QUOTED_STRINGS));
            assert!(only_2012.is_keyword(KeywordVersion::V1800_2012, "implements"));
        }

        if cfg!(feature = "edition-2005") {
            let all = EditionPolicy::all();
            assert!(!all.is_keyword(KeywordVersion::V1800_2005, "checker"));
            assert!(!all.is_keyword(KeywordVersion::V1800_2005, "nettype"));
            assert!(all.is_keyword(KeywordVersion::V1800_2005, "logic"));
            let no_2005 = all.disable(KeywordVersion::V1800_2005);
            assert!(!no_2005.is_edition_enabled(KeywordVersion::V1800_2005));
            assert!(!no_2005.is_keyword(KeywordVersion::V1800_2005, "logic"));
        }
    }
}
