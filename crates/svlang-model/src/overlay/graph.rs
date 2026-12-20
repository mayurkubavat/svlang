//! Multi-domain entity/edge graph core ([`DesignGraph`]) and elaborated
//! SystemVerilog hierarchy ingestion.

use std::collections::{BTreeMap, BTreeSet};

use svlang::{ElaboratedDesign, InstanceId, SymbolKind};

use super::ingest::target_matches_entity;
use super::{CanonicalPath, EntityId, LayerId, LayerPrecedence, OverlayRegistry, OverlayValue, ValueExplanation};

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
    pub(super) entities: Vec<EntityRecord>,
    children: Vec<Vec<EntityId>>,
    path_index: BTreeMap<String, EntityId>,
    pub(super) edges: Vec<EdgeRecord>,
    edge_set: BTreeSet<(EntityId, EntityId, String)>,
    pub(super) overlays: OverlayRegistry,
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
}
