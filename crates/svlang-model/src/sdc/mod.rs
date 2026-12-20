//! Pure-Rust Synopsys Design Constraints (SDC 2.1) parser and multi-mode
//! timing constraint model (`func`, `scan`, `mbist`, ...).
//!
//! # Architecture
//! - `tcl_lex`: Tcl command splitting, quoting/bracing/escaping tokenization,
//!   and nested target collection extraction (`get_ports`, `get_pins`, etc.).
//! - `parse`: Command-specific parsers (`create_clock`,
//!   `create_generated_clock`, `set_input_delay`, `set_output_delay`,
//!   `set_false_path`, `set_multicycle_path`, `set_max_delay`,
//!   `set_min_delay`, `set_clock_groups`).
//! - `json`: Deterministic RFC 8259 JSON export via [`dump_sdc_json`].
//!
//! Also provides Tcl wildcard matching ([`tcl_glob_match`]) and timing mode
//! inference from file paths ([`infer_sdc_mode_from_path`]).

mod json;
mod parse;
mod tcl_lex;

use std::fmt;

pub use json::dump_sdc_json;
pub(crate) use json::{append_json_str_array, format_f64_json};
pub use parse::{parse_sdc, parse_sdc_for_path};

/// Structured diagnostic returned by SDC 2.1 parsing.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SdcDiag {
    /// 1-based source line of the offending command.
    pub line: u32,
    /// Human-readable error message.
    pub message: String,
}

impl SdcDiag {
    /// Creates a new [`SdcDiag`].
    pub fn new(line: u32, message: impl Into<String>) -> Self {
        Self { line, message: message.into() }
    }
}

impl fmt::Display for SdcDiag {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "SDC line {}: {}", self.line, self.message)
    }
}

impl std::error::Error for SdcDiag {}

/// Parsed SDC primary or generated clock definition.
#[derive(Clone, Debug, PartialEq)]
pub struct SdcClock {
    /// Clock name (from `-name` or the first target when `-name` is omitted).
    pub name: String,
    /// Clock period in nanoseconds (derived from master clock for generated clocks if omitted).
    pub period_ns: f64,
    /// Optional `-waveform {rise fall}` edge list in nanoseconds.
    pub waveform: Vec<f64>,
    /// Target port/pin/net names or wildcard patterns.
    pub targets: Vec<String>,
    /// `true` for `create_generated_clock`, `false` for `create_clock`.
    pub is_generated: bool,
    /// `-source` target for generated clocks (empty for primary clocks).
    pub source_target: String,
    /// 1-based line in the SDC source where this clock was declared.
    pub source_line: u32,
}

/// Parsed SDC boundary input or output delay constraint.
#[derive(Clone, Debug, PartialEq)]
pub struct SdcIoDelay {
    /// `true` for `set_input_delay`, `false` for `set_output_delay`.
    pub is_input: bool,
    /// Reference clock name (`-clock`).
    pub clock_name: String,
    /// Boundary delay value in nanoseconds.
    pub delay_ns: f64,
    /// Target port names or wildcard patterns.
    pub targets: Vec<String>,
    /// 1-based line in the SDC source.
    pub source_line: u32,
}

/// Parsed SDC timing exception (`false_path`, `multicycle_path`, `clock_groups`, `max_delay`, `min_delay`).
#[derive(Clone, Debug, PartialEq)]
pub struct SdcException {
    /// Exception kind: `"false_path"`, `"multicycle_path"`, `"clock_groups"`, `"max_delay"`, or `"min_delay"`.
    pub kind: String,
    /// Source endpoints / clocks (`-from` or first `-group`).
    pub from: Vec<String>,
    /// Destination endpoints / clocks (`-to` or subsequent `-group`s).
    pub to: Vec<String>,
    /// Intermediate endpoints (`-through`).
    pub through: Vec<String>,
    /// Cycle multiplier for `"multicycle_path"` (`0` otherwise).
    pub multiplier: u32,
    /// Delay bound in nanoseconds for `"max_delay"` / `"min_delay"`.
    pub delay_ns: Option<f64>,
    /// `true` when `set_clock_groups -asynchronous` was specified.
    pub async_groups: bool,
    /// 1-based line in the SDC source.
    pub source_line: u32,
}

