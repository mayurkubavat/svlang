//! Pure-Rust multi-domain [`DesignGraph`] and OpenUSD-style layered
//! [`OverlayRegistry`] with full source provenance (`domain`, `mode`,
//! `source_file`, `line`, `target_path`).
//!
//! # Architecture
//! - `mod.rs`: [`EntityId`], [`LayerId`], [`CanonicalPath`],
//!   [`LayerPrecedence`], [`OverlayProvenance`], [`OverlayLayer`],
//!   [`OverlayValue`], [`OverlayOpinion`], [`ValueExplanation`], and
//!   [`OverlayRegistry`].
//! - `graph`: Multi-domain entity/edge graph ([`DesignGraph`],
//!   [`EntityKind`], [`EntityRecord`], [`EdgeRecord`]) and SystemVerilog
//!   elaboration ingestion.
//! - `ingest`: SystemRDL 2.0, IEEE 1685 IP-XACT XML, and multi-mode SDC 2.1
//!   overlay ingestion plus wildcard target matching.
//! - `json`: Deterministic RFC 8259 JSON export ([`DesignGraph::to_json`]).
//!
//! All internal tables use ordered maps (`BTreeMap`) so JSON serialization and
//! query iteration are 100% deterministic.

mod graph;
mod ingest;
mod json;

use std::collections::BTreeMap;
use std::fmt;

use crate::rdl::escape_json_str;
use crate::sdc::{append_json_str_array, format_f64_json};

pub use graph::{DesignGraph, EdgeRecord, EntityKind, EntityRecord};

/// Dense identifier for an entity stored in a [`DesignGraph`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct EntityId(pub u32);

/// Dense identifier for an overlay layer registered in an [`OverlayRegistry`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct LayerId(pub u32);

// ---- CanonicalPath ----------------------------------------------------------

/// Immutable canonical cross-domain hierarchical path always starting with `/`.
///
/// Dotted SystemVerilog hierarchical paths (`top.u_cpu.clk`) normalize
/// deterministically to `/top/u_cpu/clk`, while slash-form paths preserve any
/// trailing `.property` suffix.
#[derive(Clone, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct CanonicalPath(String);

impl Default for CanonicalPath {
    fn default() -> Self {
        Self::root()
    }
}

impl fmt::Display for CanonicalPath {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.0)
    }
}

fn hierarchy_portion(path: &str) -> &str {
    if path == "/" {
        return path;
    }
    let Some(last_slash) = path.rfind('/') else {
        return path;
    };
    let tail = &path[last_slash + 1..];
    match tail.find('.') {
        Some(rel_dot) => {
            let dot = last_slash + 1 + rel_dot;
            if dot == 1 && last_slash == 0 {
                "/"
            } else {
                &path[..dot]
            }
        }
        None => path,
    }
}

impl CanonicalPath {
    /// Returns the canonical root path `"/"`.
    pub fn root() -> Self {
        Self("/".to_string())
    }

    /// Parses and normalizes either a slash-separated path (`/top/u_cpu`,
    /// `top/u_cpu`) or a dotted hierarchical path (`top.u_cpu.clk`).
    pub fn parse(raw: &str) -> Self {
        let trimmed = raw.trim();
        if trimmed.is_empty() || trimmed == "/" || trimmed == "." {
            return Self::root();
        }
        let owned;
        let input = if trimmed.contains('\\') {
            owned = trimmed.replace('\\', "/");
            owned.as_str()
        } else {
            trimmed
        };
        let delim = if input.contains('/') { '/' } else { '.' };
        let mut out = String::with_capacity(input.len() + 2);
        for seg in input.split(delim) {
            if !seg.is_empty() && seg != "." {
                out.push('/');
                out.push_str(seg);
            }
        }
        if out.is_empty() {
            Self::root()
        } else {
            Self(out)
        }
    }

