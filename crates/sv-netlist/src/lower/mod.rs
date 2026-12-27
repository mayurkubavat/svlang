//! Hierarchy flattening, signal/memory/port slot allocation, and netlist lowering
//! orchestration (`lower_design`).
//!
//! # Architecture & Submodules
//!
//! - `mod.rs`: top-level driver ([`lower_design`]), [`DesignLowerer`], black-box and
//!   cut-point setup, recursive signal/memory slot allocation, initializers, and type validation.
//! - `ports_and_assigns.rs`: child-instance port stitching, continuous assignments, net
//!   aliases, sourceless black-box stub inference, and `inout` port equating.
//! - `gates_udp.rs`: IEEE 1800 primitive gate (`and`/`or`/`xor`/`bufif1`/...) and
//!   combinational/sequential UDP instantiation lowering.
//! - `tristate.rs`: tri-state RHS evaluation (`en ? d : 'z`), bit-level enable masks,
//!   and tri-state bus driver attachment.
//! - `sva_attach.rs`: concurrent SVA collection, unrolled procedural SVA attachment,
//!   hierarchical check/property naming, and external property lowering.
//! - `mem_prescan.rs`: conservative pre-scan determining which unpacked arrays can stay
//!   as word-level [`Memory`] arrays vs. scalarized flip-flop vectors.

mod gates_udp;
mod mem_prescan;
mod ports_and_assigns;
mod sva_attach;
mod tristate;

pub(crate) use sva_attach::{lower_external_property_on_netlist, lower_external_property_with_plan};

use sv_semantic::expr::resolve_interface_port;
use sv_semantic::fx::{FxMap, FxSet};
use sv_semantic::{
    CVal, ElabItemKind, ElaboratedDesign, ExprArena, ExprBinder, ExprId, ExprKind, InstanceId, Loc, LocalBinding,
    LocalId, PortDir, RtlType, SymbolId, SymbolKind,
};
use sv_syntax::{Child, NodeId, SyntaxKind, Tree};

use crate::builder::{BuildKind, NetBuilder};
use crate::drivers::{resolve_all_signals, DriverKind, NetEquiv, SignalSlot, TopInoutSplit, TriEnable};
use crate::expr_lower::{
    addr_bits, compute_packed_slice_offset, compute_unpacked_index_bounds, ExprLowerer, ObjSlot, ObjVal,
};
use crate::ir::{
    Check, ClockSpec, Edge, FreeKind, LowerConfig, LowerOutcome, MemId, Memory, NetOp, NetlistDiag, PortInput,
    PortOutput, StateId, TraceSignal, TwoStateInitPolicy, UndrivenSlice, ValueId,
};

use mem_prescan::prescan_eligible_memories;
use sva_attach::assign_check_and_property_names;
use tristate::expr_may_contain_z;

pub(crate) type ProcRootInfo = (usize, NodeId, InstanceId, String, Vec<(String, CVal)>);

#[derive(Clone)]
pub(crate) struct UnrolledProcAssert {
    pub tree_idx: usize,
    pub node: NodeId,
    pub inst_id: InstanceId,
    pub scope_prefix: String,
    pub gen_consts: Vec<(String, CVal)>,
    pub local_decls: FxMap<String, LocalBinding>,
    pub local_typedefs: FxMap<String, RtlType>,
    pub local_vals: FxMap<LocalId, ObjVal>,
    pub proc_root: Option<ProcRootInfo>,
    pub loc: Loc,
    pub reach: ValueId,
}

pub(crate) struct DesignLowerer<'a> {
    pub trees: &'a [Tree],
    pub design: &'a ElaboratedDesign,
    pub config: &'a LowerConfig,
    pub builder: NetBuilder,
    pub slots: Vec<SignalSlot>,
    /// Shared (`Rc`) so that each expression lowering borrows a snapshot instead of copying it.
    pub slot_placeholders: std::rc::Rc<Vec<ValueId>>,
    pub sym_slots: std::rc::Rc<FxMap<SymbolId, ObjSlot>>,
    pub eligible_memories: FxSet<SymbolId>,
    pub net_equivs: Vec<NetEquiv>,
    pub next_local_id: u32,
    pub call_stack: Vec<(usize, NodeId)>,
    /// Declarators under `(* anyseq *)` / `(* anyconst *)`, by (tree, node); built on first use.
    pub free_attrs: Option<FxMap<(usize, NodeId), FreeKind>>,
    /// Indexes of the [`LowerConfig::cut_points`] that matched a signal.
    pub cut_seen: FxSet<usize>,
    /// Black-boxed instances ([`LowerConfig::black_box_modules`] and
    /// [`LowerConfig::black_box_instances`]): only their ports are allocated.
    pub boxed: FxSet<InstanceId>,
    /// Path condition of each concurrent assertion in procedural code, by instance,
    /// generate scope and location (constant 1 when it is always reached).
    pub proc_assert_enables: Vec<(InstanceId, String, Loc, ValueId)>,
    /// Concurrent assertions encountered inside unrolled procedural loops or inlined tasks.
    pub proc_unrolled_asserts: Vec<UnrolledProcAssert>,
    /// Enclosing procedural block CST node while lowering a `ProceduralBlock`.
    pub cur_proc_root: Option<ProcRootInfo>,
    /// Enclosing `(instance, scope_prefix)` for each entry pushed to `builder.checks`.
    pub check_scopes: Vec<(InstanceId, String)>,
    /// 1-based `(start_line, end_line)` spans per `design.files` index guarded by
    /// `// synopsys translate_off`, `/* synthesis translate_off */`, or `` `pragma translate_off ``.
    pub translate_off_lines: FxMap<u32, Vec<(u32, u32)>>,
    /// Persistent storage slots allocated for explicit `static` procedural local declarations,
    /// keyed by `(instance, scope_prefix, tree_idx, declarator_node)` so re-entering the same
    /// declaration (e.g. both reset and sync branches of an async-reset `always_ff`) resolves
    /// to the same state slot.
    pub static_local_slots: FxMap<(InstanceId, String, usize, NodeId), ObjSlot>,
    /// Maps procedural `LocalId`s of explicit `static` local declarations to their persistent `ObjSlot`.
    pub static_local_bindings: FxMap<LocalId, ObjSlot>,
}

/// Scans a SystemVerilog source buffer for synthesis `translate_off` / `synthesis_off`
/// directive spans (comments or `` `pragma `` lines), returning 1-based inclusive line ranges.
fn scan_translate_off_lines(src: &str) -> Vec<(u32, u32)> {
    let mut ranges = Vec::new();
    let mut off_start: Option<u32> = None;
    for (idx, line) in src.lines().enumerate() {
        let ln = (idx as u32) + 1;
        let trimmed = line.trim();
        let body = if let Some(rest) = trimmed.strip_prefix("//") {
            rest.trim()
        } else if let Some(rest) = trimmed.strip_prefix("/*") {
            rest.split("*/").next().unwrap_or(rest).trim()
        } else if let Some(rest) = trimmed.strip_prefix("`pragma") {
            if !rest.is_empty() && !rest.starts_with(char::is_whitespace) {
                continue;
            }
            let kw = rest.split_whitespace().next().unwrap_or("").to_ascii_lowercase();
            match kw.as_str() {
                "translate_off" | "synthesis_off" => {
                    if off_start.is_none() {
                        off_start = Some(ln);
                    }
                }
                "translate_on" | "synthesis_on" => {
                    if let Some(start) = off_start.take() {
                        ranges.push((start, ln));
                    }
                }
                _ => {}
            }
            continue;
        } else {
            continue;
        };
        let mut words = body.split_whitespace();
        let tool = words.next().unwrap_or("").to_ascii_lowercase();
        let dir = words.next().unwrap_or("").to_ascii_lowercase();
        if !matches!(tool.as_str(), "synopsys" | "synthesis" | "pragma" | "rtl_synthesis") {
            continue;
        }
        match dir.as_str() {
            "translate_off" | "synthesis_off" => {
                if off_start.is_none() {
                    off_start = Some(ln);
                }
            }
            "translate_on" | "synthesis_on" => {
                if let Some(start) = off_start.take() {
                    ranges.push((start, ln));
                }
            }
            _ => {}
        }
    }
    if let Some(start) = off_start {
        ranges.push((start, u32::MAX));
    }
    ranges
}

impl<'a> DesignLowerer<'a> {
    pub(crate) fn in_translate_off(&self, loc: Loc) -> bool {
        if loc.file == 0 || loc.line == 0 {
            return false;
        }
        self.translate_off_lines
            .get(&loc.file)
            .is_some_and(|spans| spans.iter().any(|&(s, e)| loc.line >= s && loc.line <= e))
    }
    pub(crate) fn push_check(&mut self, inst_id: InstanceId, scope_prefix: &str, check: Check) {
        self.builder.checks.push(check);
        self.check_scopes.push((inst_id, scope_prefix.to_string()));
    }

    pub(crate) fn truncate_checks(&mut self, len: usize) {
        self.builder.checks.truncate(len);
        self.check_scopes.truncate(len);
    }
}

