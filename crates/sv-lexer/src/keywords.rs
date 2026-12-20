//! IEEE 1364 and IEEE 1800-2023 Annex B reserved keyword tables.
//!
//! # Architecture & Invariants
//!
//! - [`KEYWORDS`] contains all 248 IEEE 1800-2023 reserved words in strictly
//!   ascending ASCII lexicographical order so [`is_keyword`] runs in
//!   `O(log n)` via binary search (enforced by unit test).
//! - Version-specific subsets (`1364-1995` through `1800-2023`) are queried
//!   through [`is_keyword_in`] to support `` `begin_keywords `` / `` `end_keywords ``
//!   filtering (IEEE 1800-2023 Clause 22.14). Older editions can be excluded at
//!   compile time via Cargo `edition-*` feature flags.

/// Every reserved keyword of IEEE 1800-2023 Annex B, sorted (for binary search).
pub const KEYWORDS: &[&str] = &[
    "accept_on",
    "alias",
    "always",
    "always_comb",
    "always_ff",
    "always_latch",
    "and",
    "assert",
    "assign",
    "assume",
    "automatic",
    "before",
    "begin",
    "bind",
    "bins",
    "binsof",
    "bit",
    "break",
    "buf",
    "bufif0",
    "bufif1",
    "byte",
    "case",
    "casex",
    "casez",
    "cell",
    "chandle",
    "checker",
    "class",
    "clocking",
    "cmos",
    "config",
    "const",
    "constraint",
    "context",
    "continue",
    "cover",
    "covergroup",
    "coverpoint",
    "cross",
    "deassign",
    "default",
    "defparam",
    "design",
    "disable",
    "dist",
    "do",
    "edge",
    "else",
    "end",
    "endcase",
    "endchecker",
    "endclass",
    "endclocking",
    "endconfig",
    "endfunction",
    "endgenerate",
    "endgroup",
    "endinterface",
    "endmodule",
    "endpackage",
    "endprimitive",
    "endprogram",
    "endproperty",
    "endsequence",
    "endspecify",
    "endtable",
    "endtask",
    "enum",
    "event",
    "eventually",
    "expect",
    "export",
    "extends",
    "extern",
    "final",
    "first_match",
    "for",
    "force",
    "foreach",
    "forever",
    "fork",
    "forkjoin",
    "function",
    "generate",
    "genvar",
    "global",
    "highz0",
    "highz1",
    "if",
    "iff",
    "ifnone",
    "ignore_bins",
    "illegal_bins",
    "implements",
    "implies",
    "import",
    "incdir",
    "include",
    "initial",
    "inout",
    "input",
    "inside",
    "instance",
    "int",
    "integer",
    "interconnect",
    "interface",
    "intersect",
    "join",
    "join_any",
    "join_none",
    "large",
    "let",
    "liblist",
    "library",
    "local",
    "localparam",
    "logic",
    "longint",
    "macromodule",
    "matches",
    "medium",
    "modport",
    "module",
    "nand",
    "negedge",
    "nettype",
    "new",
    "nexttime",
    "nmos",
    "nor",
    "noshowcancelled",
    "not",
    "notif0",
    "notif1",
    "null",
    "or",
    "output",
    "package",
    "packed",
    "parameter",
    "pmos",
    "posedge",
    "primitive",
    "priority",
    "program",
    "property",
    "protected",
    "pull0",
    "pull1",
    "pulldown",
    "pullup",
    "pulsestyle_ondetect",
    "pulsestyle_onevent",
    "pure",
    "rand",
    "randc",
    "randcase",
    "randsequence",
    "rcmos",
    "real",
    "realtime",
    "ref",
    "reg",
    "reject_on",
    "release",
    "repeat",
    "restrict",
    "return",
    "rnmos",
    "rpmos",
    "rtran",
    "rtranif0",
    "rtranif1",
    "s_always",
    "s_eventually",
    "s_nexttime",
    "s_until",
    "s_until_with",
    "scalared",
    "sequence",
    "shortint",
    "shortreal",
    "showcancelled",
    "signed",
    "small",
    "soft",
    "solve",
    "specify",
    "specparam",
    "static",
    "string",
    "strong",
    "strong0",
    "strong1",
    "struct",
    "super",
    "supply0",
    "supply1",
    "sync_accept_on",
    "sync_reject_on",
    "table",
    "tagged",
    "task",
    "this",
    "throughout",
    "time",
    "timeprecision",
    "timeunit",
    "tran",
    "tranif0",
    "tranif1",
    "tri",
    "tri0",
    "tri1",
    "triand",
    "trior",
    "trireg",
    "type",
    "typedef",
    "union",
    "unique",
    "unique0",
    "unsigned",
    "until",
    "until_with",
    "untyped",
    "use",
    "uwire",
    "var",
    "vectored",
    "virtual",
    "void",
    "wait",
    "wait_order",
    "wand",
    "weak",
    "weak0",
    "weak1",
    "while",
    "wildcard",
    "wire",
    "with",
    "within",
    "wor",
    "xnor",
    "xor",
];