    /// Appends one or more child segments beneath this path.
    pub fn join_child(&self, name: &str) -> Self {
        let trimmed = name.trim();
        let base = hierarchy_portion(&self.0);
        if trimmed.is_empty() || trimmed == "/" || trimmed == "." {
            return Self(base.to_string());
        }
        let child = Self::parse(trimmed);
        if child.is_root() {
            return Self(base.to_string());
        }
        if base == "/" {
            return child;
        }
        Self(format!("{base}{}", child.0))
    }

    /// Returns the parent hierarchy path (`/` for `/` and top-level paths).
    pub fn parent(&self) -> Self {
        if self.is_root() {
            return Self::root();
        }
        let Some(last_slash) = self.0.rfind('/') else {
            return Self::root();
        };
        if let Some(rel_dot) = self.0[last_slash + 1..].find('.') {
            let dot = last_slash + 1 + rel_dot;
            return if dot == 1 && last_slash == 0 { Self::root() } else { Self(self.0[..dot].to_string()) };
        }
        if last_slash == 0 {
            Self::root()
        } else {
            Self(self.0[..last_slash].to_string())
        }
    }

    /// Returns the leaf hierarchy segment name (empty for root `/`).
    pub fn leaf_name(&self) -> &str {
        if self.is_root() {
            return "";
        }
        let tail = match self.0.rfind('/') {
            Some(idx) => &self.0[idx + 1..],
            None => self.0.as_str(),
        };
        match tail.find('.') {
            Some(dot) => &tail[..dot],
            None => tail,
        }
    }

    /// Returns `true` iff this path is `"/"`.
    pub fn is_root(&self) -> bool {
        self.0 == "/"
    }

    /// Returns the canonical slash-prefixed string slice.
    pub fn as_str(&self) -> &str {
        &self.0
    }

    /// Splits the hierarchy portion into individual non-empty segments.
    pub fn segments(&self) -> Vec<&str> {
        let hier = hierarchy_portion(&self.0);
        if hier == "/" {
            return Vec::new();
        }
        hier.split('/').filter(|s| !s.is_empty()).collect()
    }

    /// Matches this path against a glob pattern supporting `*` (single segment
    /// wildcard), `**` (zero or more segments), and `?` (single non-`/` char).
    pub fn matches_glob(&self, pattern: &str) -> bool {
        let pat: Vec<char> = pattern.chars().collect();
        let txt: Vec<char> = self.0.chars().collect();
        let plen = pat.len();
        let slen = txt.len();
        let stride = slen + 1;
        let mut dp = vec![false; (plen + 1) * stride];
        dp[0] = true;

        for pi in 0..plen {
            for si in 0..=slen {
                if !dp[pi * stride + si] {
                    continue;
                }
                if pat[pi] == '/' && pi + 3 == plen && pat[pi + 1] == '*' && pat[pi + 2] == '*' {
                    if si == slen {
                        dp[(pi + 3) * stride + si] = true;
                    }
                    if si < slen && txt[si] == '/' {
                        dp[(pi + 1) * stride + (si + 1)] = true;
                    }
                    continue;
                }
                if pat[pi] == '*' && pi + 1 < plen && pat[pi + 1] == '*' {
                    let is_dir_glob = (pi + 2 < plen && pat[pi + 2] == '/') && (pi == 0 || pat[pi - 1] == '/');
                    if is_dir_glob {
                        if si == 0 || txt[si - 1] == '/' {
                            dp[(pi + 3) * stride + si] = true;
                        }
                        if si < slen {
                            dp[pi * stride + (si + 1)] = true;
                        }
                    } else {
                        dp[(pi + 2) * stride + si] = true;
                        if si < slen {
                            dp[pi * stride + (si + 1)] = true;
                        }
                    }
                    continue;
                }
                if pat[pi] == '*' {
                    dp[(pi + 1) * stride + si] = true;
                    if si < slen && txt[si] != '/' {
                        dp[pi * stride + (si + 1)] = true;
                    }
                    continue;
                }
                if pat[pi] == '?' {
                    if si < slen && txt[si] != '/' {
                        dp[(pi + 1) * stride + (si + 1)] = true;
                    }
                    continue;
                }
                if si < slen && txt[si] == pat[pi] {
                    dp[(pi + 1) * stride + (si + 1)] = true;
                }
            }
        }
        dp[plen * stride + slen]
    }
}