/// Mode-tagged collection of parsed SDC 2.1 timing constraints.
#[derive(Clone, Debug, PartialEq)]
pub struct SdcConstraints {
    /// Timing mode tag (e.g. `"func"`, `"scan"`, `"mbist"`, `"default"`).
    pub mode_name: String,
    /// Primary and generated clocks in declaration order.
    pub clocks: Vec<SdcClock>,
    /// Input and output boundary delays in declaration order.
    pub io_delays: Vec<SdcIoDelay>,
    /// Timing exceptions (`false_path`, `multicycle_path`, `clock_groups`, `max_delay`, `min_delay`).
    pub exceptions: Vec<SdcException>,
}

impl Default for SdcConstraints {
    fn default() -> Self {
        Self { mode_name: "default".to_string(), clocks: Vec::new(), io_delays: Vec::new(), exceptions: Vec::new() }
    }
}

/// Matches `text` against a Tcl-style wildcard pattern supporting `*` (zero or
/// more characters), `?` (any single character), and `\` character escapes.
pub fn tcl_glob_match(pattern: &str, text: &str) -> bool {
    let p: Vec<char> = pattern.chars().collect();
    let t: Vec<char> = text.chars().collect();
    #[derive(Clone, Copy)]
    enum Pat {
        Any,
        One,
        Lit(char),
    }
    let mut elems = Vec::with_capacity(p.len());
    let mut idx = 0usize;
    while idx < p.len() {
        match p[idx] {
            '\\' if idx + 1 < p.len() => {
                elems.push(Pat::Lit(p[idx + 1]));
                idx += 2;
            }
            '*' => {
                elems.push(Pat::Any);
                idx += 1;
            }
            '?' => {
                elems.push(Pat::One);
                idx += 1;
            }
            c => {
                elems.push(Pat::Lit(c));
                idx += 1;
            }
        }
    }

    let tlen = t.len();
    let mut prev = vec![false; tlen + 1];
    let mut curr = vec![false; tlen + 1];
    prev[0] = true;

    for &elem in &elems {
        curr.fill(false);
        match elem {
            Pat::Any => {
                let mut seen = false;
                for j in 0..=tlen {
                    if prev[j] {
                        seen = true;
                    }
                    curr[j] = seen;
                }
            }
            Pat::One => {
                for j in 0..tlen {
                    if prev[j] {
                        curr[j + 1] = true;
                    }
                }
            }
            Pat::Lit(c) => {
                for j in 0..tlen {
                    if prev[j] && t[j] == c {
                        curr[j + 1] = true;
                    }
                }
            }
        }
        std::mem::swap(&mut prev, &mut curr);
    }
    prev[tlen]
}

/// Infers a standard timing mode name (`"func"`, `"scan"`, `"mbist"`) from a
/// file path stem (e.g. `"constraints/mbist.sdc"` -> `"mbist"`,
/// `"top_scan.sdc"` -> `"scan"`, `"chip.func.sdc"` -> `"func"`), falling back
/// to `"default"` for unrecognised stems.
pub fn infer_sdc_mode_from_path(source_path: &str) -> String {
    let base = source_path.rsplit(['/', '\\']).next().unwrap_or(source_path);
    let stem = match base.rfind('.') {
        Some(dot) => &base[..dot],
        None => base,
    };
    let lower = stem.to_ascii_lowercase();
    for mode in ["func", "scan", "mbist"] {
        if lower == mode
            || lower.ends_with(&format!("_{mode}"))
            || lower.ends_with(&format!(".{mode}"))
            || lower.ends_with(&format!("-{mode}"))
        {
            return mode.to_string();
        }
    }
    "default".to_string()
}