/// True when `word` is a keyword of the full 1800-2023 set.
pub fn is_keyword(word: &str) -> bool {
    KEYWORDS.binary_search(&word).is_ok()
}

#[cfg(test)]
mod tests {
    #[test]
    fn sorted_for_binary_search() {
        assert!(super::KEYWORDS.windows(2).all(|w| w[0] < w[1]));
        assert_eq!(super::KEYWORDS.len(), 248);
    }
}

/// The keyword sets `` `begin_keywords `` can select (IEEE 1800-2023 Clause 22.14).
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub enum KeywordVersion {
    /// IEEE 1364-1995 (Verilog-1995).
    V1364_1995,
    /// IEEE 1364-2001.
    V1364_2001,
    /// IEEE 1364-2001 without the configuration keywords (`1364-2001-noconfig`).
    V1364_2001NoConfig,
    /// IEEE 1364-2005.
    V1364_2005,
    /// IEEE 1800-2005.
    V1800_2005,
    /// IEEE 1800-2009.
    V1800_2009,
    /// IEEE 1800-2012.
    V1800_2012,
    /// IEEE 1800-2017.
    V1800_2017,
    /// IEEE 1800-2023 (the default).
    V1800_2023,
}

impl KeywordVersion {
    /// Every IEEE 1364 / IEEE 1800 keyword version in table order.
    pub const ALL: [Self; 9] = [
        Self::V1364_1995,
        Self::V1364_2001,
        Self::V1364_2001NoConfig,
        Self::V1364_2005,
        Self::V1800_2005,
        Self::V1800_2009,
        Self::V1800_2012,
        Self::V1800_2017,
        Self::V1800_2023,
    ];

    /// Zero-based index into [`crate::EDITIONS`].
    pub const fn index(self) -> usize {
        match self {
            Self::V1364_1995 => 0,
            Self::V1364_2001 => 1,
            Self::V1364_2001NoConfig => 2,
            Self::V1364_2005 => 3,
            Self::V1800_2005 => 4,
            Self::V1800_2009 => 5,
            Self::V1800_2012 => 6,
            Self::V1800_2017 => 7,
            Self::V1800_2023 => 8,
        }
    }

    /// Single-bit mask identifying this edition inside [`crate::EditionPolicy`].
    pub const fn bit(self) -> u16 {
        1u16 << self.index()
    }

    /// Official IEEE 1800 Clause 22.14 version specifier string (without quotes).
    pub const fn specifier(self) -> &'static str {
        match self {
            Self::V1364_1995 => "1364-1995",
            Self::V1364_2001 => "1364-2001",
            Self::V1364_2001NoConfig => "1364-2001-noconfig",
            Self::V1364_2005 => "1364-2005",
            Self::V1800_2005 => "1800-2005",
            Self::V1800_2009 => "1800-2009",
            Self::V1800_2012 => "1800-2012",
            Self::V1800_2017 => "1800-2017",
            Self::V1800_2023 => "1800-2023",
        }
    }

    /// Static [`crate::EditionDescriptor`] for this version.
    pub const fn descriptor(self) -> &'static crate::EditionDescriptor {
        crate::edition_descriptor(self)
    }

    /// Parses the string of a `` `begin_keywords `` directive, without quotes.
    pub fn from_specifier(s: &str) -> Option<Self> {
        Some(match s {
            "1364-1995" => Self::V1364_1995,
            "1364-2001" => Self::V1364_2001,
            "1364-2001-noconfig" => Self::V1364_2001NoConfig,
            "1364-2005" => Self::V1364_2005,
            "1800-2005" => Self::V1800_2005,
            "1800-2009" => Self::V1800_2009,
            "1800-2012" => Self::V1800_2012,
            "1800-2017" => Self::V1800_2017,
            "1800-2023" => Self::V1800_2023,
            _ => return None,
        })
    }
}

impl std::fmt::Display for KeywordVersion {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(self.specifier())
    }
}