// ---- Overlay Registry & Provenance ------------------------------------------

/// Composition precedence tier (higher value overrides lower value).
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub enum LayerPrecedence {
    /// Base structural/functional defaults (e.g., SV elaboration, RDL/IP-XACT maps).
    FunctionalDefault = 0,
    /// IP-level sublayer overrides.
    IpSublayer = 1,
    /// SoC integration sublayer overrides.
    SocSublayer = 2,
    /// Mode-specific overlays (e.g., `sdc.clock:func`, `sdc.clock:scan`, `sdc.clock:mbist`).
    ModeOverlay = 3,
    /// Interactive / user what-if overrides (strongest tier).
    WhatIfOverride = 4,
}

impl LayerPrecedence {
    /// Canonical lowercase string label.
    pub fn as_str(self) -> &'static str {
        match self {
            LayerPrecedence::FunctionalDefault => "functional_default",
            LayerPrecedence::IpSublayer => "ip_sublayer",
            LayerPrecedence::SocSublayer => "soc_sublayer",
            LayerPrecedence::ModeOverlay => "mode_overlay",
            LayerPrecedence::WhatIfOverride => "what_if_override",
        }
    }
}

/// Source provenance metadata attached to every overlay opinion.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct OverlayProvenance {
    /// Originating domain (`"sv"`, `"rdl"`, `"ipxact"`, `"sdc"`, ...).
    pub domain: String,
    /// Timing/analysis mode (`"default"`, `"func"`, `"scan"`, `"mbist"`, ...).
    pub mode: String,
    /// Source file path or URI.
    pub source_file: String,
    /// 1-based line number in `source_file` (`0` if unspecified).
    pub line: u32,
    /// Canonical target entity path (e.g. `"/top/clk"`, `"/uart_csr/CTRL/enable"`).
    pub target_path: String,
}

/// Registered overlay layer in the composition stack.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct OverlayLayer {
    /// Dense layer ID.
    pub id: LayerId,
    /// Human-readable layer name.
    pub name: String,
    /// Domain that authored this layer (`"sv"`, `"rdl"`, `"ipxact"`, `"sdc"`, ...).
    pub domain: String,
    /// Mode tag (`"default"`, `"func"`, `"scan"`, `"mbist"`, ...).
    pub mode: String,
    /// Composition strength tier.
    pub precedence: LayerPrecedence,
    /// Source file path or URI.
    pub source_file: String,
}

/// Typed scalar or string-list overlay property value.
#[derive(Clone, Debug, PartialEq)]
pub enum OverlayValue {
    /// Boolean value.
    Bool(bool),
    /// Signed 64-bit integer.
    Int(i64),
    /// Unsigned 64-bit integer.
    Uint(u64),
    /// Floating-point value.
    Float(f64),
    /// UTF-8 string value.
    Str(String),
    /// List of UTF-8 strings.
    StrList(Vec<String>),
}

impl OverlayValue {
    /// Extracts a `bool` if this value is [`OverlayValue::Bool`].
    pub fn as_bool(&self) -> Option<bool> {
        match *self {
            OverlayValue::Bool(v) => Some(v),
            _ => None,
        }
    }

    /// Extracts an `i64` if this value is [`OverlayValue::Int`].
    pub fn as_i64(&self) -> Option<i64> {
        match *self {
            OverlayValue::Int(v) => Some(v),
            _ => None,
        }
    }

    /// Extracts a `u64` if this value is [`OverlayValue::Uint`].
    pub fn as_u64(&self) -> Option<u64> {
        match *self {
            OverlayValue::Uint(v) => Some(v),
            _ => None,
        }
    }

