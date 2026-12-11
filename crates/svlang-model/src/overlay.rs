//! Pure-Rust multi-domain [`DesignGraph`] and OpenUSD-style layered
//! [`OverlayRegistry`] with full source provenance (`domain`, `mode`,
//! `source_file`, `line`, `target_path`).
//!
//! Unifies:
//! - Elaborated SystemVerilog hierarchy & symbols ([`svlang::ElaboratedDesign`])
//! - SystemRDL 2.0 and IEEE 1685 IP-XACT register/field maps (`rdl.addrmap`,
//!   `rdl.reg`, `rdl.field`)
//! - Multi-mode SDC 2.1 timing overlays (`sdc.clock:<mode>`,
//!   `sdc.io_delay:<mode>`, `sdc.exception:<mode>` for `func`, `scan`, `mbist`,
//!   etc.)
//!
//! All internal tables use ordered maps (`BTreeMap`) so JSON serialization and
//! query iteration are 100% deterministic.

use std::collections::{BTreeMap, BTreeSet};
use std::fmt;

use svlang::{ElaboratedDesign, InstanceId, SymbolKind};

use crate::rdl::{
    escape_json_str, parse_ipxact_xml_with_lines, parse_system_rdl_with_lines, validate_rdl_addrmap, RdlAddrMap,
    RdlDiag, RdlLineMap,
};
use crate::sdc::{
    append_json_str_array, format_f64_json, parse_sdc, parse_sdc_for_path, tcl_glob_match, SdcConstraints, SdcDiag,
};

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
                // Trailing `/**` matches empty suffix at end-of-path or `/...`.
                if pat[pi] == '/' && pi + 3 == plen && pat[pi + 1] == '*' && pat[pi + 2] == '*' {
                    if si == slen {
                        dp[(pi + 3) * stride + si] = true;
                    }
                    if si < slen && txt[si] == '/' {
                        dp[(pi + 1) * stride + (si + 1)] = true;
                    }
                    continue;
                }
                // Double-star `**`: crosses `/` boundaries.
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
                // Single-star `*`: zero or more non-`/` characters.
                if pat[pi] == '*' {
                    dp[(pi + 1) * stride + si] = true;
                    if si < slen && txt[si] != '/' {
                        dp[pi * stride + (si + 1)] = true;
                    }
                    continue;
                }
                // `?`: single non-`/` character.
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

    fn write_json(&self, out: &mut String) {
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
    fn strength_key(&self) -> (u8, u32) {
        (self.precedence as u8, self.layer_id.0)
    }

    fn write_json(&self, out: &mut String) {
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
    opinions: BTreeMap<EntityId, BTreeMap<String, BTreeMap<String, Vec<OverlayOpinion>>>>,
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

// ---- Multi-Domain DesignGraph -----------------------------------------------

/// Cross-domain entity classification stored in [`DesignGraph`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum EntityKind {
    /// Root container (`/`).
    Root,
    /// Top-level SystemVerilog module or interface.
    Module,
    /// Child SystemVerilog module/interface/generate instance.
    Instance,
    /// Module or interface port.
    Port,
    /// SystemVerilog net (`wire`, `tri`, ...).
    Net,
    /// SystemVerilog variable (`logic`, `reg`, `bit`, ...).
    Var,
    /// Elaborated parameter or `localparam`.
    Param,
    /// SystemRDL `addrmap` / IP-XACT `memoryMap`.
    RegisterMap,
    /// SystemRDL / IP-XACT register.
    Register,
    /// SystemRDL / IP-XACT bitfield.
    Field,
    /// Generic/custom domain entity.
    Custom,
}

impl EntityKind {
    /// Canonical lowercase string label.
    pub fn as_str(self) -> &'static str {
        match self {
            EntityKind::Root => "root",
            EntityKind::Module => "module",
            EntityKind::Instance => "instance",
            EntityKind::Port => "port",
            EntityKind::Net => "net",
            EntityKind::Var => "var",
            EntityKind::Param => "param",
            EntityKind::RegisterMap => "register_map",
            EntityKind::Register => "register",
            EntityKind::Field => "field",
            EntityKind::Custom => "custom",
        }
    }
}