/// Lowers an [`ElaboratedDesign`] and its parsed CST [`Tree`]s into a word-level [`crate::Netlist`].
///
/// Selecting the root instance follows [`LowerConfig::top`] when set, or requires [`ElaboratedDesign::tops`]
/// to contain a single elaborated top module. Any illegal SystemVerilog construct yields
/// [`LowerOutcome::Error`], while synthesizable-subset or configuration limits yield
/// [`LowerOutcome::Unsupported`].
pub fn lower_design(trees: &[Tree], design: &ElaboratedDesign, config: &LowerConfig) -> LowerOutcome {
    let top_id = match select_top(design, config) {
        Ok(id) => id,
        Err(diag) => return LowerOutcome::Error(vec![diag]),
    };
    let top_name = design.instance(top_id).definition.clone();
    let eligible_memories = prescan_eligible_memories(trees, design, top_id);
    let mut lowerer = DesignLowerer {
        trees,
        design,
        config,
        builder: {
            let mut b = NetBuilder::new(top_name, design.files.clone());
            b.preserve_four_state_mux =
                config.allow_four_state_ops || config.branch_x_mode == crate::ir::BranchXMode::XMerge;
            b
        },
        slots: Vec::new(),
        slot_placeholders: Default::default(),
        sym_slots: Default::default(),
        eligible_memories,
        net_equivs: Vec::new(),
        next_local_id: 0,
        call_stack: Vec::new(),
        free_attrs: None,
        cut_seen: Default::default(),
        boxed: Default::default(),
        proc_assert_enables: Vec::new(),
        proc_unrolled_asserts: Vec::new(),
        cur_proc_root: None,
        check_scopes: Vec::new(),
        translate_off_lines: {
            let mut map = FxMap::default();
            for (fid, fname) in design.files.iter().enumerate() {
                if fid == 0 || fname.is_empty() {
                    continue;
                }
                'find_src: for t in trees {
                    for (tfi, path) in t.files.iter().enumerate() {
                        if path.to_string_lossy() == fname.as_str() {
                            if let Some(src) = t.sources.get(tfi) {
                                let spans = scan_translate_off_lines(src);
                                if !spans.is_empty() {
                                    map.insert(fid as u32, spans);
                                }
                            }
                            break 'find_src;
                        }
                    }
                }
            }
            map
        },
        static_local_slots: FxMap::default(),
        static_local_bindings: FxMap::default(),
    };
    if let Err(diag) = lowerer.mark_black_boxes(top_id) {
        return LowerOutcome::Error(vec![diag]);
    }

    // Pass 1: allocate flattened signal slots, top-level ports, memories, and trace entries.
    lowerer.alloc_instance_recursive(top_id, true);
    for (i, c) in config.cut_points.iter().enumerate() {
        if !lowerer.cut_seen.contains(&i) {
            lowerer.builder.err(Loc::default(), format!("cut point '{c}' is not a packed signal of the design"));
        }
    }
    if !lowerer.builder.diags.is_empty() {
        return classify_diags_redacted(trees, &design.files, lowerer.builder.diags);
    }

    // Pass 2: record declaration initializers and `initial` block constant values.
    lowerer.collect_initializers_recursive(top_id);
    if !lowerer.builder.diags.is_empty() {
        return classify_diags_redacted(trees, &design.files, lowerer.builder.diags);
    }

    // Pass 3: lower port connections, continuous assigns, gates, net aliases, and procedural blocks.
    lowerer.lower_instance_recursive(top_id);
    lowerer.stitch_sourceless_blackbox_stubs(top_id);
    if !lowerer.builder.diags.is_empty() {
        return classify_diags_redacted(trees, &design.files, lowerer.builder.diags);
    }

    // Pass 4: bind concurrent SVA properties across all elaborated instances and lower their leaf expressions.
    let mut sva_arena = ExprArena::new();
    let mut properties = Vec::new();
    lowerer.collect_sva_recursive(top_id, &mut sva_arena, &mut properties);
    let mut prop_locals: Vec<Option<FxMap<LocalId, ObjVal>>> = vec![None; properties.len()];
    let mut unrolled_enables: Vec<Option<ValueId>> = vec![None; properties.len()];
    lowerer.collect_unrolled_sva(&mut sva_arena, &mut properties, &mut prop_locals, &mut unrolled_enables);
    if !lowerer.builder.diags.is_empty() {
        return classify_diags_redacted(trees, &design.files, lowerer.builder.diags);
    }
    let mut pending_prophecy_clocks: Vec<(usize, Vec<StateId>)> = Vec::new();
    let mut stateful_plans: Vec<Option<crate::sva_locals::StatefulLocalPlan>> = vec![None; properties.len()];
    for (idx, prop) in properties.iter_mut().enumerate() {
        if !prop.sva_locals.is_empty() {
            match crate::sva_locals::desugar_property_locals(&mut sva_arena, prop) {
                crate::sva_locals::LocalDesugar::Desugared => {}
                crate::sva_locals::LocalDesugar::Prophecy(prophecy) => {
                    let map = prop_locals[idx].get_or_insert_with(FxMap::default);
                    let sids = crate::sva_locals::alloc_prophecy_states(&mut lowerer.builder, &prophecy, prop.loc, map);
                    pending_prophecy_clocks.push((idx, sids));
                }
                crate::sva_locals::LocalDesugar::Stateful(plan) => {
                    stateful_plans[idx] = Some(plan);
                }
                crate::sva_locals::LocalDesugar::Unsupported => {
                    // Fallback placeholder so unsupported local-variable forms fail per-property rather than design-wide.
                    let map = prop_locals[idx].get_or_insert_with(FxMap::default);
                    for (lid, ty, _) in &prop.sva_locals {
                        if let Some((w, s, four)) = ty.integral_shape() {
                            let z = lowerer.builder.alloc_const(CVal::new(w, s, 0), four, prop.loc);
                            map.insert(*lid, ObjVal::Packed(z));
                        }
                    }
                }
            }
        }
    }
    let (prop_expr_values, prop_expr_values_clocked) =
        lowerer.lower_sva_properties(&sva_arena, &properties, &prop_locals, &stateful_plans);
    for (pidx, sids) in pending_prophecy_clocks {
        if let Some(clk) = &properties[pidx].clock {
            let edge = match clk.edge {
                sv_semantic::sva_ir::SvaEdge::Negedge => Edge::Negedge,
                sv_semantic::sva_ir::SvaEdge::AnyEdge => Edge::AnyEdge,
                sv_semantic::sva_ir::SvaEdge::Posedge => Edge::Posedge,
            };
            if let Some(sig) = prop_expr_values.get(clk.signal.0 as usize).copied().flatten() {
                let iff = clk.iff.and_then(|e| prop_expr_values.get(e.0 as usize).copied().flatten());
                let cspec = ClockSpec { signal: sig, edge, iff };
                for sid in sids {
                    lowerer.builder.states[sid.0 as usize].clock = Some(cspec);
                }
            }
        }
    }
    if !lowerer.builder.diags.is_empty() {
        return classify_diags_redacted(trees, &design.files, lowerer.builder.diags);
    }

    // Pass 5: bit-level driver interval resolution (multi-driver slice merging, overlap errors, undriven bits).
    // The path condition of a property in procedural code, matched by where it stands.
    let property_enables: Vec<Option<ValueId>> = properties
        .iter()
        .enumerate()
        .map(|(idx, p)| {
            let raw_en = unrolled_enables.get(idx).copied().flatten().or_else(|| {
                lowerer
                    .proc_assert_enables
                    .iter()
                    .find(|(inst, scope, loc, _)| *inst == p.instance && *scope == p.scope_prefix && *loc == p.loc)
                    .map(|e| e.3)
            });
            // Always reached: no condition to keep.
            raw_en.filter(|&en| !lowerer.builder.const_cval(en).is_some_and(|c| c.known() && c.is_true()))
        })
        .collect();
    let mut read_by_properties = prop_expr_values.clone();
    read_by_properties.extend(prop_expr_values_clocked.iter().map(|&(_, _, v)| Some(v)));
    read_by_properties.extend(property_enables.iter().copied());
    resolve_all_signals(&lowerer.slots, &lowerer.net_equivs, &mut lowerer.builder, &read_by_properties);
    if !lowerer.builder.diags.is_empty() {
        return classify_diags_redacted(trees, &design.files, lowerer.builder.diags);
    }

    let mut symbol_values: Vec<(SymbolId, ValueId)> = lowerer
        .sym_slots
        .iter()
        .filter_map(|(&sid, slot)| match slot {
            ObjSlot::Packed(sidx) => Some((sid, lowerer.slot_placeholders[*sidx])),
            _ => None,
        })
        .collect();
    symbol_values.sort_by_key(|(sid, _)| sid.0);

    let property_names = assign_check_and_property_names(
        lowerer.design,
        &mut lowerer.builder.checks,
        &lowerer.check_scopes,
        &properties,
    );

    // Pass 6: Tarjan SCC combinational loop check, alias resolution, and topological compaction.
    match lowerer.builder.finalize(
        sva_arena,
        properties,
        prop_expr_values,
        prop_expr_values_clocked,
        property_enables,
        symbol_values,
    ) {
        Ok(mut netlist) => {
            netlist.property_names = property_names;
            // Record cut points and black-box abstractions configured in `LowerConfig`.
            for u in &netlist.undriven {
                if u.free != FreeKind::Cut {
                    continue;
                }
                let kind = if config.black_box_instances.iter().any(|p| u.signal.starts_with(&format!("{p}."))) {
                    crate::abstraction::AbstractionKind::BlackBoxInstance
                } else if !config.black_box_modules.is_empty()
                    && !config.cut_points.iter().any(|c| u.signal == *c || u.signal.starts_with(&format!("{c}.")))
                {
                    crate::abstraction::AbstractionKind::BlackBoxModule
                } else {
                    crate::abstraction::AbstractionKind::CutPoint
                };
                netlist.abstractions.entries.push(crate::abstraction::AbstractionEntry {
                    kind,
                    target: u.signal.clone(),
                    width: u.hi - u.lo + 1,
                    cut_values: vec![u.value],
                    sound_over_approx: true,
                });
            }
            if config.tristate_contention_checks || config.tristate_floating_checks {
                netlist.add_tristate_checks(config.tristate_contention_checks, config.tristate_floating_checks, 0);
            }
            if config.bbox_array_words.is_some() || config.bbox_array_bits.is_some() {
                netlist.black_box_memories_with_limits(config.bbox_array_words, config.bbox_array_bits);
            }
            if let Some(max_depth) = config.blast_memories_up_to {
                netlist.blast_memories_with_options(
                    max_depth,
                    config.blast_memories_max_bits,
                    &config.blast_memories_exclude,
                );
            }
            if let Some(min_w) = config.bbox_mul_width {
                netlist.black_box_multipliers(min_w);
            }
            LowerOutcome::Lowered(netlist)
        }
        Err(diags) => classify_diags_redacted(trees, &design.files, diags),
    }
}