    /// Extracts an `f64` if this value is [`OverlayValue::Float`].
    pub fn as_f64(&self) -> Option<f64> {
        match *self {
            OverlayValue::Float(v) => Some(v),
            _ => None,
        }
    }

    /// Extracts a `&str` if this value is [`OverlayValue::Str`].
    pub fn as_str(&self) -> Option<&str> {
        match self {
            OverlayValue::Str(v) => Some(v.as_str()),
            _ => None,
        }
    }

    /// Extracts a `&[String]` if this value is [`OverlayValue::StrList`].
    pub fn as_str_list(&self) -> Option<&[String]> {
        match self {
            OverlayValue::StrList(v) => Some(v.as_slice()),
            _ => None,
        }
    }

    /// Serializes this value into deterministic RFC 8259 JSON.
    pub fn to_json(&self) -> String {
        let mut out = String::new();
        self.write_json(&mut out);
        out
    }

    pub(super) fn write_json(&self, out: &mut String) {
        use std::fmt::Write as _;
        match self {
            OverlayValue::Bool(v) => out.push_str(if *v { "true" } else { "false" }),
            OverlayValue::Int(v) => {
                let _ = write!(out, "{v}");
            }
            OverlayValue::Uint(v) => {
                let _ = write!(out, "{v}");
            }
            OverlayValue::Float(v) => format_f64_json(*v, out),
            OverlayValue::Str(v) => escape_json_str(v, out),
            OverlayValue::StrList(items) => append_json_str_array(items, out),
        }
    }
}

/// Single opinion contributed by one layer on an `(entity, schema, property)` slot.
#[derive(Clone, Debug, PartialEq)]
pub struct OverlayOpinion {
    /// Originating layer ID.
    pub layer_id: LayerId,
    /// Originating layer name.
    pub layer_name: String,
    /// Composition strength tier.
    pub precedence: LayerPrecedence,
    /// Typed property value.
    pub value: OverlayValue,
    /// Source provenance (`domain`, `mode`, `source_file`, `line`, `target_path`).
    pub provenance: OverlayProvenance,
    /// Optional human-readable annotation.
    pub note: String,
}

impl OverlayOpinion {
    pub(super) fn strength_key(&self) -> (u8, u32) {
        (self.precedence as u8, self.layer_id.0)
    }

    pub(super) fn write_json(&self, out: &mut String) {
        use std::fmt::Write as _;
        let _ = write!(out, "{{\"layer_id\":{},\"layer_name\":", self.layer_id.0);
        escape_json_str(&self.layer_name, out);
        out.push_str(",\"precedence\":");
        escape_json_str(self.precedence.as_str(), out);
        out.push_str(",\"value\":");
        self.value.write_json(out);
        out.push_str(",\"provenance\":{\"domain\":");
        escape_json_str(&self.provenance.domain, out);
        out.push_str(",\"mode\":");
        escape_json_str(&self.provenance.mode, out);
        out.push_str(",\"source_file\":");
        escape_json_str(&self.provenance.source_file, out);
        let _ = write!(out, ",\"line\":{},\"target_path\":", self.provenance.line);
        escape_json_str(&self.provenance.target_path, out);
        out.push_str("},\"note\":");
        escape_json_str(&self.note, out);
        out.push('}');
    }
}

/// Provenance explanation reporting the winning opinion and every shadowed lower-precedence opinion.
#[derive(Clone, Debug, PartialEq)]
pub struct ValueExplanation {
    /// Target entity ID.
    pub entity: EntityId,
    /// Schema name (e.g. `"rdl.field"`, `"sdc.clock:func"`).
    pub schema: String,
    /// Property name (e.g. `"reset"`, `"period_ns"`).
    pub property: String,
    /// Winning opinion (`None` if no opinion exists on this slot).
    pub winner: Option<OverlayOpinion>,
    /// All shadowed opinions in descending strength order.
    pub shadowed: Vec<OverlayOpinion>,
}