/// Universal entity record stored densely in [`DesignGraph`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct EntityRecord {
    /// Dense entity ID.
    pub id: EntityId,
    /// Enclosing parent entity (`None` for root `/`).
    pub parent: Option<EntityId>,
    /// Entity classification.
    pub kind: EntityKind,
    /// Leaf entity name.
    pub name: String,
    /// Canonical slash-separated path.
    pub path: CanonicalPath,
    /// Packed bit width (`0` when not applicable).
    pub width: u32,
    /// Signedness flag.
    pub is_signed: bool,
    /// Originating domain tag (`"sv"`, `"rdl"`, `"ipxact"`, ...).
    pub domain_tag: String,
    /// Source file path or URI.
    pub source_file: String,
    /// 1-based declaration line (`0` if unknown).
    pub line: u32,
}

/// Directed typed relationship between two entities in [`DesignGraph`].
#[derive(Clone, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub struct EdgeRecord {
    /// Source entity ID.
    pub src: EntityId,
    /// Destination entity ID.
    pub dst: EntityId,
    /// Relationship kind (e.g. `"contains"`, `"drives"`).
    pub kind: String,
}

/// Unified pure-Rust multi-domain entity/edge graph with layered domain overlays
/// and full source provenance.
#[derive(Clone, Debug, Default)]
pub struct DesignGraph {
    entities: Vec<EntityRecord>,
    children: Vec<Vec<EntityId>>,
    path_index: BTreeMap<String, EntityId>,
    edges: Vec<EdgeRecord>,
    edge_set: BTreeSet<(EntityId, EntityId, String)>,
    overlays: OverlayRegistry,
}

impl DesignGraph {
    /// Creates an empty [`DesignGraph`].
    pub fn new() -> Self {
        Self::default()
    }

    /// Builds a [`DesignGraph`] directly from an elaborated SystemVerilog design.
    pub fn from_elaborated(elab: &ElaboratedDesign) -> Self {
        let mut graph = Self::new();
        graph.merge_elaborated(elab);
        graph
    }

    /// Ensures the canonical root entity `/` exists and returns its [`EntityId`].
    pub fn ensure_root(&mut self) -> EntityId {
        if let Some(&id) = self.path_index.get("/") {
            return id;
        }
        self.add_entity(None, EntityKind::Root, "", 0, false, "", "", 0)
    }

    /// Adds an entity under `parent` (`None` for root `/`), automatically
    /// linking `parent -> id` via `"contains"`.
    #[allow(clippy::too_many_arguments)]
    pub fn add_entity(
        &mut self,
        parent: Option<EntityId>,
        kind: EntityKind,
        name: impl Into<String>,
        width: u32,
        is_signed: bool,
        domain_tag: impl Into<String>,
        source_file: impl Into<String>,
        line: u32,
    ) -> EntityId {
        let raw_name = name.into();
        let path = match parent.and_then(|p| self.entities.get(p.0 as usize)) {
            Some(p_rec) => p_rec.path.join_child(&raw_name),
            None => CanonicalPath::parse(&raw_name),
        };
        let leaf = if path.is_root() { String::new() } else { path.leaf_name().to_string() };
        let id = EntityId(self.entities.len() as u32);
        self.path_index.insert(path.as_str().to_string(), id);
        self.entities.push(EntityRecord {
            id,
            parent,
            kind,
            name: leaf,
            path,
            width,
            is_signed,
            domain_tag: domain_tag.into(),
            source_file: source_file.into(),
            line,
        });
        self.children.push(Vec::new());
        if let Some(pid) = parent {
            if let Some(kids) = self.children.get_mut(pid.0 as usize) {
                kids.push(id);
            }
            self.add_edge(pid, id, "contains");
        }
        id
    }

    /// Adds a directed typed edge `src -> dst` (deduplicates identical `(src, dst, kind)`).
    pub fn add_edge(&mut self, src: EntityId, dst: EntityId, kind: impl Into<String>) {
        let kind = kind.into();
        if self.edge_set.insert((src, dst, kind.clone())) {
            self.edges.push(EdgeRecord { src, dst, kind });
        }
    }

    /// Total number of entities in the graph.
    pub fn entity_count(&self) -> usize {
        self.entities.len()
    }

