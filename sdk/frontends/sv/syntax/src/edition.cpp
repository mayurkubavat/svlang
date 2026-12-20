/// @file
/// @brief IEEE 1364/1800 language edition and feature-gate policy tables.
///
/// Invariant: maps every `LrmFeature` to its introducing IEEE edition and stable display name.

#include "sv/syntax/edition.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <string_view>

namespace sv::syntax {

namespace {

template <size_t N>
consteval bool IsStrictlySorted(const std::array<std::string_view, N>& arr) noexcept {
  for (size_t i = 1; i < N; ++i) {
    if (!(arr[i - 1] < arr[i])) {
      return false;
    }
  }
  return true;
}

template <size_t N>
[[nodiscard]] bool ContainsSorted(const std::array<std::string_view, N>& arr,
                                  std::string_view word) noexcept {
  return std::ranges::binary_search(arr, word);
}

// IEEE 1364-1995 reserved keywords (102 words, strictly sorted).
constexpr std::array<std::string_view, 102> kKeywords1364_1995 = {
    "always",       "and",        "assign",   "begin",    "buf",       "bufif0",      "bufif1",
    "case",         "casex",      "casez",    "cmos",     "deassign",  "default",     "defparam",
    "disable",      "edge",       "else",     "end",      "endcase",   "endfunction", "endmodule",
    "endprimitive", "endspecify", "endtable", "endtask",  "event",     "for",         "force",
    "forever",      "fork",       "function", "highz0",   "highz1",    "if",          "ifnone",
    "initial",      "inout",      "input",    "integer",  "join",      "large",       "macromodule",
    "medium",       "module",     "nand",     "negedge",  "nmos",      "nor",         "not",
    "notif0",       "notif1",     "or",       "output",   "parameter", "pmos",        "posedge",
    "primitive",    "pull0",      "pull1",    "pulldown", "pullup",    "rcmos",       "real",
    "realtime",     "reg",        "release",  "repeat",   "rnmos",     "rpmos",       "rtran",
    "rtranif0",     "rtranif1",   "scalared", "small",    "specify",   "specparam",   "strong0",
    "strong1",      "supply0",    "supply1",  "table",    "task",      "time",        "tran",
    "tranif0",      "tranif1",    "tri",      "tri0",     "tri1",      "triand",      "trior",
    "trireg",       "vectored",   "wait",     "wand",     "weak0",     "weak1",       "while",
    "wire",         "wor",        "xnor",     "xor",
};
static_assert(IsStrictlySorted(kKeywords1364_1995));

// IEEE 1364-2001 non-config additions (11 words, strictly sorted).
constexpr std::array<std::string_view, 11> kKeywords1364_2001Rest = {
    "automatic",       "endgenerate",         "generate",           "genvar",        "localparam",
    "noshowcancelled", "pulsestyle_ondetect", "pulsestyle_onevent", "showcancelled", "signed",
    "unsigned",
};
static_assert(IsStrictlySorted(kKeywords1364_2001Rest));

// IEEE 1364-2001 config additions (10 words, strictly sorted).
constexpr std::array<std::string_view, 10> kKeywords1364_2001Config = {
    "cell",    "config",   "design",  "endconfig", "incdir",
    "include", "instance", "liblist", "library",   "use",
};
static_assert(IsStrictlySorted(kKeywords1364_2001Config));

// IEEE 1800-2005 SystemVerilog additions (97 words, strictly sorted).
constexpr std::array<std::string_view, 97> kKeywords1800_2005 = {
    "alias",         "always_comb", "always_ff",   "always_latch", "assert",       "assume",
    "before",        "bind",        "bins",        "binsof",       "bit",          "break",
    "byte",          "chandle",     "class",       "clocking",     "const",        "constraint",
    "context",       "continue",    "cover",       "covergroup",   "coverpoint",   "cross",
    "dist",          "do",          "endclass",    "endclocking",  "endgroup",     "endinterface",
    "endpackage",    "endprogram",  "endproperty", "endsequence",  "enum",         "expect",
    "export",        "extends",     "extern",      "final",        "first_match",  "foreach",
    "forkjoin",      "iff",         "ignore_bins", "illegal_bins", "import",       "inside",
    "int",           "interface",   "intersect",   "join_any",     "join_none",    "local",
    "logic",         "longint",     "matches",     "modport",      "new",          "null",
    "package",       "packed",      "priority",    "program",      "property",     "protected",
    "pure",          "rand",        "randc",       "randcase",     "randsequence", "ref",
    "return",        "sequence",    "shortint",    "shortreal",    "solve",        "static",
    "string",        "struct",      "super",       "tagged",       "this",         "throughout",
    "timeprecision", "timeunit",    "type",        "typedef",      "union",        "unique",
    "var",           "virtual",     "void",        "wait_order",   "wildcard",     "with",
    "within",
};
static_assert(IsStrictlySorted(kKeywords1800_2005));

// IEEE 1800-2009 additions (23 words, strictly sorted).
constexpr std::array<std::string_view, 23> kKeywords1800_2009 = {
    "accept_on",  "checker",  "endchecker",   "eventually", "global",         "implies",
    "let",        "nexttime", "reject_on",    "restrict",   "s_always",       "s_eventually",
    "s_nexttime", "s_until",  "s_until_with", "strong",     "sync_accept_on", "sync_reject_on",
    "unique0",    "until",    "until_with",   "untyped",    "weak",
};
static_assert(IsStrictlySorted(kKeywords1800_2009));

// IEEE 1800-2012 additions (4 words, strictly sorted).
constexpr std::array<std::string_view, 4> kKeywords1800_2012 = {
    "implements",
    "interconnect",
    "nettype",
    "soft",
};
static_assert(IsStrictlySorted(kKeywords1800_2012));

constexpr KeywordGroupMask kKwMask1995 = Bit(KeywordGroup::kV1364_1995);
constexpr KeywordGroupMask kKwMask2001NoCfg =
    static_cast<KeywordGroupMask>(kKwMask1995 | Bit(KeywordGroup::kV1364_2001Rest));
constexpr KeywordGroupMask kKwMask2001 =
    static_cast<KeywordGroupMask>(kKwMask2001NoCfg | Bit(KeywordGroup::kV1364_2001Config));
constexpr KeywordGroupMask kKwMask1364_2005 =
    static_cast<KeywordGroupMask>(kKwMask2001 | Bit(KeywordGroup::kV1364_2005Uwire));
constexpr KeywordGroupMask kKwMaskSv2005 =
    static_cast<KeywordGroupMask>(kKwMask1364_2005 | Bit(KeywordGroup::kSv1800_2005));
constexpr KeywordGroupMask kKwMaskSv2009 =
    static_cast<KeywordGroupMask>(kKwMaskSv2005 | Bit(KeywordGroup::kSv1800_2009));
constexpr KeywordGroupMask kKwMaskSv2012 =
    static_cast<KeywordGroupMask>(kKwMaskSv2009 | Bit(KeywordGroup::kSv1800_2012));

constexpr LrmFeatureMask kFeatSv2005 =
    FeatureBit(LrmFeature::kSv2005Core) | FeatureBit(LrmFeature::kSv2005NetAlias) |
    FeatureBit(LrmFeature::kSv2005ExternDesignElem) | FeatureBit(LrmFeature::kSv2005Defparam);

constexpr LrmFeatureMask kFeatSv2009 =
    kFeatSv2005 | FeatureBit(LrmFeature::kSv2009Checker) | FeatureBit(LrmFeature::kSv2009Let) |
    FeatureBit(LrmFeature::kSv2009Unique0) | FeatureBit(LrmFeature::kSv2009GlobalClocking) |
    FeatureBit(LrmFeature::kSv2009DefaultDisableIff) |
    FeatureBit(LrmFeature::kSv2009PackageExport) | FeatureBit(LrmFeature::kSv2009SvaLtl) |
    FeatureBit(LrmFeature::kSv2009InferredClockDisable);

constexpr LrmFeatureMask kFeatSv2012 = kFeatSv2009 | FeatureBit(LrmFeature::kSv2012InterfaceClass) |
                                       FeatureBit(LrmFeature::kSv2012NettypeInterconnect) |
                                       FeatureBit(LrmFeature::kSv2012SoftUniqueConstraints) |
                                       FeatureBit(LrmFeature::kSv2012DeferredFinalAssert);

constexpr LrmFeatureMask kFeatSv2017 = kFeatSv2012 | FeatureBit(LrmFeature::kSv2017Clarifications);

constexpr LrmFeatureMask kFeatSv2023 =
    kFeatSv2017 | FeatureBit(LrmFeature::kSv2023TripleQuoteStrings) |
    FeatureBit(LrmFeature::kSv2023OverrideSpecifiers) |
    FeatureBit(LrmFeature::kSv2023DefaultCtorForwarding) |
    FeatureBit(LrmFeature::kSv2023IfdefBoolExpr) | FeatureBit(LrmFeature::kSv2023WeakReference) |
    FeatureBit(LrmFeature::kSv2023ArrayMap) | FeatureBit(LrmFeature::kSv2023RestrictedTypeParams) |
    FeatureBit(LrmFeature::kSv2023SoftPackedUnion) | FeatureBit(LrmFeature::kSv2023DistDefault) |
    FeatureBit(LrmFeature::kSv2023CovergroupExtends) |
    FeatureBit(LrmFeature::kSv2023TypeOperatorExpr);

constexpr std::array<EditionDescriptor, 9> kEditionDescriptors = {{
    EditionDescriptor{
        .edition = LrmEdition::kVerilog1995,
        .floor_bucket = 1364,
        .canonical_name = "IEEE 1364-1995",
        .specifier = "1364-1995",
        .keyword_groups = kKwMask1995,
        .features = FeatureBit(LrmFeature::kSv2005Defparam),
        .deprecated_features = 0,
    },
    EditionDescriptor{
        .edition = LrmEdition::kVerilog2001,
        .floor_bucket = 1364,
        .canonical_name = "IEEE 1364-2001",
        .specifier = "1364-2001",
        .keyword_groups = kKwMask2001,
        .features = FeatureBit(LrmFeature::kSv2005Defparam),
        .deprecated_features = FeatureBit(LrmFeature::kSv2005Defparam),
    },
    EditionDescriptor{
        .edition = LrmEdition::kVerilog2001NoConfig,
        .floor_bucket = 1364,
        .canonical_name = "IEEE 1364-2001-noconfig",
        .specifier = "1364-2001-noconfig",
        .keyword_groups = kKwMask2001NoCfg,
        .features = FeatureBit(LrmFeature::kSv2005Defparam),
        .deprecated_features = FeatureBit(LrmFeature::kSv2005Defparam),
    },
    EditionDescriptor{
        .edition = LrmEdition::kVerilog2005,
        .floor_bucket = 1364,
        .canonical_name = "IEEE 1364-2005",
        .specifier = "1364-2005",
        .keyword_groups = kKwMask1364_2005,
        .features = FeatureBit(LrmFeature::kSv2005Defparam),
        .deprecated_features = FeatureBit(LrmFeature::kSv2005Defparam),
    },
    EditionDescriptor{
        .edition = LrmEdition::kSv2005,
        .floor_bucket = 2005,
        .canonical_name = "IEEE 1800-2005",
        .specifier = "1800-2005",
        .keyword_groups = kKwMaskSv2005,
        .features = kFeatSv2005,
        .deprecated_features = FeatureBit(LrmFeature::kSv2005Defparam),
    },
    EditionDescriptor{
        .edition = LrmEdition::kSv2009,
        .floor_bucket = 2009,
        .canonical_name = "IEEE 1800-2009",
        .specifier = "1800-2009",
        .keyword_groups = kKwMaskSv2009,
        .features = kFeatSv2009,
        .deprecated_features = FeatureBit(LrmFeature::kSv2005Defparam),
    },
    EditionDescriptor{
        .edition = LrmEdition::kSv2012,
        .floor_bucket = 2012,
        .canonical_name = "IEEE 1800-2012",
        .specifier = "1800-2012",
        .keyword_groups = kKwMaskSv2012,
        .features = kFeatSv2012,
        .deprecated_features = FeatureBit(LrmFeature::kSv2005Defparam),
    },
    EditionDescriptor{
        .edition = LrmEdition::kSv2017,
        .floor_bucket = 2017,
        .canonical_name = "IEEE 1800-2017",
        .specifier = "1800-2017",
        .keyword_groups = kKwMaskSv2012,
        .features = kFeatSv2017,
        .deprecated_features = FeatureBit(LrmFeature::kSv2005Defparam),
    },
    EditionDescriptor{
        .edition = LrmEdition::kSv2023,
        .floor_bucket = 2023,
        .canonical_name = "IEEE 1800-2023",
        .specifier = "1800-2023",
        .keyword_groups = kKwMaskSv2012,
        .features = kFeatSv2023,
        .deprecated_features = FeatureBit(LrmFeature::kSv2005Defparam),
    },
}};

}  // namespace

const EditionDescriptor& GetEditionDescriptor(LrmEdition edition) noexcept {
  const uint8_t ord = LrmEditionOrdinal(edition);
  if (ord < kEditionDescriptors.size()) {
    return kEditionDescriptors[ord];
  }
  return kEditionDescriptors.back();
}

KeywordGroup KeywordGroupOfWord(std::string_view word) noexcept {
  if (word == "uwire") {
    return KeywordGroup::kV1364_2005Uwire;
  }
  if (ContainsSorted(kKeywords1364_1995, word)) {
    return KeywordGroup::kV1364_1995;
  }
  if (ContainsSorted(kKeywords1364_2001Rest, word)) {
    return KeywordGroup::kV1364_2001Rest;
  }
  if (ContainsSorted(kKeywords1364_2001Config, word)) {
    return KeywordGroup::kV1364_2001Config;
  }
  if (ContainsSorted(kKeywords1800_2005, word)) {
    return KeywordGroup::kSv1800_2005;
  }
  if (ContainsSorted(kKeywords1800_2009, word)) {
    return KeywordGroup::kSv1800_2009;
  }
  if (ContainsSorted(kKeywords1800_2012, word)) {
    return KeywordGroup::kSv1800_2012;
  }
  return KeywordGroup::kNone;
}

bool IsKeywordInEdition(LrmEdition edition, std::string_view word) noexcept {
  const KeywordGroup grp = KeywordGroupOfWord(word);
  if (grp == KeywordGroup::kNone) {
    return false;
  }
  return (GetEditionDescriptor(edition).keyword_groups & Bit(grp)) != 0u;
}

}  // namespace sv::syntax