/// Layered multi-schema overlay store attached to [`DesignGraph`] entities.
#[derive(Clone, Debug, Default)]
pub struct OverlayRegistry {
    layers: Vec<OverlayLayer>,
    // EntityId -> schema -> property -> opinions (BTreeMap ensures deterministic ordering).
    pub(super) opinions: BTreeMap<EntityId, BTreeMap<String, BTreeMap<String, Vec<OverlayOpinion>>>>,
}

impl OverlayRegistry {
    /// Registers a new overlay layer and returns its dense [`LayerId`].
    pub fn add_layer(
        &mut self,
        name: impl Into<String>,
        domain: impl Into<String>,
        mode: impl Into<String>,
        precedence: LayerPrecedence,
        source_file: impl Into<String>,
    ) -> LayerId {
        let id = LayerId(self.layers.len() as u32);
        self.layers.push(OverlayLayer {
            id,
            name: name.into(),
            domain: domain.into(),
            mode: mode.into(),
            precedence,
            source_file: source_file.into(),
        });
        id
    }

    /// Number of registered overlay layers.
    pub fn layer_count(&self) -> usize {
        self.layers.len()
    }

    /// Layer descriptor for `layer_id`.
    pub fn get_layer(&self, layer_id: LayerId) -> Option<&OverlayLayer> {
        self.layers.get(layer_id.0 as usize)
    }

    /// All registered layers in [`LayerId`] order.
    pub fn layers(&self) -> &[OverlayLayer] {
        &self.layers
    }

    /// Applies an opinion from `layer_id` onto `(entity, schema, property)`.
    #[allow(clippy::too_many_arguments)]
    pub fn apply_opinion(
        &mut self,
        layer_id: LayerId,
        entity: EntityId,
        target_path: impl Into<String>,
        schema: &str,
        property: &str,
        value: OverlayValue,
        line: u32,
        note: impl Into<String>,
    ) {
        let Some(layer) = self.layers.get(layer_id.0 as usize).cloned() else {
            return;
        };
        if schema.is_empty() || property.is_empty() {
            return;
        }
        let opinion = OverlayOpinion {
            layer_id,
            layer_name: layer.name,
            precedence: layer.precedence,
            value,
            provenance: OverlayProvenance {
                domain: layer.domain,
                mode: layer.mode,
                source_file: layer.source_file,
                line,
                target_path: target_path.into(),
            },
            note: note.into(),
        };
        let slot = self
            .opinions
            .entry(entity)
            .or_default()
            .entry(schema.to_string())
            .or_default()
            .entry(property.to_string())
            .or_default();
        if let Some(existing) = slot.iter_mut().find(|o| o.layer_id == layer_id) {
            *existing = opinion;
        } else {
            slot.push(opinion);
        }
    }

    /// Returns `true` iff `entity` has at least one opinion under `schema`.
    pub fn has_schema(&self, entity: EntityId, schema: &str) -> bool {
        self.opinions.get(&entity).is_some_and(|schemas| schemas.contains_key(schema))
    }

    /// Resolves the strongest opinion for `(entity, schema, property)`.
    pub fn get_opinion(&self, entity: EntityId, schema: &str, property: &str) -> Option<&OverlayOpinion> {
        let ops = self.opinions.get(&entity)?.get(schema)?.get(property)?;
        ops.iter().max_by_key(|o| o.strength_key())
    }

    /// Resolves the strongest opinion value for `(entity, schema, property)`.
    pub fn get_value(&self, entity: EntityId, schema: &str, property: &str) -> Option<&OverlayValue> {
        self.get_opinion(entity, schema, property).map(|o| &o.value)
    }