    /// All entity records in dense [`EntityId`] order.
    pub fn entities(&self) -> &[EntityRecord] {
        &self.entities
    }

    /// Looks up an entity record by [`EntityId`].
    pub fn get_entity(&self, id: EntityId) -> Option<&EntityRecord> {
        self.entities.get(id.0 as usize)
    }

    /// Looks up an entity by canonical slash path (`/top/clk`) or dotted hierarchical path (`top.clk`).
    pub fn find_by_path(&self, path: &str) -> Option<EntityId> {
        let canon = CanonicalPath::parse(path);
        self.path_index.get(canon.as_str()).copied()
    }

    /// Finds all entities matching a glob or wildcard target expression.
    pub fn find_matching(&self, pattern: &str) -> Vec<EntityId> {
        self.entities.iter().filter(|rec| target_matches_entity(rec, pattern)).map(|rec| rec.id).collect()
    }

    /// Direct child entity IDs of `parent`.
    pub fn children(&self, parent: EntityId) -> &[EntityId] {
        self.children.get(parent.0 as usize).map(Vec::as_slice).unwrap_or(&[])
    }

    /// All directed edges in insertion order.
    pub fn edges(&self) -> &[EdgeRecord] {
        &self.edges
    }

    /// Read-only access to the attached [`OverlayRegistry`].
    pub fn overlays(&self) -> &OverlayRegistry {
        &self.overlays
    }

    /// Mutable access to the attached [`OverlayRegistry`].
    pub fn overlays_mut(&mut self) -> &mut OverlayRegistry {
        &mut self.overlays
    }

    /// Convenience lookup returning the winning [`OverlayValue`] on `path`.
    pub fn get_overlay_value(&self, path: &str, schema: &str, property: &str) -> Option<&OverlayValue> {
        let id = self.find_by_path(path)?;
        self.overlays.get_value(id, schema, property)
    }

    /// Convenience lookup returning the full [`ValueExplanation`] (winner + shadowed + provenance) on `path`.
    pub fn explain(&self, path: &str, schema: &str, property: &str) -> Option<ValueExplanation> {
        let id = self.find_by_path(path)?;
        Some(self.overlays.explain_value_source(id, schema, property))
    }

    /// Merges an elaborated SystemVerilog design (`svlang::ElaboratedDesign`) into this graph.
    pub fn merge_elaborated(&mut self, elab: &ElaboratedDesign) {
        let root = self.ensure_root();
        let sv_layer = self.overlays.add_layer(
            "svlang.frontend.sv",
            "sv",
            "default",
            LayerPrecedence::FunctionalDefault,
            elab.files.get(1).cloned().unwrap_or_default(),
        );
        for &top_id in &elab.tops {
            self.ingest_sv_instance(elab, top_id, root, sv_layer, true);
        }
    }