/// Redacts netlist lowering diagnostics originating inside any IEEE 1735 protected region whose
/// envelope rights forbid source disclosure (`!rights.disclose_source()`).
fn redact_protected_netlist_diags(trees: &[Tree], design_files: &[String], diags: &mut [NetlistDiag]) {
    let mut protected_spans: Vec<(String, u32, u32, &sv_syntax::ProtectRights)> = Vec::new();
    for t in trees {
        for reg in &t.protected_regions {
            if reg.rights.disclose_source() {
                continue;
            }
            let Some(path) = t.files.get(reg.file as usize) else { continue };
            let starts = t.line_starts(reg.file as usize);
            let start_line = starts.partition_point(|&s| s <= reg.start_offset) as u32;
            let end_off = reg.end_offset.max(reg.start_offset);
            let end_line = (starts.partition_point(|&s| s <= end_off) as u32).max(start_line);
            protected_spans.push((path.to_string_lossy().into_owned(), start_line, end_line, &reg.rights));
        }
    }
    if protected_spans.is_empty() {
        return;
    }
    for d in diags {
        let mut matched_rights: Option<&sv_syntax::ProtectRights> = None;
        if d.loc.line > 0 {
            let fname = if !d.file.is_empty() {
                d.file.as_str()
            } else {
                design_files.get(d.loc.file as usize).map_or("", String::as_str)
            };
            if let Some((_, _, _, rights)) =
                protected_spans.iter().find(|(f, s, e, _)| f == fname && d.loc.line >= *s && d.loc.line <= *e)
            {
                matched_rights = Some(*rights);
            }
        }
        if matched_rights.is_none() {
            if let Some((exp_f, exp_line)) = d.loc.expansion {
                let exp_fname = design_files.get(exp_f as usize).map_or("", String::as_str);
                if let Some((_, _, _, rights)) =
                    protected_spans.iter().find(|(f, s, e, _)| f == exp_fname && exp_line >= *s && exp_line <= *e)
                {
                    matched_rights = Some(*rights);
                }
            }
        }
        if let Some(rights) = matched_rights {
            d.loc.column = 0;
            d.message = sv_syntax::redact_protected_message(rights, &d.message);
        }
    }
}

fn classify_diags_redacted(trees: &[Tree], design_files: &[String], mut diags: Vec<NetlistDiag>) -> LowerOutcome {
    redact_protected_netlist_diags(trees, design_files, &mut diags);
    if diags.iter().any(|d| !d.unsupported) {
        LowerOutcome::Error(diags)
    } else {
        LowerOutcome::Unsupported(diags)
    }
}

fn select_top(design: &ElaboratedDesign, config: &LowerConfig) -> Result<InstanceId, NetlistDiag> {
    if design.tops.is_empty() {
        return Err(NetlistDiag {
            loc: Loc::default(),
            file: String::new(),
            message: "no top-level module found to lower".into(),
            unsupported: false,
        });
    }
    if let Some(req) = &config.top {
        for &tid in &design.tops {
            let inst = design.instance(tid);
            if &inst.definition == req || &inst.name == req {
                return Ok(tid);
            }
        }
        return Err(NetlistDiag {
            loc: Loc::default(),
            file: String::new(),
            message: format!("requested top module '{req}' was not elaborated"),
            unsupported: false,
        });
    }
    if design.tops.len() > 1 {
        return Err(NetlistDiag {
            loc: Loc::default(),
            file: String::new(),
            message: "multiple top modules elaborated; specify LowerConfig::top".into(),
            unsupported: false,
        });
    }
    Ok(design.tops[0])
}

impl<'a> DesignLowerer<'a> {
    fn alloc_slot(
        &mut self,
        name: String,
        width: u32,
        signed: bool,
        four_state: bool,
        is_net: bool,
        loc: Loc,
    ) -> usize {
        let placeholder = self.builder.alloc_placeholder(width, signed, four_state, Some(name.clone()), loc);
        let idx = self.slots.len();
        // A cut point names the signal, or an aggregate this slot is a part of.
        let cut = self.config.cut_points.iter().position(|c| {
            name.strip_prefix(c.as_str()).is_some_and(|rest| rest.is_empty() || rest.starts_with(['.', '[']))
        });
        if let Some(i) = cut {
            self.cut_seen.insert(i);
        }
        self.slots.push(SignalSlot {
            name: name.clone(),
            width,
            signed,
            four_state,
            is_net,
            placeholder,
            init: None,
            loc,
            drivers: Vec::new(),
            free: if cut.is_some() { FreeKind::Cut } else { FreeKind::Undriven },
            pull: None,
            wired_op: None,
            top_inout: None,
        });
        std::rc::Rc::make_mut(&mut self.slot_placeholders).push(placeholder);
        self.builder.traces.push(TraceSignal { name, width, signed, four_state, value: placeholder, loc });
        idx
    }

    /// Fill [`Self::boxed`] from the configuration. Instances inside a black box are not
    /// visited, so only the outermost one is recorded.
    fn mark_black_boxes(&mut self, top_id: InstanceId) -> Result<(), NetlistDiag> {
        let cfg = self.config;
        if cfg.black_box_modules.is_empty() && cfg.black_box_instances.is_empty() {
            return Ok(());
        }
        let fail =
            |message: String| NetlistDiag { loc: Loc::default(), file: String::new(), message, unsupported: false };
        let (mut seen_m, mut seen_i) = (FxSet::default(), FxSet::default());
        let mut stack = vec![top_id];
        while let Some(id) = stack.pop() {
            let inst = self.design.instance(id);
            let by_module = cfg.black_box_modules.iter().position(|m| *m == inst.definition);
            let by_path = cfg.black_box_instances.iter().position(|p| *p == inst.path);
            if let Some(i) = by_module {
                seen_m.insert(i);
            }
            if let Some(i) = by_path {
                seen_i.insert(i);
            }
            if by_module.is_some() || by_path.is_some() {
                if id == top_id {
                    return Err(fail(format!("the top module '{}' cannot be a black box", inst.definition)));
                }
                self.boxed.insert(id);
            } else {
                stack.extend(inst.children.iter().copied());
            }
        }
        if let Some((_, m)) = cfg.black_box_modules.iter().enumerate().find(|(i, _)| !seen_m.contains(i)) {
            return Err(fail(format!("black box '{m}': the design has no instance of that module")));
        }
        if let Some((_, p)) = cfg.black_box_instances.iter().enumerate().find(|(i, _)| !seen_i.contains(i)) {
            return Err(fail(format!("black box '{p}' is not an instance of the design")));
        }
        Ok(())
    }

    /// A black box: its ports only. Each output is a free value (a cut point), and each `inout`
    /// contributes unconstrained `(bb$oe, bb$out)` tri-state cut-points to its connected net.
    fn alloc_black_box(&mut self, inst_id: InstanceId) {
        if self.design.instance(inst_id).is_blackbox_stub {
            return;
        }
        let ports = self.design.instance(inst_id).ports.clone();
        for sid in ports {
            let sym = self.design.symbol(sid);
            let first_slot = self.slots.len();
            self.alloc_symbol(sid, false);
            let SymbolKind::Port { dir: dir @ (PortDir::Output | PortDir::Inout), .. } = sym.kind else {
                continue;
            };
            if self.slots.len() == first_slot && self.builder.diags.is_empty() {
                self.builder.unsup(
                    sym.loc,
                    format!("{} port '{}' of a black box is not a packed value", dir.as_str(), sym.full_path),
                );
            }
            if dir == PortDir::Output {
                for slot in &mut self.slots[first_slot..] {
                    slot.free = FreeKind::Cut;
                }
            } else {
                let end_slot = self.slots.len();
                for sidx in first_slot..end_slot {
                    let w = self.slots[sidx].width;
                    let four = self.slots[sidx].four_state;
                    let loc = self.slots[sidx].loc;
                    let base_name = self.slots[sidx].name.clone();
                    let oe_sig = format!("{base_name}$oe");
                    let out_sig = format!("{base_name}$out");
                    let oe_uid = self.builder.undriven.len();
                    let oe_val =
                        self.builder.alloc_raw(w, false, false, BuildKind::Undriven(oe_uid), Some(oe_sig.clone()), loc);
                    self.builder.undriven.push(UndrivenSlice {
                        signal: oe_sig,
                        hi: w - 1,
                        lo: 0,
                        value: oe_val,
                        loc,
                        free: FreeKind::Cut,
                    });
                    let out_uid = self.builder.undriven.len();
                    let out_val = self.builder.alloc_raw(
                        w,
                        false,
                        four,
                        BuildKind::Undriven(out_uid),
                        Some(out_sig.clone()),
                        loc,
                    );
                    self.builder.undriven.push(UndrivenSlice {
                        signal: out_sig,
                        hi: w - 1,
                        lo: 0,
                        value: out_val,
                        loc,
                        free: FreeKind::Cut,
                    });
                    let en = if w == 1 { TriEnable::Bit(oe_val) } else { TriEnable::Mask(oe_val) };
                    self.slots[sidx].add_tristate_driver(0, w - 1, out_val, en, DriverKind::BlackBoxInout, loc);
                }
            }
        }
    }

    fn alloc_instance_recursive(&mut self, inst_id: InstanceId, is_top: bool) {
        if self.boxed.contains(&inst_id) {
            self.alloc_black_box(inst_id);
            return;
        }
        let inst = self.design.instance(inst_id);
        let syms = inst.symbols.clone();
        let children = inst.children.clone();

        for sid in syms {
            let sym = self.design.symbol(sid);
            let first_slot = self.slots.len();
            let free = self.free_attr(sym.decl_node);
            self.alloc_symbol(sid, is_top);
            if free != FreeKind::Undriven {
                // (A cut point wins over the attribute: both make the signal free.)
                for slot in self.slots[first_slot..].iter_mut().filter(|s| s.free != FreeKind::Cut) {
                    slot.free = free;
                }
            }
        }

        for cid in children {
            self.alloc_instance_recursive(cid, false);
        }
    }