    /// Resolves the winning opinion and all shadowed opinions in descending strength order.
    pub fn explain_value_source(&self, entity: EntityId, schema: &str, property: &str) -> ValueExplanation {
        let mut exp = ValueExplanation {
            entity,
            schema: schema.to_string(),
            property: property.to_string(),
            winner: None,
            shadowed: Vec::new(),
        };
        let Some(ops) = self.opinions.get(&entity).and_then(|s| s.get(schema)).and_then(|p| p.get(property)) else {
            return exp;
        };
        if ops.is_empty() {
            return exp;
        }
        let mut ranked = ops.clone();
        ranked.sort_by_key(|a| std::cmp::Reverse(a.strength_key()));
        exp.winner = Some(ranked.remove(0));
        exp.shadowed = ranked;
        exp
    }

    /// Returns all applied schema names for `entity` in deterministic lexicographical order.
    pub fn schemas_for_entity(&self, entity: EntityId) -> Vec<String> {
        self.opinions.get(&entity).map(|s| s.keys().cloned().collect()).unwrap_or_default()
    }

    /// Collects all winning opinions matching `domain` in deterministic `(entity, schema, property)` order.
    pub fn opinions_for_domain(&self, domain: &str) -> Vec<(EntityId, String, String, OverlayOpinion)> {
        let mut out = Vec::new();
        for (&ent, schemas) in &self.opinions {
            for (schema, props) in schemas {
                for (prop, ops) in props {
                    if let Some(best) = ops.iter().max_by_key(|o| o.strength_key()) {
                        if best.provenance.domain == domain {
                            out.push((ent, schema.clone(), prop.clone(), best.clone()));
                        }
                    }
                }
            }
        }
        out
    }

    /// Collects all winning opinions matching `mode` in deterministic `(entity, schema, property)` order.
    pub fn opinions_for_mode(&self, mode: &str) -> Vec<(EntityId, String, String, OverlayOpinion)> {
        let mut out = Vec::new();
        for (&ent, schemas) in &self.opinions {
            for (schema, props) in schemas {
                for (prop, ops) in props {
                    if let Some(best) = ops.iter().max_by_key(|o| o.strength_key()) {
                        if best.provenance.mode == mode {
                            out.push((ent, schema.clone(), prop.clone(), best.clone()));
                        }
                    }
                }
            }
        }
        out
    }

    /// Emits deterministic RFC 8259 JSON of all resolved schemas/properties for `entity`.
    pub fn dump_entity_overlays_json(&self, entity: EntityId) -> String {
        use std::fmt::Write as _;
        let mut out = String::with_capacity(256);
        let _ = write!(out, "{{\"entity\":{},\"schemas\":{{", entity.0);
        if let Some(schemas) = self.opinions.get(&entity) {
            for (si, (schema_name, props)) in schemas.iter().enumerate() {
                if si > 0 {
                    out.push(',');
                }
                escape_json_str(schema_name, &mut out);
                out.push_str(":{");
                let mut first_prop = true;
                for (prop_name, ops) in props {
                    let Some(best) = ops.iter().max_by_key(|o| o.strength_key()) else {
                        continue;
                    };
                    if !first_prop {
                        out.push(',');
                    }
                    first_prop = false;
                    escape_json_str(prop_name, &mut out);
                    out.push(':');
                    best.value.write_json(&mut out);
                }
                out.push('}');
            }
        }
        out.push_str("}}");
        out
    }

    /// Emits deterministic RFC 8259 JSON for a [`ValueExplanation`].
    pub fn dump_explanation_json(exp: &ValueExplanation) -> String {
        use std::fmt::Write as _;
        let mut out = String::with_capacity(256);
        let _ = write!(out, "{{\"entity\":{},\"schema\":", exp.entity.0);
        escape_json_str(&exp.schema, &mut out);
        out.push_str(",\"property\":");
        escape_json_str(&exp.property, &mut out);
        out.push_str(",\"winner\":");
        match &exp.winner {
            Some(w) => w.write_json(&mut out),
            None => out.push_str("null"),
        }
        out.push_str(",\"shadowed\":[");
        for (i, s) in exp.shadowed.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            s.write_json(&mut out);
        }
        out.push_str("]}");
        out
    }
}