    fn ingest_sv_instance(
        &mut self,
        elab: &ElaboratedDesign,
        inst_id: InstanceId,
        parent_ent: EntityId,
        sv_layer: LayerId,
        is_top: bool,
    ) {
        let inst = elab.instance(inst_id);
        let src_file = elab.files.get(inst.loc.file as usize).cloned().unwrap_or_default();
        let kind = if is_top { EntityKind::Module } else { EntityKind::Instance };
        let ent = self.add_entity(Some(parent_ent), kind, &inst.rel_path, 0, false, "sv", &src_file, inst.loc.line);
        let ent_path = self.entities[ent.0 as usize].path.as_str().to_string();

        self.overlays.apply_opinion(
            sv_layer,
            ent,
            &ent_path,
            "sv.instance",
            "definition",
            OverlayValue::Str(inst.definition.clone()),
            inst.loc.line,
            "",
        );
        self.overlays.apply_opinion(
            sv_layer,
            ent,
            &ent_path,
            "sv.instance",
            "is_interface",
            OverlayValue::Bool(inst.is_interface),
            inst.loc.line,
            "",
        );

        for &sid in &inst.symbols {
            let sym = elab.symbol(sid);
            let sym_file = elab.files.get(sym.loc.file as usize).cloned().unwrap_or_else(|| src_file.clone());
            let (ekind, kind_str, dir_str) = match &sym.kind {
                SymbolKind::Port { dir, .. } => (EntityKind::Port, "port", Some(dir.as_str())),
                SymbolKind::Net { .. } => (EntityKind::Net, "net", None),
                SymbolKind::Var => (EntityKind::Var, "var", None),
                SymbolKind::Param { .. } => (EntityKind::Param, "param", None),
                SymbolKind::Genvar => (EntityKind::Param, "genvar", None),
            };
            let width = sym.ty.bit_width().unwrap_or(0);
            let is_signed = sym.ty.is_signed();

            let sym_ent =
                self.add_entity(Some(ent), ekind, &sym.rel_path, width, is_signed, "sv", &sym_file, sym.loc.line);
            let sym_path = self.entities[sym_ent.0 as usize].path.as_str().to_string();
            self.overlays.apply_opinion(
                sv_layer,
                sym_ent,
                &sym_path,
                "sv.symbol",
                "kind",
                OverlayValue::Str(kind_str.to_string()),
                sym.loc.line,
                "",
            );
            self.overlays.apply_opinion(
                sv_layer,
                sym_ent,
                &sym_path,
                "sv.symbol",
                "width",
                OverlayValue::Uint(u64::from(width)),
                sym.loc.line,
                "",
            );
            if let Some(d) = dir_str {
                self.overlays.apply_opinion(
                    sv_layer,
                    sym_ent,
                    &sym_path,
                    "sv.symbol",
                    "direction",
                    OverlayValue::Str(d.to_string()),
                    sym.loc.line,
                    "",
                );
            }
        }

        for &child_id in &inst.children {
            self.ingest_sv_instance(elab, child_id, ent, sv_layer, false);
        }
    }

