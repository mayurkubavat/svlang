//! SystemRDL 2.0, IEEE 1685 IP-XACT XML, and multi-mode SDC 2.1 ingestion
//! onto [`DesignGraph`] entities with wildcard target resolution.

use std::collections::{BTreeMap, BTreeSet};

use crate::rdl::{
    parse_ipxact_xml_with_lines, parse_system_rdl_with_lines, validate_rdl_addrmap, RdlAddrMap, RdlDiag, RdlDiagKind,
    RdlLineMap,
};
use crate::sdc::{parse_sdc, parse_sdc_for_path, tcl_glob_match, SdcConstraints, SdcDiag};

use super::graph::{DesignGraph, EntityKind, EntityRecord};
use super::{EntityId, LayerId, LayerPrecedence, OverlayValue};

impl DesignGraph {
    /// Ingests a validated [`RdlAddrMap`] into this graph under `/<addrmap>/<reg>/<field>`
    /// and attaches `"rdl.addrmap"`, `"rdl.reg"`, and `"rdl.field"` overlays with
    /// full [`super::OverlayProvenance`]. Fails closed if [`validate_rdl_addrmap`] reports any error.
    pub fn ingest_rdl_with_lines(
        &mut self,
        map: &RdlAddrMap,
        lines: &RdlLineMap,
        domain: &str,
        source_file: &str,
    ) -> Result<EntityId, Vec<RdlDiag>> {
        if map.name.is_empty() {
            return Err(vec![RdlDiag::new(RdlDiagKind::Syntax, 0, 0, "cannot ingest RdlAddrMap with empty name")]);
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
}

/// Returns `true` when `raw_target` (exact name, dotted/slash path, or glob) matches `rec`.
pub(super) fn target_matches_entity(rec: &EntityRecord, raw_target: &str) -> bool {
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