    /// `(* anyseq *)` / `(* anyconst *)` on a declaration, or `rand` / `const rand` inside a `checker`.
    fn free_attr(&mut self, decl: (usize, NodeId)) -> FreeKind {
        if self.free_attrs.is_none() {
            let mut map = FxMap::default();
            for (ti, t) in self.trees.iter().enumerate() {
                let mut chk_end: Option<u32> = None;
                for n in t.preorder() {
                    if let Some(hi) = chk_end {
                        if t.token_bounds(n).is_some_and(|(lo, _)| lo > hi) {
                            chk_end = None;
                        }
                    }
                    if t.kind(n) == SyntaxKind::CheckerDecl {
                        chk_end = t.token_bounds(n).map(|(_, hi)| hi);
                        continue;
                    }
                    if t.kind(n) != SyntaxKind::DataDecl {
                        continue;
                    }
                    let mut free = FreeKind::Undriven;
                    if chk_end.is_some() {
                        let own: Vec<&str> = t
                            .node(n)
                            .children
                            .iter()
                            .filter_map(|c| match *c {
                                Child::Token(i) => Some(&*t.tokens[i as usize].text),
                                _ => None,
                            })
                            .collect();
                        if own.contains(&"rand") {
                            free = if own.contains(&"const") { FreeKind::AnyConst } else { FreeKind::AnySeq };
                        }
                    }
                    for a in t.children(n).filter(|&c| t.kind(c) == SyntaxKind::Attribute) {
                        for spec in t.children(a) {
                            match t.bare_text(spec).split('=').next().unwrap_or("").trim() {
                                "anyconst" => free = FreeKind::AnyConst,
                                "anyseq" => free = FreeKind::AnySeq,
                                _ => {}
                            }
                        }
                    }
                    if free != FreeKind::Undriven {
                        for d in t.children(n).filter(|&c| t.kind(c) == SyntaxKind::Declarator) {
                            map.insert((ti, d), free);
                        }
                    }
                }
            }
            self.free_attrs = Some(map);
        }
        self.free_attrs.as_ref().and_then(|m| m.get(&decl).copied()).unwrap_or_default()
    }

    /// The value of a parameter of an unpacked type (a lookup table), from its
    /// initializer: a tree of constants. `None` when any element does not fold.
    fn const_aggregate_param(&mut self, sid: SymbolId) -> Option<ObjSlot> {
        let sym = self.design.symbol(sid);
        let (tree_idx, init_node) = sym.init_node?;
        if sym.ty.is_packed() {
            return None;
        }
        let gen_consts = self.collect_scope_gen_consts(sym.instance, &sym.init_scope_prefix);
        let mut arena = ExprArena::new();
        let mut binder =
            ExprBinder::new(self.trees, self.design, sym.instance, &sym.init_scope_prefix, &gen_consts, &mut arena);
        let eid = binder.bind_assigned(tree_idx, init_node, &sym.ty);
        self.flush_expr_diags(binder.diags);
        let val = self.eval_comb_expr(&arena, eid?)?;
        self.const_slot_of(&val)
    }

    fn const_slot_of(&self, val: &ObjVal) -> Option<ObjSlot> {
        Some(match val {
            ObjVal::Packed(v) => {
                let cv = self.builder.const_cval(*v)?.clone();
                let four = !cv.known();
                ObjSlot::Const(cv, four)
            }
            ObjVal::Struct(fields) => ObjSlot::Struct(
                fields.iter().map(|(n, f)| Some((n.clone(), self.const_slot_of(f)?))).collect::<Option<_>>()?,
            ),
            ObjVal::Elems { left, right, elems } => ObjSlot::Elems {
                left: *left,
                right: *right,
                elems: elems.iter().map(|e| self.const_slot_of(e)).collect::<Option<_>>()?,
            },
            ObjVal::Memory(_) => return None,
        })
    }