    /// Ingests a validated [`RdlAddrMap`] into this graph under `/<addrmap>/<reg>/<field>`
    /// and attaches `"rdl.addrmap"`, `"rdl.reg"`, and `"rdl.field"` overlays with
    /// full [`OverlayProvenance`]. Fails closed if [`validate_rdl_addrmap`] reports any error.
    pub fn ingest_rdl_with_lines(
        &mut self,
        map: &RdlAddrMap,
        lines: &RdlLineMap,
        domain: &str,
        source_file: &str,
    ) -> Result<EntityId, Vec<RdlDiag>> {
        if map.name.is_empty() {
            return Err(vec![RdlDiag::new(
                crate::rdl::RdlDiagKind::Syntax,
                0,
                0,
                "cannot ingest RdlAddrMap with empty name",
            )]);
        }
        validate_rdl_addrmap(map)?;

        let root = self.ensure_root();
        let layer_name = if source_file.is_empty() {
            format!("svlang.frontend.{domain}:{}", map.name)
        } else {
            format!("svlang.frontend.{domain}:{source_file}")
        };
        let layer =
            self.overlays.add_layer(layer_name, domain, "default", LayerPrecedence::FunctionalDefault, source_file);

        let map_id = self.add_entity(
            Some(root),
            EntityKind::RegisterMap,
            &map.name,
            0,
            false,
            domain,
            source_file,
            lines.map_line,
        );
        let map_path = self.entities[map_id.0 as usize].path.as_str().to_string();
        self.overlays.apply_opinion(
            layer,
            map_id,
            &map_path,
            "rdl.addrmap",
            "base_addr",
            OverlayValue::Uint(map.base_addr),
            lines.map_line,
            "",
        );
        self.overlays.apply_opinion(
            layer,
            map_id,
            &map_path,
            "rdl.addrmap",
            "register_count",
            OverlayValue::Uint(map.registers.len() as u64),
            lines.map_line,
            "",
        );
        if !source_file.is_empty() {
            self.overlays.apply_opinion(
                layer,
                map_id,
                &map_path,
                "rdl.addrmap",
                "source_file",
                OverlayValue::Str(source_file.to_string()),
                lines.map_line,
                "",
            );
        }

        for reg in &map.registers {
            let rline = lines.reg_line(&reg.name);
            let reg_id = self.add_entity(
                Some(map_id),
                EntityKind::Register,
                &reg.name,
                reg.width_bits,
                false,
                domain,
                source_file,
                rline,
            );
            let reg_path = self.entities[reg_id.0 as usize].path.as_str().to_string();
            self.overlays.apply_opinion(
                layer,
                reg_id,
                &reg_path,
                "rdl.reg",
                "offset",
                OverlayValue::Uint(reg.offset),
                rline,
                "",
            );
            self.overlays.apply_opinion(
                layer,
                reg_id,
                &reg_path,
                "rdl.reg",
                "width_bits",
                OverlayValue::Uint(u64::from(reg.width_bits)),
                rline,
                "",
            );
            self.overlays.apply_opinion(
                layer,
                reg_id,
                &reg_path,
                "rdl.reg",
                "abs_addr",
                OverlayValue::Uint(map.base_addr.saturating_add(reg.offset)),
                rline,
                "",
            );
            if !reg.desc.is_empty() {
                self.overlays.apply_opinion(
                    layer,
                    reg_id,
                    &reg_path,
                    "rdl.reg",
                    "desc",
                    OverlayValue::Str(reg.desc.clone()),
                    rline,
                    "",
                );
            }

            for fld in &reg.fields {
                let fline = lines.field_line(&reg.name, &fld.name);
                let field_width = fld.msb.saturating_sub(fld.lsb).saturating_add(1);
                let fld_id = self.add_entity(
                    Some(reg_id),
                    EntityKind::Field,
                    &fld.name,
                    field_width,
                    false,
                    domain,
                    source_file,
                    fline,
                );
                let fld_path = self.entities[fld_id.0 as usize].path.as_str().to_string();
                self.overlays.apply_opinion(
                    layer,
                    fld_id,
                    &fld_path,
                    "rdl.field",
                    "msb",
                    OverlayValue::Uint(u64::from(fld.msb)),
                    fline,
                    "",
                );
                self.overlays.apply_opinion(
                    layer,
                    fld_id,
                    &fld_path,
                    "rdl.field",
                    "lsb",
                    OverlayValue::Uint(u64::from(fld.lsb)),
                    fline,
                    "",
                );
                self.overlays.apply_opinion(
                    layer,
                    fld_id,
                    &fld_path,
                    "rdl.field",
                    "sw_access",
                    OverlayValue::Str(fld.sw_access.clone()),
                    fline,
                    "",
                );
                self.overlays.apply_opinion(
                    layer,
                    fld_id,
                    &fld_path,
                    "rdl.field",
                    "hw_access",
                    OverlayValue::Str(fld.hw_access.clone()),
                    fline,
                    "",
                );
                if let Some(rst) = fld.reset_value {
                    self.overlays.apply_opinion(
                        layer,
                        fld_id,
                        &fld_path,
                        "rdl.field",
                        "reset",
                        OverlayValue::Uint(rst),
                        fline,
                        "",
                    );
                }
                if !fld.desc.is_empty() {
                    self.overlays.apply_opinion(
                        layer,
                        fld_id,
                        &fld_path,
                        "rdl.field",
                        "desc",
                        OverlayValue::Str(fld.desc.clone()),
                        fline,
                        "",
                    );
                }
            }
        }

        Ok(map_id)
    }

    /// Ingests a pre-parsed SystemRDL [`RdlAddrMap`] into this graph (`domain = "rdl"`).
    pub fn ingest_rdl(&mut self, map: &RdlAddrMap, source_file: &str) -> Result<EntityId, Vec<RdlDiag>> {
        self.ingest_rdl_with_lines(map, &RdlLineMap::default(), "rdl", source_file)
    }

    /// Ingests a pre-parsed IP-XACT [`RdlAddrMap`] into this graph (`domain = "ipxact"`).
    pub fn ingest_ipxact(&mut self, map: &RdlAddrMap, source_file: &str) -> Result<EntityId, Vec<RdlDiag>> {
        self.ingest_rdl_with_lines(map, &RdlLineMap::default(), "ipxact", source_file)
    }

    /// Parses SystemRDL 2.0 source and ingests it with exact line provenance (`domain = "rdl"`).
    pub fn ingest_rdl_source(&mut self, source: &str, source_file: &str) -> Result<EntityId, RdlDiag> {
        let (map, lines) = parse_system_rdl_with_lines(source)?;
        self.ingest_rdl_with_lines(&map, &lines, "rdl", source_file).map_err(|mut d| d.remove(0))
    }