#[cfg(feature = "edition-1364")]
const V1995: &[&str] = &[
    "always",
    "and",
    "assign",
    "begin",
    "buf",
    "bufif0",
    "bufif1",
    "case",
    "casex",
    "casez",
    "cmos",
    "deassign",
    "default",
    "defparam",
    "disable",
    "edge",
    "else",
    "end",
    "endcase",
    "endfunction",
    "endmodule",
    "endprimitive",
    "endspecify",
    "endtable",
    "endtask",
    "event",
    "for",
    "force",
    "forever",
    "fork",
    "function",
    "highz0",
    "highz1",
    "if",
    "ifnone",
    "initial",
    "inout",
    "input",
    "integer",
    "join",
    "large",
    "macromodule",
    "medium",
    "module",
    "nand",
    "negedge",
    "nmos",
    "nor",
    "not",
    "notif0",
    "notif1",
    "or",
    "output",
    "parameter",
    "pmos",
    "posedge",
    "primitive",
    "pull0",
    "pull1",
    "pulldown",
    "pullup",
    "rcmos",
    "real",
    "realtime",
    "reg",
    "release",
    "repeat",
    "rnmos",
    "rpmos",
    "rtran",
    "rtranif0",
    "rtranif1",
    "scalared",
    "small",
    "specify",
    "specparam",
    "strong0",
    "strong1",
    "supply0",
    "supply1",
    "table",
    "task",
    "time",
    "tran",
    "tranif0",
    "tranif1",
    "tri",
    "tri0",
    "tri1",
    "triand",
    "trior",
    "trireg",
    "vectored",
    "wait",
    "wand",
    "weak0",
    "weak1",
    "while",
    "wire",
    "wor",
    "xnor",
    "xor",
];

#[cfg(feature = "edition-1364")]
const V2001_CONFIG: &[&str] =
    &["cell", "config", "design", "endconfig", "incdir", "include", "instance", "liblist", "library", "use"];

#[cfg(feature = "edition-1364")]
const V2001_REST: &[&str] = &[
    "automatic",
    "endgenerate",
    "generate",
    "genvar",
    "localparam",
    "noshowcancelled",
    "pulsestyle_ondetect",
    "pulsestyle_onevent",
    "showcancelled",
    "signed",
    "unsigned",
];

#[cfg(feature = "edition-2005")]
const V2009_NEW: &[&str] = &[
    "accept_on",
    "checker",
    "endchecker",
    "eventually",
    "global",
    "implies",
    "let",
    "nexttime",
    "reject_on",
    "restrict",
    "s_always",
    "s_eventually",
    "s_nexttime",
    "s_until",
    "s_until_with",
    "strong",
    "sync_accept_on",
    "sync_reject_on",
    "unique0",
    "until",
    "until_with",
    "untyped",
    "weak",
];

#[cfg(any(feature = "edition-2005", feature = "edition-2009"))]
const V2012_NEW: &[&str] = &["implements", "interconnect", "nettype", "soft"];

#[cfg(feature = "edition-1364")]
fn is_verilog_keyword(word: &str, with_config: bool, uwire: bool) -> bool {
    V1995.contains(&word)
        || V2001_REST.contains(&word)
        || (with_config && V2001_CONFIG.contains(&word))
        || (uwire && word == "uwire")
}

/// Whether `word` is a reserved keyword under `version`.
///
/// Editions disabled at compile time via Cargo `edition-*` features return `false`.
pub fn is_keyword_in(version: KeywordVersion, word: &str) -> bool {
    use KeywordVersion::*;
    match version {
        #[cfg(feature = "edition-1364")]
        V1364_1995 => V1995.contains(&word),
        #[cfg(feature = "edition-1364")]
        V1364_2001 => is_verilog_keyword(word, true, false),
        #[cfg(feature = "edition-1364")]
        V1364_2001NoConfig => is_verilog_keyword(word, false, false),
        #[cfg(feature = "edition-1364")]
        V1364_2005 => is_verilog_keyword(word, true, true),
        #[cfg(not(feature = "edition-1364"))]
        V1364_1995 | V1364_2001 | V1364_2001NoConfig | V1364_2005 => false,

        #[cfg(feature = "edition-2005")]
        V1800_2005 => is_keyword(word) && !V2009_NEW.contains(&word) && !V2012_NEW.contains(&word),
        #[cfg(not(feature = "edition-2005"))]
        V1800_2005 => false,

        #[cfg(feature = "edition-2009")]
        V1800_2009 => is_keyword(word) && !V2012_NEW.contains(&word),
        #[cfg(not(feature = "edition-2009"))]
        V1800_2009 => false,

        #[cfg(feature = "edition-2012")]
        V1800_2012 => is_keyword(word),
        #[cfg(not(feature = "edition-2012"))]
        V1800_2012 => false,

        #[cfg(feature = "edition-2017")]
        V1800_2017 => is_keyword(word),
        #[cfg(not(feature = "edition-2017"))]
        V1800_2017 => false,

        V1800_2023 => is_keyword(word),
    }
}