    fn alloc_symbol(&mut self, sid: SymbolId, is_top: bool) {
        {
            let sym = self.design.symbol(sid);
            if !matches!(sym.kind, SymbolKind::Port { .. }) && self.in_translate_off(sym.loc) {
                return;
            }
            if let RtlType::NonSynthesizable(reason) = &sym.ty {
                self.builder.err(sym.loc, format!("signal '{}' has non-synthesizable type '{reason}'", sym.full_path));
                return;
            }
            if matches!(sym.ty, RtlType::Event) {
                if self.design.instance(sym.instance).is_checker && matches!(sym.kind, SymbolKind::Port { .. }) {
                    return;
                }
                self.builder.unsup(sym.loc, format!("named event '{}' is not synthesizable in RTL", sym.full_path));
                return;
            }
            if matches!(sym.ty, RtlType::Interface { .. }) {
                // Interface port handles resolve through `resolve_interface_port` to concrete interface symbols.
                return;
            }

            match &sym.kind {
                SymbolKind::Param { .. } | SymbolKind::Genvar => {
                    if !sym.ty.is_packed() {
                        if let Some(slot) = self.const_aggregate_param(sid) {
                            std::rc::Rc::make_mut(&mut self.sym_slots).insert(sid, slot);
                            return;
                        }
                        if let Some(cv) = sym.cval.as_ref().and_then(|c| slice_cval_to_const_slot(&sym.ty, c)) {
                            std::rc::Rc::make_mut(&mut self.sym_slots).insert(sid, cv);
                            return;
                        }
                        self.builder.err(sym.loc, format!("parameter '{}' has no constant value", sym.full_path));
                        return;
                    }
                    let Some(cv) = sym.cval.clone() else {
                        self.builder.err(sym.loc, format!("parameter '{}' has no constant value", sym.full_path));
                        return;
                    };
                    std::rc::Rc::make_mut(&mut self.sym_slots).insert(sid, ObjSlot::Const(cv, sym.ty.is_four_state()));
                }
                SymbolKind::Port { dir, is_net } => {
                    if *dir == PortDir::Ref {
                        self.builder.unsup(
                            sym.loc,
                            format!("{} port '{}' is not supported in RTL netlist", dir.as_str(), sym.full_path),
                        );
                        return;
                    }
                    if *dir == PortDir::Inout && !*is_net {
                        self.builder
                            .err(sym.loc, format!("inout port '{}' must be a net type, not a variable", sym.full_path));
                        return;
                    }
                    let port_net_kw = self.design.port_net_types.get(&sid).cloned();
                    let port_is_net = if is_top && *dir == PortDir::Input { false } else { *is_net };
                    let top_dir = is_top.then_some(*dir);
                    let first_slot = self.slots.len();
                    if let Some(obj_slot) = self.alloc_type_slot(
                        Some(sid),
                        &sym.full_path,
                        &sym.name,
                        &sym.ty,
                        port_is_net,
                        top_dir,
                        sym.loc,
                    ) {
                        if let Some(ref kw) = port_net_kw {
                            match kw.as_str() {
                                "tri0" | "tri1" => {
                                    let pull_hi = kw == "tri1";
                                    for slot in &mut self.slots[first_slot..] {
                                        slot.pull = Some(pull_hi);
                                    }
                                }
                                "wand" | "triand" => {
                                    for slot in &mut self.slots[first_slot..] {
                                        slot.wired_op = Some(NetOp::And);
                                    }
                                }
                                "wor" | "trior" => {
                                    for slot in &mut self.slots[first_slot..] {
                                        slot.wired_op = Some(NetOp::Or);
                                    }
                                }
                                _ => {}
                            }
                        }
                        std::rc::Rc::make_mut(&mut self.sym_slots).insert(sid, obj_slot);
                    }
                }
                SymbolKind::Var => {
                    if let Some(obj_slot) =
                        self.alloc_type_slot(Some(sid), &sym.full_path, &sym.name, &sym.ty, false, None, sym.loc)
                    {
                        std::rc::Rc::make_mut(&mut self.sym_slots).insert(sid, obj_slot);
                    }
                }
                SymbolKind::Net { net_type } => {
                    let net_kw = net_type.clone();
                    let first_slot = self.slots.len();
                    if let Some(obj_slot) =
                        self.alloc_type_slot(Some(sid), &sym.full_path, &sym.name, &sym.ty, true, None, sym.loc)
                    {
                        match net_kw.as_str() {
                            "tri0" | "tri1" => {
                                let pull_hi = net_kw == "tri1";
                                for slot in &mut self.slots[first_slot..] {
                                    slot.pull = Some(pull_hi);
                                }
                            }
                            "wand" | "triand" => {
                                for slot in &mut self.slots[first_slot..] {
                                    slot.wired_op = Some(NetOp::And);
                                }
                            }
                            "wor" | "trior" => {
                                for slot in &mut self.slots[first_slot..] {
                                    slot.wired_op = Some(NetOp::Or);
                                }
                            }
                            _ => {}
                        }
                        std::rc::Rc::make_mut(&mut self.sym_slots).insert(sid, obj_slot);
                    }
                }
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn alloc_type_slot(
        &mut self,
        sym_id: Option<SymbolId>,
        full_path: &str,
        port_rel_name: &str,
        ty: &RtlType,
        is_net: bool,
        top_port_dir: Option<PortDir>,
        loc: Loc,
    ) -> Option<ObjSlot> {
        if !validate_rtl_type(&mut self.builder, full_path, ty, loc) {
            return None;
        }
        if let Some((w, s, four)) = ty.integral_shape() {
            let sidx = self.alloc_slot(full_path.to_string(), w, s, four, is_net, loc);
            if let Some(dir) = top_port_dir {
                match dir {
                    PortDir::Input => {
                        let pidx = self.builder.inputs.len();
                        let in_val = self.builder.alloc_raw(
                            w,
                            s,
                            four,
                            BuildKind::Input(pidx),
                            Some(port_rel_name.to_string()),
                            loc,
                        );
                        self.builder.inputs.push(PortInput {
                            name: port_rel_name.to_string(),
                            width: w,
                            signed: s,
                            four_state: four,
                            value: in_val,
                            loc,
                        });
                        self.slots[sidx].add_driver(0, w - 1, in_val, DriverKind::InputPort, loc);
                    }
                    PortDir::Output => {
                        let out_val = self.slot_placeholders[sidx];
                        self.builder.outputs.push(PortOutput {
                            name: port_rel_name.to_string(),
                            width: w,
                            signed: s,
                            four_state: four,
                            value: out_val,
                            loc,
                        });
                    }
                    PortDir::Inout => {
                        let in_name = format!("{port_rel_name}$in");
                        let pidx = self.builder.inputs.len();
                        let in_val =
                            self.builder.alloc_raw(w, s, four, BuildKind::Input(pidx), Some(in_name.clone()), loc);
                        self.builder.inputs.push(PortInput {
                            name: in_name,
                            width: w,
                            signed: s,
                            four_state: four,
                            value: in_val,
                            loc,
                        });
                        self.slots[sidx].top_inout =
                            Some(TopInoutSplit { port_rel_name: port_rel_name.to_string(), in_val });
                    }
                    _ => {}
                }
            }
            return Some(ObjSlot::Packed(sidx));
        }

        match ty {
            RtlType::UnpackedStruct { fields, .. } => {
                let mut out_fields = Vec::with_capacity(fields.len());
                for (fname, fty) in fields {
                    let sub_full = format!("{full_path}.{fname}");
                    let sub_port = format!("{port_rel_name}.{fname}");
                    let sub_slot = self.alloc_type_slot(None, &sub_full, &sub_port, fty, is_net, top_port_dir, loc)?;
                    out_fields.push((fname.clone(), sub_slot));
                }
                Some(ObjSlot::Struct(out_fields))
            }
            RtlType::UnpackedArray { elem, dims } if !dims.is_empty() => {
                let (left, right) = dims[0];
                let min_b = left.min(right);
                let max_b = left.max(right);
                let depth_u128 = (max_b - min_b).unsigned_abs() + 1;
                if depth_u128 > u32::MAX as u128 {
                    self.builder.unsup(loc, format!("unpacked array '{full_path}' exceeds maximum depth"));
                    return None;
                }
                let depth = depth_u128 as u32;

                if sym_id.is_some_and(|s| self.eligible_memories.contains(&s))
                    && top_port_dir.is_none()
                    && !is_net
                    && dims.len() == 1
                {
                    if let Some((w, s, four)) = elem.integral_shape() {
                        let mid = MemId(self.builder.memories.len() as u32);
                        self.builder.memories.push(Memory {
                            id: mid,
                            name: full_path.to_string(),
                            width: w,
                            depth,
                            lo_idx: min_b,
                            hi_idx: max_b,
                            signed: s,
                            four_state: four,
                            init: Vec::new(),
                            default_init: None,
                            writes: Vec::new(),
                            loc,
                        });
                        return Some(ObjSlot::Memory(mid));
                    }
                }

                let total_elems = total_unpacked_elems(ty);
                if total_elems.is_none_or(|n| n > 4096) {
                    self.builder
                        .unsup(loc, format!("scalarized unpacked array '{full_path}' exceeds maximum 4096 elements"));
                    return None;
                }

                let sub_ty = if dims.len() > 1 {
                    RtlType::UnpackedArray { elem: elem.clone(), dims: dims[1..].to_vec() }
                } else {
                    (**elem).clone()
                };
                let mut elems = Vec::with_capacity(depth as usize);
                for offset in 0..(depth as i128) {
                    let idx = min_b + offset;
                    let sub_full = format!("{full_path}[{idx}]");
                    let sub_port = format!("{port_rel_name}[{idx}]");
                    elems.push(self.alloc_type_slot(None, &sub_full, &sub_port, &sub_ty, is_net, top_port_dir, loc)?);
                }
                Some(ObjSlot::Elems { left, right, elems })
            }
            _ => {
                self.builder.unsup(loc, format!("unsupported signal type on '{full_path}'"));
                None
            }
        }
    }

    fn collect_initializers_recursive(&mut self, inst_id: InstanceId) {
        if self.boxed.contains(&inst_id) {
            return;
        }
        let inst = self.design.instance(inst_id);
        let syms = inst.symbols.clone();
        let items = inst.items.clone();
        let children = inst.children.clone();

        // 1. Declaration initializers (`logic [3:0] q = 4'd1;`).
        for sid in syms {
            let sym = self.design.symbol(sid);
            if !matches!(sym.kind, SymbolKind::Port { .. }) && self.in_translate_off(sym.loc) {
                continue;
            }
            if matches!(sym.kind, SymbolKind::Param { .. } | SymbolKind::Genvar) {
                continue;
            }
            let net_kw_opt = match &sym.kind {
                SymbolKind::Net { net_type } => Some(net_type.as_str()),
                SymbolKind::Port { .. } => self.design.port_net_types.get(&sid).map(|s| s.as_str()),
                _ => None,
            };
            if let Some(net_type @ ("supply0" | "supply1")) = net_kw_opt {
                if let Some(ObjSlot::Packed(sidx)) = self.sym_slots.get(&sid).cloned() {
                    let w = self.slots[sidx].width;
                    let cv = CVal::new(w, false, if net_type == "supply1" { -1 } else { 0 });
                    let v = self.builder.alloc_const(cv, true, sym.loc);
                    self.slots[sidx].add_driver(0, w - 1, v, DriverKind::ContinuousAssign, sym.loc);
                }
            }
            let Some((init_tree, init_node)) = sym.init_node else {
                // Propagate unpacked struct member defaults to uninitialized variable declarations (IEEE §7.2.2)
                // and apply IEEE 1800-2023 §6.8 Table 6-7 zero defaults to uninitialized 2-state variables.
                if matches!(
                    sym.kind,
                    SymbolKind::Var | SymbolKind::Port { dir: PortDir::Output | PortDir::Inout, is_net: false }
                ) {
                    if let Some(slot) = self.sym_slots.get(&sid).cloned() {
                        let ty = sym.ty.clone();
                        let scope_prefix = sym.init_scope_prefix.clone();
                        self.apply_type_defaults_to_slot(inst_id, &slot, &ty, &scope_prefix);
                        if self.config.two_state_init == TwoStateInitPolicy::IeeeZero {
                            self.apply_two_state_zero_defaults(&slot);
                        }
                    }
                }
                continue;
            };
            if matches!(sym.kind, SymbolKind::Port { dir: PortDir::Input, .. }) {
                // Input port default value is stitched by `stitch_child_ports` when unconnected.
                continue;
            }
            let Some(slot) = self.sym_slots.get(&sid).cloned() else { continue };
            if sym.is_net_with_init() {
                // `wire [3:0] w = a + b;` is an implicit continuous assignment per IEEE 1800 §10.3.1!
                self.lower_net_decl_assign(inst_id, sid, &slot, init_tree, init_node, &sym.init_scope_prefix, sym.loc);
                continue;
            }
            // Variable declaration initializer: record constant initial value!
            if let (Some(cv), ObjSlot::Packed(_)) = (&sym.cval, &slot) {
                self.apply_const_init_to_slot(&slot, cv);
            } else {
                self.eval_decl_init_expr(inst_id, &slot, &sym.ty, init_tree, init_node, &sym.init_scope_prefix);
            }
        }

        // 2. `initial` blocks (`initial q = 4'd5;`, `initial begin ... end`).
        for item in items {
            if self.in_translate_off(item.loc) {
                continue;
            }
            if item.kind == ElabItemKind::ProceduralBlock {
                let t = &self.trees[item.tree];
                let kw = own_first_tok(t, item.node).unwrap_or("");
                if kw == "initial" {
                    self.exec_initial_block(inst_id, &item);
                }
            }
        }

        for cid in children {
            self.collect_initializers_recursive(cid);
        }
    }

    fn apply_const_init_to_slot(&mut self, slot: &ObjSlot, cv: &CVal) {
        if let ObjSlot::Packed(sidx) = slot {
            let w = self.slots[*sidx].width;
            let s = self.slots[*sidx].signed;
            self.slots[*sidx].init = Some(cv.cast(w, s));
        }
    }

    fn apply_two_state_zero_defaults(&mut self, slot: &ObjSlot) {
        match slot {
            ObjSlot::Packed(sidx) => {
                let s = &mut self.slots[*sidx];
                if !s.is_net && !s.four_state && s.free == FreeKind::Undriven && s.init.is_none() {
                    s.init = Some(CVal::new(s.width, s.signed, 0));
                }
            }
            ObjSlot::Struct(fields) => {
                for (_, fslot) in fields {
                    self.apply_two_state_zero_defaults(fslot);
                }
            }
            ObjSlot::Elems { elems, .. } => {
                for eslot in elems {
                    self.apply_two_state_zero_defaults(eslot);
                }
            }
            ObjSlot::Memory(mid) => {
                let m = &mut self.builder.memories[mid.0 as usize];
                if !m.four_state && m.default_init.is_none() {
                    m.default_init = Some(CVal::new(m.width, m.signed, 0));
                }
            }
            ObjSlot::Const(..) => {}
        }
    }

    pub(crate) fn apply_type_defaults_to_slot(
        &mut self,
        inst_id: InstanceId,
        slot: &ObjSlot,
        ty: &RtlType,
        scope_prefix: &str,
    ) {
        match (slot, ty) {
            (ObjSlot::Struct(sfields), RtlType::UnpackedStruct { is_union: false, fields, defaults, .. }) => {
                for (idx, (fname, fslot)) in sfields.iter().enumerate() {
                    let Some((_, fty)) = fields.iter().find(|(n, _)| n == fname) else { continue };
                    if let Some(Some(def)) = defaults.get(idx) {
                        if let Some(cv) = &def.cval {
                            if fty.is_packed() {
                                self.apply_const_init_to_slot(fslot, cv);
                                continue;
                            }
                        }
                        self.eval_decl_init_expr(inst_id, fslot, fty, def.expr.0, def.expr.1, scope_prefix);
                    } else {
                        self.apply_type_defaults_to_slot(inst_id, fslot, fty, scope_prefix);
                    }
                }
            }
            (ObjSlot::Elems { elems, .. }, RtlType::UnpackedArray { elem, dims }) if !dims.is_empty() => {
                let sub_ty = if dims.len() > 1 {
                    RtlType::UnpackedArray { elem: elem.clone(), dims: dims[1..].to_vec() }
                } else {
                    (**elem).clone()
                };
                for eslot in elems {
                    self.apply_type_defaults_to_slot(inst_id, eslot, &sub_ty, scope_prefix);
                }
            }
            _ => {}
        }
    }

    fn eval_decl_init_expr(
        &mut self,
        inst_id: InstanceId,
        slot: &ObjSlot,
        ty: &RtlType,
        tree_idx: usize,
        node: NodeId,
        scope_prefix: &str,
    ) {
        let gen_consts = self.collect_scope_gen_consts(inst_id, scope_prefix);
        let mut arena = ExprArena::new();
        let mut binder = ExprBinder::new(self.trees, self.design, inst_id, scope_prefix, &gen_consts, &mut arena);
        let loc = binder.loc_of(tree_idx, node);
        let Some(eid) = binder.bind_assigned(tree_idx, node, ty) else {
            if binder.diags.is_empty() {
                self.builder.unsup(loc, "unsupported variable declaration initializer");
            } else {
                self.flush_expr_diags(binder.diags);
            }
            return;
        };
        self.flush_expr_diags(binder.diags);
        self.apply_bound_init_to_slot(&arena, eid, slot, ty);
    }

    pub(crate) fn apply_bound_init_to_slot(&mut self, arena: &ExprArena, eid: ExprId, slot: &ObjSlot, ty: &RtlType) {
        let be = arena.get(eid);
        if let Some(cv) = &be.cval {
            self.apply_const_init_to_slot(slot, cv);
            return;
        }
        if let ExprKind::AssignPattern(entries) = &be.kind {
            match slot {
                ObjSlot::Struct(fields) => {
                    let (ty_fields, ty_defaults) = match ty {
                        RtlType::UnpackedStruct { fields: tf, defaults: td, .. } => (tf.as_slice(), td.as_slice()),
                        _ => (&[][..], &[][..]),
                    };
                    for (idx, (fname, fslot)) in fields.iter().enumerate() {
                        let fty = ty_fields.iter().find(|(n, _)| n == fname).map(|(_, t)| t).unwrap_or(&RtlType::Void);
                        if let Some((_, sub_e)) = entries
                            .iter()
                            .find(|(k, _)| k.as_deref() == Some(fname.as_str()))
                            .or_else(|| entries.get(idx))
                        {
                            self.apply_bound_init_to_slot(arena, *sub_e, fslot, fty);
                        } else if let Some(Some(def)) = ty_defaults.get(idx) {
                            if let Some(cv) = &def.cval {
                                self.apply_const_init_to_slot(fslot, cv);
                            }
                        } else {
                            self.builder.unsup(be.loc, format!("missing field '{fname}' in declaration initializer"));
                        }
                    }
                }
                ObjSlot::Elems { left, right, elems } => {
                    let sub_ty = match ty {
                        RtlType::UnpackedArray { elem, dims } if dims.len() > 1 => {
                            RtlType::UnpackedArray { elem: elem.clone(), dims: dims[1..].to_vec() }
                        }
                        RtlType::UnpackedArray { elem, .. } => (**elem).clone(),
                        _ => RtlType::Void,
                    };
                    let rev = *left > *right;
                    for (idx, eslot) in elems.iter().enumerate() {
                        let src_idx = if rev { entries.len().saturating_sub(1 + idx) } else { idx };
                        if let Some((_, sub_e)) = entries.get(src_idx) {
                            self.apply_bound_init_to_slot(arena, *sub_e, eslot, &sub_ty);
                        } else {
                            self.builder.unsup(be.loc, "insufficient elements in array declaration initializer");
                        }
                    }
                }
                ObjSlot::Memory(mid) => {
                    let rev =
                        matches!(ty, RtlType::UnpackedArray { dims, .. } if dims.first().is_some_and(|(l, r)| l > r));
                    let m_depth = self.builder.memories[mid.0 as usize].depth;
                    for (idx, (_, sub_e)) in entries.iter().enumerate() {
                        let sub_node = arena.get(*sub_e);
                        let Some(cv) = &sub_node.cval else {
                            self.builder.unsup(
                                sub_node.loc,
                                "non-constant element in memory declaration initializer is not supported",
                            );
                            return;
                        };
                        let m = &mut self.builder.memories[mid.0 as usize];
                        if (idx as u32) < m.depth {
                            let phys_off = if rev { (m_depth - 1) - (idx as u32) } else { idx as u32 };
                            let casted = cv.cast(m.width, m.signed);
                            m.init.retain(|(i, _)| *i != phys_off);
                            m.init.push((phys_off, casted));
                        }
                    }
                    self.builder.memories[mid.0 as usize].init.sort_by_key(|(off, _)| *off);
                }
                _ => {
                    self.builder.unsup(be.loc, "unsupported aggregate declaration initializer");
                }
            }
            return;
        }
        self.builder.unsup(be.loc, "non-constant variable declaration initializer is not supported in RTL netlist");
    }

    #[allow(clippy::too_many_arguments)]
    fn lower_net_decl_assign(
        &mut self,
        inst_id: InstanceId,
        sid: SymbolId,
        slot: &ObjSlot,
        tree_idx: usize,
        init_node: NodeId,
        scope_prefix: &str,
        loc: Loc,
    ) {
        let ty = self.design.symbol(sid).ty.clone();
        let gen_consts = self.collect_scope_gen_consts(inst_id, scope_prefix);
        let mut arena = ExprArena::new();
        let mut binder = ExprBinder::new(self.trees, self.design, inst_id, scope_prefix, &gen_consts, &mut arena);
        let Some(eid) = binder.bind_assigned(tree_idx, init_node, &ty) else {
            self.flush_expr_diags(binder.diags);
            return;
        };
        self.flush_expr_diags(binder.diags);
        if expr_may_contain_z(&arena, eid) {
            let Some(tri_val) = self.eval_tristate_rhs(&arena, eid) else { return };
            self.drive_obj_slot_tristate(slot, tri_val, DriverKind::ContinuousAssign, loc);
            return;
        }
        let Some(rhs_val) = self.eval_comb_expr(&arena, eid) else { return };
        self.drive_obj_slot(slot, rhs_val, DriverKind::ContinuousAssign, loc);
    }

    fn lower_instance_recursive(&mut self, inst_id: InstanceId) {
        // A black box: its parent has connected its ports; nothing inside is lowered.
        if self.boxed.contains(&inst_id) {
            return;
        }
        let inst = self.design.instance(inst_id);
        let items = inst.items.clone();
        let children = inst.children.clone();

        // 1. Stitch ports for every child instance.
        for &cid in &children {
            self.stitch_child_ports(inst_id, cid);
        }

        // 2. Lower active items in this instance.
        for item in &items {
            if self.in_translate_off(item.loc) {
                continue;
            }
            match item.kind {
                ElabItemKind::ContinuousAssign => self.lower_continuous_assign(inst_id, item),
                ElabItemKind::ProceduralBlock => self.lower_procedural_block(inst_id, item),
                ElabItemKind::AssertStmt => self.lower_module_immediate_assert(inst_id, item),
                ElabItemKind::GateInst => self.lower_gate_inst(inst_id, item),
                ElabItemKind::UdpInst => self.lower_udp_inst(inst_id, item),
                ElabItemKind::NetAlias => self.lower_net_alias(inst_id, item),
                _ => {}
            }
        }

        // 3. Recurse into children.
        for cid in children {
            self.lower_instance_recursive(cid);
        }
    }

    pub(crate) fn drive_obj_slot(&mut self, slot: &ObjSlot, val: ObjVal, kind: DriverKind, loc: Loc) {
        match (slot, val) {
            (ObjSlot::Packed(sidx), ObjVal::Packed(v)) => {
                let w = self.slots[*sidx].width;
                let resized = self.builder.resize_val(v, w, false, self.slots[*sidx].signed, loc);
                self.slots[*sidx].add_driver(0, w - 1, resized, kind, loc);
            }
            (ObjSlot::Struct(sfields), ObjVal::Struct(vfields)) => {
                for (fname, fslot) in sfields {
                    if let Some((_, fv)) = vfields.iter().find(|(n, _)| n == fname) {
                        self.drive_obj_slot(fslot, fv.clone(), kind, loc);
                    }
                }
            }
            (
                ObjSlot::Elems { left: sl, right: sr, elems: selems },
                ObjVal::Elems { left: vl, right: vr, elems: mut velems },
            ) => {
                // IEEE 1800-2023 §7.6 / §23.3.3.6: unpacked array assignment and port connections
                // copy in left-to-right element order. Because `Elems` stores elements in ascending
                // SV index order (`min(left, right)..=max(left, right)`), reverse when directions differ.
                if (*sl > *sr) != (vl > vr) {
                    velems.reverse();
                }
                for (es, ev) in selems.iter().zip(velems) {
                    self.drive_obj_slot(es, ev, kind, loc);
                }
            }
            _ => {
                self.builder.err(loc, "incompatible aggregate port/continuous connection");
            }
        }
    }

    pub(crate) fn read_slot_obj(&mut self, slot: &ObjSlot, loc: Loc) -> ObjVal {
        match slot {
            ObjSlot::Packed(sidx) => ObjVal::Packed(self.slot_placeholders[*sidx]),
            ObjSlot::Const(cv, four) => ObjVal::Packed(self.builder.alloc_const(cv.clone(), *four, loc)),
            ObjSlot::Struct(fields) => {
                ObjVal::Struct(fields.iter().map(|(n, fs)| (n.clone(), self.read_slot_obj(fs, loc))).collect())
            }
            ObjSlot::Elems { left, right, elems } => ObjVal::Elems {
                left: *left,
                right: *right,
                elems: elems.iter().map(|es| self.read_slot_obj(es, loc)).collect(),
            },
            ObjSlot::Memory(mid) => ObjVal::Memory(*mid),
        }
    }

    pub(crate) fn coerce_obj_val(&mut self, val: ObjVal, src_ty: &RtlType, dst_ty: &RtlType, loc: Loc) -> ObjVal {
        match (val, src_ty.integral_shape(), dst_ty.integral_shape()) {
            (ObjVal::Packed(v), Some((_, src_s, _)), Some((dst_w, dst_s, dst_4))) => {
                let resized = self.builder.resize_val(v, dst_w, src_s, dst_s, loc);
                let (_, _, cur_4) = self.builder.node_shape(resized);
                if cur_4 != dst_4 {
                    ObjVal::Packed(self.builder.alloc_op(
                        NetOp::CastFourState { four_state: dst_4 },
                        vec![resized],
                        dst_w,
                        dst_s,
                        dst_4,
                        loc,
                    ))
                } else {
                    ObjVal::Packed(resized)
                }
            }
            (ObjVal::Elems { left: vl, right: vr, mut elems }, _, _) => {
                if let RtlType::UnpackedArray { elem: dst_elem, dims: dst_dims } = dst_ty {
                    if !dst_dims.is_empty() {
                        let (dl, dr) = dst_dims[0];
                        if (vl > vr) != (dl > dr) {
                            elems.reverse();
                        }
                        let sub_dst_ty = if dst_dims.len() > 1 {
                            RtlType::UnpackedArray { elem: dst_elem.clone(), dims: dst_dims[1..].to_vec() }
                        } else {
                            (**dst_elem).clone()
                        };
                        let sub_src_ty = match src_ty {
                            RtlType::UnpackedArray { elem: se, dims: sd } if sd.len() > 1 => {
                                RtlType::UnpackedArray { elem: se.clone(), dims: sd[1..].to_vec() }
                            }
                            RtlType::UnpackedArray { elem: se, .. } => (**se).clone(),
                            _ => sub_dst_ty.clone(),
                        };
                        let coerced_elems =
                            elems.into_iter().map(|e| self.coerce_obj_val(e, &sub_src_ty, &sub_dst_ty, loc)).collect();
                        return ObjVal::Elems { left: dl, right: dr, elems: coerced_elems };
                    }
                }
                ObjVal::Elems { left: vl, right: vr, elems }
            }
            (ObjVal::Struct(fields), _, _) => {
                if let RtlType::UnpackedStruct { fields: dst_fields, .. } = dst_ty {
                    let src_fields = match src_ty {
                        RtlType::UnpackedStruct { fields: sf, .. } => sf.as_slice(),
                        _ => &[],
                    };
                    let coerced_fields = fields
                        .into_iter()
                        .map(|(fname, fval)| {
                            if let Some((_, dfty)) = dst_fields.iter().find(|(n, _)| n == &fname) {
                                let sfty = src_fields.iter().find(|(n, _)| n == &fname).map(|(_, t)| t).unwrap_or(dfty);
                                (fname, self.coerce_obj_val(fval, sfty, dfty, loc))
                            } else {
                                (fname, fval)
                            }
                        })
                        .collect();
                    return ObjVal::Struct(coerced_fields);
                }
                ObjVal::Struct(fields)
            }
            (other, _, _) => other,
        }
    }

    pub(crate) fn eval_comb_expr(&mut self, arena: &ExprArena, eid: ExprId) -> Option<ObjVal> {
        let empty_syms = FxMap::default();
        let empty_locals = FxMap::default();
        let sym_slots = std::rc::Rc::clone(&self.sym_slots);
        let placeholders = std::rc::Rc::clone(&self.slot_placeholders);
        let config = self.config;
        let mut builder = std::mem::replace(&mut self.builder, NetBuilder::new(String::new(), Vec::new()));
        let mut lowerer = ExprLowerer {
            arena,
            config,
            active_clock: None,
            sym_slots: &sym_slots,
            slot_placeholders: &placeholders,
            cur_syms: &empty_syms,
            cur_locals: &empty_locals,
            inliner: self,
        };
        let res = lowerer.lower_any(&mut builder, eid);
        self.builder = builder;
        res
    }

    pub(crate) fn check_modport_lhs_legality(
        &mut self,
        inst_id: InstanceId,
        tree_idx: usize,
        mut lhs_node: NodeId,
        scope_prefix: &str,
        loc: Loc,
    ) {
        let t = &self.trees[tree_idx];
        // Peel outer selects/members down to `MemberExpr(NameExpr(iface_port), signal)`.
        loop {
            match t.kind(lhs_node) {
                SyntaxKind::SelectExpr => {
                    if let Some(base) = t.children(lhs_node).find(|&c| t.kind(c) != SyntaxKind::Attribute) {
                        lhs_node = base;
                        continue;
                    }
                }
                SyntaxKind::MemberExpr => {
                    let Some(base) = t.children(lhs_node).find(|&c| t.kind(c) != SyntaxKind::Attribute) else { break };
                    if t.kind(base) == SyntaxKind::NameExpr {
                        let base_raw = t.bare_text(base);
                        let base_name = base_raw.trim();
                        if let Some(psid) = self.design.instance(inst_id).resolve_lexical(scope_prefix, base_name) {
                            if matches!(self.design.symbol(psid).ty, RtlType::Interface { .. }) {
                                if let Some((iface_id, Some(mp_name))) =
                                    resolve_interface_port(self.trees, self.design, inst_id, psid)
                                {
                                    let field_tok = t
                                        .node(lhs_node)
                                        .children
                                        .iter()
                                        .rev()
                                        .find_map(|c| match *c {
                                            Child::Token(i) if !t.tokens[i as usize].kind.is_trivia() => {
                                                Some(&*t.tokens[i as usize].text)
                                            }
                                            _ => None,
                                        })
                                        .unwrap_or("");
                                    let iface_inst = self.design.instance(iface_id);
                                    if let Some((_, mp_ports)) = iface_inst.modports.iter().find(|(n, _)| n == &mp_name)
                                    {
                                        if let Some((_, pdir)) = mp_ports.iter().find(|(sn, _)| sn == field_tok) {
                                            if *pdir == PortDir::Input {
                                                self.builder.err(
                                                    loc,
                                                    format!(
                                                        "cannot drive signal '{field_tok}' through modport '{mp_name}' (declared input)"
                                                    ),
                                                );
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        break;
                    }
                    lhs_node = base;
                    continue;
                }
                _ => break,
            }
            break;
        }
    }

    pub(crate) fn reject_tristate_z(&mut self, arena: &ExprArena, eid: ExprId) -> bool {
        let e = arena.get(eid);
        if let Some(cv) = &e.cval {
            for bit in 0..cv.w {
                if cv.bit_state(bit) == sv_semantic::BitState::Z {
                    self.builder.unsup(e.loc, "tri-state high-impedance ('z') driver is not supported in RTL netlist");
                    return true;
                }
            }
        }
        false
    }

    pub(crate) fn collect_scope_gen_consts(&self, inst_id: InstanceId, scope_prefix: &str) -> Vec<(String, CVal)> {
        let inst = self.design.instance(inst_id);
        let mut scoped: Vec<(usize, String, CVal)> = Vec::new();
        for &sid in &inst.symbols {
            let sym = self.design.symbol(sid);
            if sym.kind == SymbolKind::Genvar {
                if let Some(cv) = &sym.cval {
                    if sym.rel_path == sym.name
                        || scope_prefix == sym.init_scope_prefix
                        || scope_prefix.starts_with(&format!("{}.", sym.init_scope_prefix))
                    {
                        scoped.push((sym.init_scope_prefix.len(), sym.name.clone(), cv.clone()));
                    }
                }
            }
        }
        scoped.sort_by_key(|a| std::cmp::Reverse(a.0));
        scoped.into_iter().map(|(_, name, cv)| (name, cv)).collect()
    }

    pub(crate) fn flush_expr_diags(&mut self, diags: Vec<sv_semantic::ExprDiag>) {
        for d in diags {
            if d.unsupported {
                self.builder.unsup(d.loc, d.message);
            } else {
                self.builder.err(d.loc, d.message);
            }
        }
    }
}

pub(crate) fn validate_rtl_type(builder: &mut NetBuilder, full_path: &str, ty: &RtlType, loc: Loc) -> bool {
    match ty {
        RtlType::NonSynthesizable(reason) => {
            builder.err(loc, format!("'{full_path}' has non-synthesizable type '{reason}'"));
            false
        }
        RtlType::Event => {
            builder.unsup(loc, format!("named event '{full_path}' is not synthesizable in RTL"));
            false
        }
        RtlType::Void => {
            builder.unsup(loc, format!("void signal '{full_path}' is not supported in RTL"));
            false
        }
        RtlType::Integral { width, .. } | RtlType::Enum { width, .. } => {
            if *width == 0 {
                builder.unsup(loc, format!("zero-width packed type on '{full_path}' is not supported"));
                return false;
            }
            true
        }
        RtlType::PackedArray { elem, width, .. } => {
            if *width == 0 {
                builder.unsup(loc, format!("zero-width packed array on '{full_path}' is not supported"));
                return false;
            }
            validate_rtl_type(builder, full_path, elem, loc)
        }
        RtlType::PackedStruct { width, fields, .. } | RtlType::PackedUnion { width, fields, .. } => {
            if *width == 0 {
                builder.unsup(loc, format!("zero-width packed struct/union on '{full_path}' is not supported"));
                return false;
            }
            for pf in fields {
                let sub = format!("{full_path}.{}", pf.name);
                if !validate_rtl_type(builder, &sub, &pf.ty, loc) {
                    return false;
                }
            }
            true
        }
        RtlType::UnpackedStruct { is_union, fields, .. } => {
            if *is_union {
                builder.unsup(loc, format!("unpacked union '{full_path}' is not synthesizable; use 'union packed'"));
                return false;
            }
            for (fname, fty) in fields {
                let sub = format!("{full_path}.{fname}");
                if !validate_rtl_type(builder, &sub, fty, loc) {
                    return false;
                }
            }
            true
        }
        RtlType::TaggedUnion { packed, width, fields, .. } => {
            if !*packed {
                builder.unsup(loc, format!("unpacked tagged union '{full_path}' is not synthesizable"));
                return false;
            }
            if width.unwrap_or(0) == 0 {
                builder.unsup(loc, format!("zero-width packed tagged union on '{full_path}' is not supported"));
                return false;
            }
            for (fname, fty) in fields {
                if matches!(fty, RtlType::Void) {
                    continue;
                }
                let sub = format!("{full_path}.{fname}");
                if !validate_rtl_type(builder, &sub, fty, loc) {
                    return false;
                }
            }
            true
        }
        RtlType::UnpackedArray { elem, dims } => {
            if dims.is_empty() {
                builder.unsup(loc, format!("empty unpacked array dimension on '{full_path}' is not supported"));
                return false;
            }
            validate_rtl_type(builder, full_path, elem, loc)
        }
        RtlType::Interface { .. } => {
            builder.unsup(loc, format!("interface handle '{full_path}' cannot be allocated as a value slot"));
            false
        }
    }
}

pub(crate) fn total_unpacked_elems(ty: &RtlType) -> Option<u64> {
    match ty {
        RtlType::UnpackedArray { elem, dims } => {
            let mut acc: u64 = 1;
            for &(l, r) in dims {
                let span = (l - r).unsigned_abs().checked_add(1)?;
                let len = u64::try_from(span).ok()?;
                acc = acc.checked_mul(len)?;
            }
            acc.checked_mul(total_unpacked_elems(elem)?)
        }
        RtlType::UnpackedStruct { fields, .. } => {
            let mut sum: u64 = 0;
            for (_, fty) in fields {
                sum = sum.checked_add(total_unpacked_elems(fty)?)?;
            }
            Some(sum.max(1))
        }
        _ => Some(1),
    }
}

fn slice_cval_to_const_slot(ty: &RtlType, cv: &CVal) -> Option<ObjSlot> {
    fn extract(ty: &RtlType, cv: &CVal, hi_off: &mut u32) -> Option<ObjSlot> {
        if let Some((w, s, four)) = ty.integral_shape() {
            let lo = hi_off.checked_sub(w)?;
            *hi_off = lo;
            let part = cv.slice(lo, w, s);
            let part = if four { part } else { part.two_state() };
            return Some(ObjSlot::Const(part, four));
        }
        match ty {
            RtlType::UnpackedArray { elem, dims } if !dims.is_empty() => {
                let (left, right) = dims[0];
                let min_b = left.min(right);
                let max_b = left.max(right);
                let cnt = usize::try_from((max_b - min_b).unsigned_abs().checked_add(1)?).ok()?;
                let sub_ty = if dims.len() > 1 {
                    RtlType::UnpackedArray { elem: elem.clone(), dims: dims[1..].to_vec() }
                } else {
                    (**elem).clone()
                };
                // First SV index (`left`) occupies the MSB end of `cv`, whereas `ObjSlot::Elems`
                // stores elements in ascending index order (`min_b..=max_b`).
                let mut sv_order = Vec::with_capacity(cnt);
                for _ in 0..cnt {
                    sv_order.push(extract(&sub_ty, cv, hi_off)?);
                }
                if left > right {
                    sv_order.reverse();
                }
                Some(ObjSlot::Elems { left, right, elems: sv_order })
            }
            RtlType::UnpackedStruct { fields, .. } => {
                let mut out = Vec::with_capacity(fields.len());
                for (fname, fty) in fields {
                    out.push((fname.clone(), extract(fty, cv, hi_off)?));
                }
                Some(ObjSlot::Struct(out))
            }
            _ => None,
        }
    }
    let total = ty.total_bits()?;
    if cv.w < total {
        return None;
    }
    let mut cursor = total;
    extract(ty, cv, &mut cursor)
}

pub(super) trait SymbolNetInitExt {
    fn is_net_with_init(&self) -> bool;
}

impl SymbolNetInitExt for sv_semantic::Symbol {
    fn is_net_with_init(&self) -> bool {
        matches!(
            &self.kind,
            SymbolKind::Net { .. } | SymbolKind::Port { is_net: true, dir: PortDir::Output | PortDir::Inout, .. }
        )
    }
}

pub(super) fn is_net_symbol(design: &ElaboratedDesign, sid: SymbolId) -> bool {
    matches!(design.symbol(sid).kind, SymbolKind::Net { .. } | SymbolKind::Port { is_net: true, .. })
}

pub(super) fn expr_root_symbol(arena: &ExprArena, mut eid: ExprId) -> Option<SymbolId> {
    loop {
        match &arena.get(eid).kind {
            ExprKind::Symbol(sid) => return Some(*sid),
            ExprKind::Member { base, .. }
            | ExprKind::BitSelect { base, .. }
            | ExprKind::PartSelect { base, .. }
            | ExprKind::IndexedPartSelect { base, .. }
            | ExprKind::ArrayIndex { base, .. } => eid = *base,
            _ => return None,
        }
    }
}

pub(crate) fn resolve_call_target_in_scope(
    trees: &[Tree],
    design: &ElaboratedDesign,
    inst_id: InstanceId,
    scope_prefix: &str,
    t: &Tree,
    callee_node: NodeId,
) -> Option<(ElabItemKind, usize, NodeId, Option<InstanceId>, String)> {
    let lookup_local_or_pkg = |target_inst: InstanceId, target_pfx: &str, pkg: Option<&str>, name: &str| {
        if pkg.is_none() {
            let inst = design.instance(target_inst);
            let mut pfx = target_pfx;
            loop {
                for item in &inst.items {
                    if matches!(item.kind, ElabItemKind::TaskDecl | ElabItemKind::FunctionDecl)
                        && item.scope_prefix == pfx
                        && sv_semantic::expr::subroutine_decl_name(&trees[item.tree], item.node).as_deref()
                            == Some(name)
                    {
                        return Some((item.kind, item.tree, item.node, Some(target_inst), pfx.to_string()));
                    }
                }
                if pfx.is_empty() {
                    break;
                }
                pfx = match pfx.rfind('.') {
                    Some(i) => &pfx[..i],
                    None => "",
                };
            }
        }
        design.resolve_subroutine(target_inst, target_pfx, pkg, name)
    };

    match t.kind(callee_node) {
        SyntaxKind::NameExpr => {
            let raw = t.bare_text(callee_node);
            let name = raw.trim().strip_prefix('\\').unwrap_or(raw.trim());
            // A call written inside a package finds its callee from that package.
            if let Some(home) = sv_semantic::expr::enclosing_package(t, callee_node) {
                return design.resolve_subroutine_in_package(&home, name);
            }
            lookup_local_or_pkg(inst_id, scope_prefix, None, name)
        }
        SyntaxKind::ScopedExpr => {
            let toks: Vec<&str> = t
                .token_range(callee_node)
                .into_iter()
                .filter(|&ti| !t.tokens[ti as usize].kind.is_trivia())
                .map(|ti| &*t.tokens[ti as usize].text)
                .collect();
            if let [p, "::", nm] = toks.as_slice() {
                let clean = nm.strip_prefix('\\').unwrap_or(nm);
                lookup_local_or_pkg(inst_id, scope_prefix, Some(p), clean)
            } else {
                None
            }
        }
        SyntaxKind::MemberExpr => {
            let raw = t.bare_text(callee_node);
            let compact: String = raw.chars().filter(|c| !c.is_whitespace()).collect();
            let (inst_path, sub_raw) = compact.rsplit_once('.')?;
            let sub_name = sub_raw.strip_prefix('\\').unwrap_or(sub_raw);

            let (first_seg, rest_opt) = match inst_path.split_once('.') {
                Some((f, r)) => (f, Some(r)),
                None => (inst_path, None),
            };
            let clean_first = first_seg.strip_prefix('\\').unwrap_or(first_seg);

            // Check interface port handle first (`bus.write_val(...)`).
            if let Some(psid) = design.instance(inst_id).resolve_lexical(scope_prefix, clean_first) {
                if matches!(design.symbol(psid).ty, RtlType::Interface { .. }) {
                    if let Some((iface_id, _)) = resolve_interface_port(trees, design, inst_id, psid) {
                        let full_target = match rest_opt {
                            Some(r) => format!("{}.{r}", design.instance(iface_id).path),
                            None => design.instance(iface_id).path.clone(),
                        };
                        if let Some((tid, tpfx)) = sv_semantic::sva_ir::resolve_scope_path(design, &full_target) {
                            return lookup_local_or_pkg(tid, &tpfx, None, sub_name);
                        }
                    }
                }
            }

            // Otherwise resolve relative hierarchical scope (`u_child.my_task(...)` or `gen_blk.my_task(...)`).
            let cur_full = &design.instance(inst_id).path;
            let mut candidate_paths = Vec::new();
            if !scope_prefix.is_empty() {
                candidate_paths.push(format!("{cur_full}.{scope_prefix}.{inst_path}"));
            }
            candidate_paths.push(format!("{cur_full}.{inst_path}"));
            candidate_paths.push(inst_path.to_string());
            for cand in candidate_paths {
                if let Some((tid, tpfx)) = sv_semantic::sva_ir::resolve_scope_path(design, &cand) {
                    if let Some(res) = lookup_local_or_pkg(tid, &tpfx, None, sub_name) {
                        return Some(res);
                    }
                }
            }
            None
        }
        _ => None,
    }
}

pub(crate) fn own_first_tok(t: &Tree, node: NodeId) -> Option<&str> {
    t.node(node).children.iter().find_map(|c| match *c {
        Child::Token(i) if !t.tokens[i as usize].kind.is_trivia() => Some(&*t.tokens[i as usize].text),
        _ => None,
    })
}

pub(crate) fn subtree_preorder(t: &Tree, root: NodeId) -> Vec<NodeId> {
    fn walk(t: &Tree, n: NodeId, out: &mut Vec<NodeId>) {
        out.push(n);
        for c in t.children(n) {
            walk(t, c, out);
        }
    }
    let _ = (addr_bits, compute_packed_slice_offset, compute_unpacked_index_bounds);
    let mut out = Vec::new();
    walk(t, root, &mut out);
    out
}