    /// Parses IEEE 1685 IP-XACT XML source and ingests it with exact line provenance (`domain = "ipxact"`).
    pub fn ingest_ipxact_source(&mut self, xml_source: &str, source_file: &str) -> Result<EntityId, RdlDiag> {
        let (map, lines) = parse_ipxact_xml_with_lines(xml_source)?;
        self.ingest_rdl_with_lines(&map, &lines, "ipxact", source_file).map_err(|mut d| d.remove(0))
    }

    /// Applies parsed SDC timing constraints onto matching entities in this graph as
    /// OpenUSD-style multi-apply named overlays (`"sdc.clock:<mode>"`,
    /// `"sdc.io_delay:<mode>"`, `"sdc.exception:<mode>"`) under [`LayerPrecedence::ModeOverlay`].
    pub fn apply_sdc(&mut self, sdc: &SdcConstraints, source_file: &str) -> LayerId {
        let mode = if sdc.mode_name.is_empty() { "default" } else { sdc.mode_name.as_str() };
        let layer_name = if source_file.is_empty() {
            format!("svlang.frontend.sdc:{mode}")
        } else {
            format!("svlang.frontend.sdc:{mode}:{source_file}")
        };
        let layer = self.overlays.add_layer(layer_name, "sdc", mode, LayerPrecedence::ModeOverlay, source_file);

        let clock_schema = format!("sdc.clock:{mode}");
        let io_schema = format!("sdc.io_delay:{mode}");
        let exc_schema = format!("sdc.exception:{mode}");

        let mut clock_entities: BTreeMap<String, Vec<EntityId>> = BTreeMap::new();

        // 1. Primary and generated clocks.
        for clk in &sdc.clocks {
            let mut matched = self.match_targets(&clk.targets);
            if matched.is_empty() && clk.targets.is_empty() {
                if let Some(root) = self.find_by_path("/") {
                    matched.push(root);
                }
            }
            clock_entities.insert(clk.name.clone(), matched.clone());
            for ent in matched {
                let target_path = self.entities[ent.0 as usize].path.as_str().to_string();
                self.overlays.apply_opinion(
                    layer,
                    ent,
                    &target_path,
                    &clock_schema,
                    "name",
                    OverlayValue::Str(clk.name.clone()),
                    clk.source_line,
                    "",
                );
                self.overlays.apply_opinion(
                    layer,
                    ent,
                    &target_path,
                    &clock_schema,
                    "period_ns",
                    OverlayValue::Float(clk.period_ns),
                    clk.source_line,
                    "",
                );
                self.overlays.apply_opinion(
                    layer,
                    ent,
                    &target_path,
                    &clock_schema,
                    "is_generated",
                    OverlayValue::Bool(clk.is_generated),
                    clk.source_line,
                    "",
                );
                if !clk.source_target.is_empty() {
                    self.overlays.apply_opinion(
                        layer,
                        ent,
                        &target_path,
                        &clock_schema,
                        "source_target",
                        OverlayValue::Str(clk.source_target.clone()),
                        clk.source_line,
                        "",
                    );
                }
            }
        }

        // 2. Boundary input/output delays.
        for io in &sdc.io_delays {
            let matched = self.match_targets(&io.targets);
            let dir = if io.is_input { "input" } else { "output" };
            for ent in matched {
                let target_path = self.entities[ent.0 as usize].path.as_str().to_string();
                self.overlays.apply_opinion(
                    layer,
                    ent,
                    &target_path,
                    &io_schema,
                    "direction",
                    OverlayValue::Str(dir.to_string()),
                    io.source_line,
                    "",
                );
                self.overlays.apply_opinion(
                    layer,
                    ent,
                    &target_path,
                    &io_schema,
                    "clock",
                    OverlayValue::Str(io.clock_name.clone()),
                    io.source_line,
                    "",
                );
                self.overlays.apply_opinion(
                    layer,
                    ent,
                    &target_path,
                    &io_schema,
                    "delay_ns",
                    OverlayValue::Float(io.delay_ns),
                    io.source_line,
                    "",
                );
            }
        }

        // 3. Timing exceptions on matched endpoints and root summary.
        if !sdc.exceptions.is_empty() {
            let root = self.ensure_root();
            let mut exc_kinds = Vec::with_capacity(sdc.exceptions.len());
            for ex in &sdc.exceptions {
                exc_kinds.push(ex.kind.clone());
                let mut all_endpoints = Vec::with_capacity(ex.from.len() + ex.to.len() + ex.through.len());
                all_endpoints.extend(ex.from.iter().cloned());
                all_endpoints.extend(ex.to.iter().cloned());
                all_endpoints.extend(ex.through.iter().cloned());

                let mut matched = self.match_targets(&all_endpoints);
                let mut seen: BTreeSet<EntityId> = matched.iter().copied().collect();
                for ep in &all_endpoints {
                    if let Some(c_ents) = clock_entities.get(ep) {
                        for &ent in c_ents {
                            if seen.insert(ent) {
                                matched.push(ent);
                            }
                        }
                    }
                }
                for ent in matched {
                    let target_path = self.entities[ent.0 as usize].path.as_str().to_string();
                    self.overlays.apply_opinion(
                        layer,
                        ent,
                        &target_path,
                        &exc_schema,
                        "kind",
                        OverlayValue::Str(ex.kind.clone()),
                        ex.source_line,
                        "",
                    );
                    self.overlays.apply_opinion(
                        layer,
                        ent,
                        &target_path,
                        &exc_schema,
                        "from",
                        OverlayValue::StrList(ex.from.clone()),
                        ex.source_line,
                        "",
                    );
                    self.overlays.apply_opinion(
                        layer,
                        ent,
                        &target_path,
                        &exc_schema,
                        "to",
                        OverlayValue::StrList(ex.to.clone()),
                        ex.source_line,
                        "",
                    );
                    self.overlays.apply_opinion(
                        layer,
                        ent,
                        &target_path,
                        &exc_schema,
                        "multiplier",
                        OverlayValue::Uint(u64::from(ex.multiplier)),
                        ex.source_line,
                        "",
                    );
                    if let Some(d) = ex.delay_ns {
                        self.overlays.apply_opinion(
                            layer,
                            ent,
                            &target_path,
                            &exc_schema,
                            "delay_ns",
                            OverlayValue::Float(d),
                            ex.source_line,
                            "",
                        );
                    }
                    self.overlays.apply_opinion(
                        layer,
                        ent,
                        &target_path,
                        &exc_schema,
                        "async_groups",
                        OverlayValue::Bool(ex.async_groups),
                        ex.source_line,
                        "",
                    );
                }
            }

            let last_ex = sdc.exceptions.last().expect("non-empty exceptions");
            let root_path = self.entities[root.0 as usize].path.as_str().to_string();
            self.overlays.apply_opinion(
                layer,
                root,
                &root_path,
                &exc_schema,
                "count",
                OverlayValue::Uint(sdc.exceptions.len() as u64),
                last_ex.source_line,
                "",
            );
            self.overlays.apply_opinion(
                layer,
                root,
                &root_path,
                &exc_schema,
                "kinds",
                OverlayValue::StrList(exc_kinds),
                last_ex.source_line,
                "",
            );
            self.overlays.apply_opinion(
                layer,
                root,
                &root_path,
                &exc_schema,
                "kind",
                OverlayValue::Str(last_ex.kind.clone()),
                last_ex.source_line,
                "",
            );
            self.overlays.apply_opinion(
                layer,
                root,
                &root_path,
                &exc_schema,
                "async_groups",
                OverlayValue::Bool(last_ex.async_groups),
                last_ex.source_line,
                "",
            );
        }

        layer
    }

    /// Parses SDC source with explicit `mode_name` and applies overlays to this graph.
    pub fn apply_sdc_source(&mut self, source: &str, mode_name: &str, source_file: &str) -> Result<LayerId, SdcDiag> {
        let sdc = parse_sdc(source, mode_name)?;
        Ok(self.apply_sdc(&sdc, source_file))
    }

    /// Parses SDC source with mode inferred from `source_file` (`func`/`scan`/`mbist`/`default`)
    /// and applies overlays to this graph.
    pub fn apply_sdc_source_for_path(&mut self, source: &str, source_file: &str) -> Result<LayerId, SdcDiag> {
        let sdc = parse_sdc_for_path(source, source_file)?;
        Ok(self.apply_sdc(&sdc, source_file))
    }

    fn match_targets(&self, targets: &[String]) -> Vec<EntityId> {
        let mut matched = Vec::new();
        let mut seen = BTreeSet::new();
        for target in targets {
            for rec in &self.entities {
                if target_matches_entity(rec, target) && seen.insert(rec.id) {
                    matched.push(rec.id);
                }
            }
        }
        matched
    }

    /// Exports the complete multi-domain [`DesignGraph`] (layers, entities, edges,
    /// and resolved overlays with provenance) as deterministic RFC 8259 JSON.
    pub fn to_json(&self) -> String {
        use std::fmt::Write as _;
        let mut out = String::with_capacity(1024);
        out.push_str("{\"layers\":[");
        for (i, layer) in self.overlays.layers().iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let _ = write!(out, "{{\"id\":{},\"name\":", layer.id.0);
            escape_json_str(&layer.name, &mut out);
            out.push_str(",\"domain\":");
            escape_json_str(&layer.domain, &mut out);
            out.push_str(",\"mode\":");
            escape_json_str(&layer.mode, &mut out);
            out.push_str(",\"precedence\":");
            escape_json_str(layer.precedence.as_str(), &mut out);
            out.push_str(",\"source_file\":");
            escape_json_str(&layer.source_file, &mut out);
            out.push('}');
        }

        out.push_str("],\"entities\":[");
        for (i, rec) in self.entities.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let _ = write!(out, "{{\"id\":{},\"parent\":", rec.id.0);
            match rec.parent {
                Some(p) => {
                    let _ = write!(out, "{}", p.0);
                }
                None => out.push_str("null"),
            }
            out.push_str(",\"kind\":");
            escape_json_str(rec.kind.as_str(), &mut out);
            out.push_str(",\"name\":");
            escape_json_str(&rec.name, &mut out);
            out.push_str(",\"path\":");
            escape_json_str(rec.path.as_str(), &mut out);
            let _ = write!(out, ",\"width\":{},\"is_signed\":{},\"domain_tag\":", rec.width, rec.is_signed);
            escape_json_str(&rec.domain_tag, &mut out);
            out.push_str(",\"source_file\":");
            escape_json_str(&rec.source_file, &mut out);
            let _ = write!(out, ",\"line\":{},\"overlays\":{{", rec.line);
            if let Some(schemas) = self.overlays.opinions.get(&rec.id) {
                for (si, (schema, props)) in schemas.iter().enumerate() {
                    if si > 0 {
                        out.push(',');
                    }
                    escape_json_str(schema, &mut out);
                    out.push_str(":{");
                    let mut first_prop = true;
                    for (prop, ops) in props {
                        let Some(best) = ops.iter().max_by_key(|o| o.strength_key()) else {
                            continue;
                        };
                        if !first_prop {
                            out.push(',');
                        }
                        first_prop = false;
                        escape_json_str(prop, &mut out);
                        out.push(':');
                        best.write_json(&mut out);
                    }
                    out.push('}');
                }
            }
            out.push_str("}}");
        }

        out.push_str("],\"edges\":[");
        for (i, edge) in self.edges.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let _ = write!(out, "{{\"src\":{},\"dst\":{},\"kind\":", edge.src.0, edge.dst.0);
            escape_json_str(&edge.kind, &mut out);
            out.push('}');
        }
        out.push_str("]}");
        out
    }
}

fn target_matches_entity(rec: &EntityRecord, raw_target: &str) -> bool {
    let target = raw_target.trim();
    if target.is_empty() {
        return false;
    }
    if rec.kind == EntityKind::Root {
        return target == "/";
    }
    if rec.name == target || rec.path.leaf_name() == target {
        return true;
    }
    if !target.contains(['/', '.']) && tcl_glob_match(target, rec.path.leaf_name()) {
        return true;
    }
    if rec.path.matches_glob(target) {
        return true;
    }
    let norm =
        if !target.contains('/') && target.contains('.') { target.replace('.', "/") } else { target.to_string() };
    !norm.starts_with('/')
        && (rec.path.matches_glob(&format!("/{norm}")) || rec.path.matches_glob(&format!("/**/{norm}")))
}
