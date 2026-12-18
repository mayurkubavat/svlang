//! Hierarchy flattening, signal/memory/port slot allocation, port stitching,
//! continuous assignments, gates, and SVA property attachment.

use sv_semantic::expr::{is_streaming_concat_node, resolve_interface_port};
use sv_semantic::fx::{FxMap, FxSet};
use sv_semantic::{
    BoundProperty, CVal, ElabItemKind, ElaboratedDesign, ExprArena, ExprBinder, ExprId, ExprKind, InstanceId, Loc,
    LocalBinding, LocalId, PortConn, PortDir, PropExpr, RtlType, SeqExpr, SvaBinder, SvaClock, SvaEdge, SymbolId,
    SymbolKind,
};
use sv_syntax::{Child, NodeId, SyntaxKind, Tree};

use crate::builder::{BuildKind, NetBuilder};
use crate::drivers::{resolve_all_signals, DriverKind, NetEquiv, SignalSlot, TopInoutSplit, TriEnable};
use crate::expr_lower::{
    addr_bits, compute_packed_slice_offset, compute_unpacked_index_bounds, extract_lsb_bit0,
    prepare_streaming_unpack_rhs, ExprLowerer, FuncInliner, ObjSlot, ObjVal,
};
use crate::ir::{
    Check, CheckKind, ClockSpec, Edge, FreeKind, LowerConfig, LowerOutcome, MemId, Memory, NetOp, Netlist, NetlistDiag,
    PortInput, PortOutput, State, StateId, TraceSignal, UndrivenSlice, ValueId, ValueKind, ValueNode,
};

#[derive(Clone, Debug)]
enum TriObjVal {
    Packed { en: TriEnable, data: ValueId },
    Struct(Vec<(String, TriObjVal)>),
    Elems { left: i128, right: i128, elems: Vec<TriObjVal> },
}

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

/// Lowers an [`ElaboratedDesign`] and its parsed CST [`Tree`]s into a word-level [`Netlist`].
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
        builder: NetBuilder::new(top_name, design.files.clone()),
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
        return classify_diags(lowerer.builder.diags);
    }

    // Pass 2: record declaration initializers and `initial` block constant values.
    lowerer.collect_initializers_recursive(top_id);
    if !lowerer.builder.diags.is_empty() {
        return classify_diags(lowerer.builder.diags);
    }

    // Pass 3: lower port connections, continuous assigns, gates, net aliases, and procedural blocks.
    lowerer.lower_instance_recursive(top_id);
    lowerer.stitch_sourceless_blackbox_stubs(top_id);
    if !lowerer.builder.diags.is_empty() {
        return classify_diags(lowerer.builder.diags);
    }

    // Pass 4: bind concurrent SVA properties across all elaborated instances and lower their leaf expressions.
    let mut sva_arena = ExprArena::new();
    let mut properties = Vec::new();
    lowerer.collect_sva_recursive(top_id, &mut sva_arena, &mut properties);
    let mut prop_locals: Vec<Option<FxMap<LocalId, ObjVal>>> = vec![None; properties.len()];
    let mut unrolled_enables: Vec<Option<ValueId>> = vec![None; properties.len()];
    lowerer.collect_unrolled_sva(&mut sva_arena, &mut properties, &mut prop_locals, &mut unrolled_enables);
    if !lowerer.builder.diags.is_empty() {
        return classify_diags(lowerer.builder.diags);
    }
    let mut pending_prophecy_clocks: Vec<(usize, Vec<StateId>)> = Vec::new();
    for (idx, prop) in properties.iter_mut().enumerate() {
        if !prop.sva_locals.is_empty() {
            let prophecy = crate::sva_locals::desugar_property_locals(&mut sva_arena, prop);
            if !prophecy.is_empty() {
                let map = prop_locals[idx].get_or_insert_with(FxMap::default);
                let sids = crate::sva_locals::alloc_prophecy_states(&mut lowerer.builder, &prophecy, prop.loc, map);
                pending_prophecy_clocks.push((idx, sids));
            } else if !prop.sva_locals.is_empty() {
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
    let prop_expr_values = lowerer.lower_sva_properties(&sva_arena, &properties, &prop_locals);
    for (pidx, sids) in pending_prophecy_clocks {
        if let Some(clk) = &properties[pidx].clock {
            let edge = match clk.edge {
                sv_semantic::sva_ir::SvaEdge::Negedge => Edge::Negedge,
                _ => Edge::Posedge,
            };
            if let Some(sig) = prop_expr_values.get(clk.signal.0 as usize).copied().flatten() {
                let cspec = ClockSpec { signal: sig, edge };
                for sid in sids {
                    lowerer.builder.states[sid.0 as usize].clock = Some(cspec);
                }
            }
        }
    }
    if !lowerer.builder.diags.is_empty() {
        return classify_diags(lowerer.builder.diags);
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
    read_by_properties.extend(property_enables.iter().copied());
    resolve_all_signals(&lowerer.slots, &lowerer.net_equivs, &mut lowerer.builder, &read_by_properties);
    if !lowerer.builder.diags.is_empty() {
        return classify_diags(lowerer.builder.diags);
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
    match lowerer.builder.finalize(sva_arena, properties, prop_expr_values, property_enables, symbol_values) {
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
            if let Some(min_words) = config.bbox_array_words {
                netlist.black_box_memories(min_words);
            }
            if let Some(max_depth) = config.blast_memories_up_to {
                netlist.blast_memories(max_depth);
            }
            if let Some(min_w) = config.bbox_mul_width {
                netlist.black_box_multipliers(min_w);
            }
            LowerOutcome::Lowered(netlist)
        }
        Err(diags) => classify_diags(diags),
    }
}

pub(crate) fn classify_diags(diags: Vec<NetlistDiag>) -> LowerOutcome {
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
    pub fn alloc_slot(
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
                // Propagate unpacked struct member defaults to uninitialized variable declarations (IEEE §7.2.2).
                if matches!(
                    sym.kind,
                    SymbolKind::Var | SymbolKind::Port { dir: PortDir::Output | PortDir::Inout, is_net: false }
                ) {
                    if let Some(slot) = self.sym_slots.get(&sid).cloned() {
                        let ty = sym.ty.clone();
                        let scope_prefix = sym.init_scope_prefix.clone();
                        self.apply_type_defaults_to_slot(inst_id, &slot, &ty, &scope_prefix);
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

    fn stitch_child_ports(&mut self, parent_id: InstanceId, child_id: InstanceId) {
        let child = self.design.instance(child_id);
        let ports = child.ports.clone();
        let conns = child.port_conns.clone();
        let inst_loc = child.loc;

        for (port_idx, port_sid) in ports.into_iter().enumerate() {
            let port_sym = self.design.symbol(port_sid);
            if matches!(port_sym.ty, RtlType::Interface { .. }) {
                continue;
            }
            let SymbolKind::Port { dir, .. } = port_sym.kind else { continue };
            let port_name = port_sym.name.clone();
            let port_ty = port_sym.ty.clone();
            let port_loc = port_sym.loc;
            let port_default = port_sym.init_node;
            let port_default_prefix = port_sym.init_scope_prefix.clone();

            let conn_opt: Option<PortConn> = conns
                .iter()
                .find(|c| c.port_name.as_deref() == Some(port_name.as_str()))
                .or_else(|| conns.iter().find(|c| c.port_name.is_none() && !c.wildcard && c.arg_index == port_idx))
                .or_else(|| conns.iter().find(|c| c.wildcard))
                .cloned();

            let Some(child_slot) = self.sym_slots.get(&port_sid).cloned() else { continue };

            match dir {
                PortDir::Input => {
                    match conn_opt {
                        Some(conn) if conn.implicit_named || conn.wildcard => {
                            let parent_inst = self.design.instance(parent_id);
                            if let Some(psid) = parent_inst.resolve_lexical(&conn.scope_prefix, &port_name) {
                                // Synthesize bound reference to `psid`, coerced to `port_ty`!
                                let mut arena = ExprArena::new();
                                let psym = self.design.symbol(psid);
                                let raw_id =
                                    arena.alloc(ExprKind::Symbol(psid), psym.ty.clone(), psym.cval.clone(), conn.loc);
                                let bound_id = if let Some((pw, ps, p4)) = port_ty.integral_shape() {
                                    arena.coerce(raw_id, pw, ps, p4, conn.loc)
                                } else {
                                    raw_id
                                };
                                if let Some(val) = self.eval_comb_expr(&arena, bound_id) {
                                    self.drive_obj_slot(&child_slot, val, DriverKind::InputPort, conn.loc);
                                }
                            } else if conn.wildcard && port_default.is_some() {
                                if let Some((dt, dn)) = port_default {
                                    self.drive_child_input_from_default(
                                        child_id,
                                        &child_slot,
                                        &port_ty,
                                        dt,
                                        dn,
                                        &port_default_prefix,
                                        port_loc,
                                    );
                                }
                            } else {
                                self.builder.err(
                                    conn.loc,
                                    format!("undeclared identifier '{port_name}' in implicit/wildcard port connection"),
                                );
                            }
                        }
                        Some(conn) if conn.expr.is_some() => {
                            let (tr, nd) = conn.expr.expect("checked Some");
                            let mut arena = ExprArena::new();
                            let mut binder = ExprBinder::new(
                                self.trees,
                                self.design,
                                parent_id,
                                &conn.scope_prefix,
                                &conn.gen_consts,
                                &mut arena,
                            );
                            let eid_opt = binder.bind_assigned(tr, nd, &port_ty);
                            self.flush_expr_diags(binder.diags);
                            if let Some(eid) = eid_opt {
                                if let Some(val) = self.eval_comb_expr(&arena, eid) {
                                    self.drive_obj_slot(&child_slot, val, DriverKind::InputPort, conn.loc);
                                }
                            }
                        }
                        _ => {
                            // Unconnected `.p()` or omitted port: apply default value if declared!
                            if let Some((dt, dn)) = port_default {
                                self.drive_child_input_from_default(
                                    child_id,
                                    &child_slot,
                                    &port_ty,
                                    dt,
                                    dn,
                                    &port_default_prefix,
                                    inst_loc,
                                );
                            }
                        }
                    }
                }
                PortDir::Output => {
                    let child_val = self.read_slot_obj(&child_slot, port_loc);
                    match conn_opt {
                        Some(conn) if conn.implicit_named || conn.wildcard => {
                            let parent_inst = self.design.instance(parent_id);
                            if let Some(psid) = parent_inst.resolve_lexical(&conn.scope_prefix, &port_name) {
                                if let Some(pslot) = self.sym_slots.get(&psid).cloned() {
                                    let pty = self.design.symbol(psid).ty.clone();
                                    let coerced = self.coerce_obj_val(child_val, &port_ty, &pty, conn.loc);
                                    self.drive_obj_slot(&pslot, coerced, DriverKind::ChildOutput, conn.loc);
                                }
                            } else if !conn.wildcard {
                                self.builder.err(
                                    conn.loc,
                                    format!("undeclared identifier '{port_name}' in implicit port connection"),
                                );
                            }
                        }
                        Some(conn) if conn.expr.is_some() => {
                            let (tr, nd) = conn.expr.expect("checked Some");
                            self.drive_lhs_expr_continuous(
                                parent_id,
                                tr,
                                nd,
                                &conn.scope_prefix,
                                &conn.gen_consts,
                                child_val,
                                &port_ty,
                                DriverKind::ChildOutput,
                                conn.loc,
                            );
                        }
                        _ => {
                            // Explicitly unconnected output `.out()` is allowed in Verilog and SystemVerilog.
                        }
                    }
                }
                PortDir::Inout => {
                    match conn_opt {
                        Some(conn) if conn.implicit_named || conn.wildcard => {
                            let parent_inst = self.design.instance(parent_id);
                            if let Some(psid) = parent_inst.resolve_lexical(&conn.scope_prefix, &port_name) {
                                if let Some(pslot) = self.sym_slots.get(&psid).cloned() {
                                    let p_is_net = is_net_symbol(self.design, psid);
                                    self.equate_inout_slots(&child_slot, &pslot, p_is_net, conn.loc);
                                }
                            } else if !conn.wildcard {
                                self.builder.err(
                                    conn.loc,
                                    format!("undeclared identifier '{port_name}' in implicit port connection"),
                                );
                            }
                        }
                        Some(conn) if conn.expr.is_some() => {
                            let (tr, nd) = conn.expr.expect("checked Some");
                            self.check_modport_lhs_legality(parent_id, tr, nd, &conn.scope_prefix, conn.loc);
                            let mut arena = ExprArena::new();
                            let eid_opt = {
                                let mut binder = ExprBinder::new(
                                    self.trees,
                                    self.design,
                                    parent_id,
                                    &conn.scope_prefix,
                                    &conn.gen_consts,
                                    &mut arena,
                                );
                                let out = binder.bind_self(tr, nd);
                                self.flush_expr_diags(binder.diags);
                                out
                            };
                            if let Some(eid) = eid_opt {
                                self.equate_inout_bound_expr(&arena, eid, &child_slot, conn.loc);
                            }
                        }
                        _ => {
                            // Explicitly unconnected `.io()` leaves the child `inout` net floating locally.
                        }
                    }
                }
                _ => {}
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn drive_child_input_from_default(
        &mut self,
        child_id: InstanceId,
        child_slot: &ObjSlot,
        port_ty: &RtlType,
        tree_idx: usize,
        node: NodeId,
        scope_prefix: &str,
        loc: Loc,
    ) {
        let gen_consts = self.collect_scope_gen_consts(child_id, scope_prefix);
        let mut arena = ExprArena::new();
        let (mut eid_opt, mut c_diags) = {
            let mut binder = ExprBinder::new(self.trees, self.design, child_id, scope_prefix, &gen_consts, &mut arena);
            let out = binder.bind_assigned(tree_idx, node, port_ty);
            (out, binder.diags)
        };
        if eid_opt.is_none() && self.design.instance(child_id).is_checker {
            if let Some(parent_id) = self.design.instance(child_id).parent {
                arena = ExprArena::new();
                let p_consts = self.collect_scope_gen_consts(parent_id, "");
                let mut pbinder = ExprBinder::new(self.trees, self.design, parent_id, "", &p_consts, &mut arena);
                let peid = pbinder.bind_assigned(tree_idx, node, port_ty);
                if peid.is_some() {
                    c_diags.clear();
                    self.flush_expr_diags(pbinder.diags);
                    eid_opt = peid;
                }
            }
        }
        self.flush_expr_diags(c_diags);
        if let Some(eid) = eid_opt {
            if let Some(val) = self.eval_comb_expr(&arena, eid) {
                self.drive_obj_slot(child_slot, val, DriverKind::InputPort, loc);
            }
        }
    }

    fn lower_continuous_assign(&mut self, inst_id: InstanceId, item: &sv_semantic::ElabItem) {
        let t = &self.trees[item.tree];
        if t.child(item.node, SyntaxKind::TimingControl).is_some() {
            // Reject non-synthesizable continuous assignment delay fail-closed (`unsupported`).
            self.builder.unsup(item.loc, "continuous assignment propagation delay '#d' is not supported");
            return;
        }
        for assign_expr in t.children(item.node).filter(|&c| t.kind(c) == SyntaxKind::BinaryExpr) {
            let kids: Vec<NodeId> = t.children(assign_expr).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
            if kids.len() != 2 {
                continue;
            }
            let (lhs_node, rhs_node) = (kids[0], kids[1]);
            let mut arena = ExprArena::new();
            let mut binder =
                ExprBinder::new(self.trees, self.design, inst_id, &item.scope_prefix, &item.gen_consts, &mut arena);
            let loc = binder.loc_of(item.tree, assign_expr);
            self.check_modport_lhs_legality(inst_id, item.tree, lhs_node, &item.scope_prefix, loc);
            if is_streaming_concat_node(t, lhs_node) {
                let Some(stream_lhs) = binder.bind_streaming_lhs(item.tree, lhs_node) else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                let Some(rhs_eid) = binder.bind_self(item.tree, rhs_node) else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                self.flush_expr_diags(binder.diags);
                if expr_may_contain_z(&arena, rhs_eid) {
                    let Some(TriObjVal::Packed { en: rhs_en, data: rhs_d }) = self.eval_tristate_rhs(&arena, rhs_eid)
                    else {
                        self.builder.unsup(loc, "unsupported aggregate tri-state streaming assignment");
                        continue;
                    };
                    let Some(rv) =
                        prepare_streaming_unpack_rhs(&mut self.builder, &ObjVal::Packed(rhs_d), &stream_lhs, loc)
                    else {
                        continue;
                    };
                    let unpacked_mask = match rhs_en {
                        TriEnable::Mask(m) => {
                            prepare_streaming_unpack_rhs(&mut self.builder, &ObjVal::Packed(m), &stream_lhs, loc)
                        }
                        _ => None,
                    };
                    let (total_w, _, four) = self.builder.node_shape(rv);
                    let mut hi_cursor = total_w;
                    for &part_eid in &stream_lhs.parts {
                        let pw = arena.get(part_eid).ty.bit_width().unwrap_or(1);
                        if hi_cursor < pw {
                            break;
                        }
                        let lo = hi_cursor - pw;
                        let slice = self.builder.alloc_op(
                            NetOp::Slice { hi: hi_cursor - 1, lo },
                            vec![rv],
                            pw,
                            false,
                            four,
                            loc,
                        );
                        let part_en = if let Some(um) = unpacked_mask {
                            let ms = self.builder.alloc_op(
                                NetOp::Slice { hi: hi_cursor - 1, lo },
                                vec![um],
                                pw,
                                false,
                                false,
                                loc,
                            );
                            if pw == 1 {
                                TriEnable::Bit(ms)
                            } else {
                                TriEnable::Mask(ms)
                            }
                        } else {
                            rhs_en
                        };
                        self.drive_bound_lhs_tristate(
                            &arena,
                            part_eid,
                            TriObjVal::Packed { en: part_en, data: slice },
                            DriverKind::ContinuousAssign,
                            loc,
                        );
                        hi_cursor = lo;
                    }
                    continue;
                }
                let Some(rhs_val) = self.eval_comb_expr(&arena, rhs_eid) else { continue };
                let Some(rv) = prepare_streaming_unpack_rhs(&mut self.builder, &rhs_val, &stream_lhs, loc) else {
                    continue;
                };
                let (total_w, _, four) = self.builder.node_shape(rv);
                let mut hi_cursor = total_w;
                for &part_eid in &stream_lhs.parts {
                    let pw = arena.get(part_eid).ty.bit_width().unwrap_or(1);
                    if hi_cursor < pw {
                        break;
                    }
                    let lo = hi_cursor - pw;
                    let slice =
                        self.builder.alloc_op(NetOp::Slice { hi: hi_cursor - 1, lo }, vec![rv], pw, false, four, loc);
                    self.drive_bound_lhs_continuous(
                        &arena,
                        part_eid,
                        ObjVal::Packed(slice),
                        DriverKind::ContinuousAssign,
                        loc,
                    );
                    hi_cursor = lo;
                }
                continue;
            }
            let Some(lhs_eid) = binder.bind_self(item.tree, lhs_node) else {
                self.flush_expr_diags(binder.diags);
                continue;
            };
            let lhs_ty = binder.arena.get(lhs_eid).ty.clone();
            let Some(rhs_eid) = binder.bind_assigned(item.tree, rhs_node, &lhs_ty) else {
                self.flush_expr_diags(binder.diags);
                continue;
            };
            self.flush_expr_diags(binder.diags);
            if expr_may_contain_z(&arena, rhs_eid) {
                let Some(tri_val) = self.eval_tristate_rhs(&arena, rhs_eid) else { continue };
                self.drive_bound_lhs_tristate(&arena, lhs_eid, tri_val, DriverKind::ContinuousAssign, loc);
                continue;
            }
            let Some(rhs_val) = self.eval_comb_expr(&arena, rhs_eid) else { continue };
            self.drive_bound_lhs_continuous(&arena, lhs_eid, rhs_val, DriverKind::ContinuousAssign, loc);
        }
    }

    fn lower_gate_inst(&mut self, inst_id: InstanceId, item: &sv_semantic::ElabItem) {
        let t = &self.trees[item.tree];
        let gate_kw = own_first_tok(t, item.node).unwrap_or("");
        if !matches!(
            gate_kw,
            "and"
                | "nand"
                | "or"
                | "nor"
                | "xor"
                | "xnor"
                | "buf"
                | "not"
                | "bufif0"
                | "bufif1"
                | "notif0"
                | "notif1"
                | "nmos"
                | "pmos"
                | "rnmos"
                | "rpmos"
                | "cmos"
                | "rcmos"
                | "tran"
                | "rtran"
                | "tranif0"
                | "tranif1"
                | "rtranif0"
                | "rtranif1"
                | "pullup"
                | "pulldown"
        ) {
            self.builder.unsup(item.loc, format!("switch gate primitive '{gate_kw}' is not supported"));
            return;
        }
        // Note: gate inertial delays `#(...)` are ignored in cycle-accurate RTL synthesis / formal lowering.
        let instances: Vec<NodeId> = t.children(item.node).filter(|&c| t.kind(c) == SyntaxKind::Instance).collect();
        for inst_node in instances {
            let Some(al) = t.child(inst_node, SyntaxKind::ArgList) else { continue };
            let args: Vec<NodeId> = t
                .children(al)
                .filter(|&c| t.kind(c) != SyntaxKind::Attribute)
                .filter_map(|c| {
                    if t.kind(c) == SyntaxKind::Arg {
                        t.children(c).find(|&k| t.kind(k) != SyntaxKind::Attribute)
                    } else {
                        Some(c)
                    }
                })
                .collect();

            // Compute instance-array length (`1` when scalar instance).
            let mut arr_len = 1u32;
            if let Some(dim_node) = t.child(inst_node, SyntaxKind::Dim) {
                let mut d_arena = ExprArena::new();
                let mut d_binder = ExprBinder::new(
                    self.trees,
                    self.design,
                    inst_id,
                    &item.scope_prefix,
                    &item.gen_consts,
                    &mut d_arena,
                );
                let dkids: Vec<NodeId> = t.children(dim_node).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
                if dkids.len() == 2 {
                    let (Some(le), Some(re)) =
                        (d_binder.bind_self(item.tree, dkids[0]), d_binder.bind_self(item.tree, dkids[1]))
                    else {
                        self.flush_expr_diags(d_binder.diags);
                        return;
                    };
                    let (Some(lc), Some(rc)) = (d_arena.get(le).cval.clone(), d_arena.get(re).cval.clone()) else {
                        self.builder.err(item.loc, "gate instance array bounds must be constant");
                        return;
                    };
                    if !lc.known() || !rc.known() {
                        self.builder.err(item.loc, "gate instance array bounds cannot contain x/z");
                        return;
                    }
                    arr_len = (lc.i().abs_diff(rc.i()) + 1) as u32;
                } else {
                    self.builder.unsup(item.loc, "unsized gate instance array is not supported");
                    return;
                }
            }

            let mut arena = ExprArena::new();
            let mut binder =
                ExprBinder::new(self.trees, self.design, inst_id, &item.scope_prefix, &item.gen_consts, &mut arena);
            let loc = binder.loc_of(item.tree, al);

            if matches!(gate_kw, "pullup" | "pulldown") {
                let Some(&net_node) = args.first() else { continue };
                let Some(net_e) = binder.bind_self(item.tree, net_node) else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                self.flush_expr_diags(binder.diags);
                if let Some((ObjSlot::Packed(sidx), _, _)) = self.resolve_const_lhs_slice(&arena, net_e, loc) {
                    self.slots[sidx].pull = Some(gate_kw == "pullup");
                }
                continue;
            }

            if matches!(gate_kw, "tran" | "rtran") {
                if args.len() != 2 {
                    self.builder.err(loc, format!("switch primitive '{gate_kw}' requires 2 terminals"));
                    continue;
                }
                let (Some(a_e), Some(b_e)) =
                    (binder.bind_self(item.tree, args[0]), binder.bind_self(item.tree, args[1]))
                else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                self.flush_expr_diags(binder.diags);
                if let (Some((ObjSlot::Packed(sa), loa, wa)), Some((ObjSlot::Packed(sb), lob, wb))) =
                    (self.resolve_const_lhs_slice(&arena, a_e, loc), self.resolve_const_lhs_slice(&arena, b_e, loc))
                {
                    let w = wa.min(wb).max(1);
                    self.net_equivs.push(NetEquiv { sidx_a: sa, lo_a: loa, sidx_b: sb, lo_b: lob, width: w, loc });
                }
                continue;
            }

            if matches!(gate_kw, "tranif0" | "tranif1" | "rtranif0" | "rtranif1") {
                if args.len() != 3 {
                    self.builder.err(loc, format!("switch primitive '{gate_kw}' requires 3 terminals"));
                    continue;
                }
                let (Some(a_e), Some(b_e), Some(en_e)) = (
                    binder.bind_self(item.tree, args[0]),
                    binder.bind_self(item.tree, args[1]),
                    binder.bind_self(item.tree, args[2]),
                ) else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                self.flush_expr_diags(binder.diags);
                let (Some(a_v), Some(b_v), Some(en_v)) = (
                    self.eval_comb_expr(&arena, a_e).and_then(|o| o.as_packed()),
                    self.eval_comb_expr(&arena, b_e).and_then(|o| o.as_packed()),
                    self.eval_comb_expr(&arena, en_e).and_then(|o| o.as_packed()),
                ) else {
                    continue;
                };
                let en1 = self.builder.alloc_bool(en_v, loc);
                let cond = if matches!(gate_kw, "tranif0" | "rtranif0") {
                    self.builder.alloc_op(NetOp::Not, vec![en1], 1, false, true, loc)
                } else {
                    en1
                };
                self.drive_bound_lhs_tristate(
                    &arena,
                    a_e,
                    TriObjVal::Packed { en: TriEnable::Bit(cond), data: b_v },
                    DriverKind::ContinuousAssign,
                    loc,
                );
                self.drive_bound_lhs_tristate(
                    &arena,
                    b_e,
                    TriObjVal::Packed { en: TriEnable::Bit(cond), data: a_v },
                    DriverKind::ContinuousAssign,
                    loc,
                );
                continue;
            }

            if matches!(gate_kw, "cmos" | "rcmos") {
                if args.len() != 4 {
                    self.builder.err(loc, format!("switch primitive '{gate_kw}' requires 4 terminals"));
                    continue;
                }
                let (Some(out_e), Some(in_e), Some(nc_e), Some(pc_e)) = (
                    binder.bind_self(item.tree, args[0]),
                    binder.bind_self(item.tree, args[1]),
                    binder.bind_self(item.tree, args[2]),
                    binder.bind_self(item.tree, args[3]),
                ) else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                self.flush_expr_diags(binder.diags);
                let (Some(in_v), Some(nc_v), Some(pc_v)) = (
                    self.eval_comb_expr(&arena, in_e).and_then(|o| o.as_packed()),
                    self.eval_comb_expr(&arena, nc_e).and_then(|o| o.as_packed()),
                    self.eval_comb_expr(&arena, pc_e).and_then(|o| o.as_packed()),
                ) else {
                    continue;
                };
                let n1 = self.builder.alloc_bool(nc_v, loc);
                let p1 = self.builder.alloc_bool(pc_v, loc);
                let p_act = self.builder.alloc_op(NetOp::Not, vec![p1], 1, false, true, loc);
                let cond = self.builder.alloc_op(NetOp::Or, vec![n1, p_act], 1, false, true, loc);
                self.drive_bound_lhs_tristate(
                    &arena,
                    out_e,
                    TriObjVal::Packed { en: TriEnable::Bit(cond), data: in_v },
                    DriverKind::ContinuousAssign,
                    loc,
                );
                continue;
            }

            if matches!(gate_kw, "bufif0" | "bufif1" | "notif0" | "notif1" | "nmos" | "pmos" | "rnmos" | "rpmos") {
                if args.len() != 3 {
                    self.builder.err(loc, format!("gate primitive '{gate_kw}' requires 3 terminals"));
                    continue;
                }
                let (Some(out_e), Some(in_e), Some(en_e)) = (
                    binder.bind_self(item.tree, args[0]),
                    binder.bind_self(item.tree, args[1]),
                    binder.bind_self(item.tree, args[2]),
                ) else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                self.flush_expr_diags(binder.diags);
                let (Some(in_v), Some(en_v)) = (
                    self.eval_comb_expr(&arena, in_e).and_then(|o| o.as_packed()),
                    self.eval_comb_expr(&arena, en_e).and_then(|o| o.as_packed()),
                ) else {
                    continue;
                };
                let slice_bit = |b: &mut NetBuilder, v: ValueId, k: u32| -> ValueId {
                    let (w, _, f4) = b.node_shape(v);
                    if w == 1 {
                        v
                    } else {
                        let bit = k.min(w - 1);
                        b.alloc_op(NetOp::Slice { hi: bit, lo: bit }, vec![v], 1, false, f4, loc)
                    }
                };
                let mut data_msb_first = Vec::with_capacity(arr_len as usize);
                let mut cond_msb_first = Vec::with_capacity(arr_len as usize);
                let en_is_scalar = self.builder.node_shape(en_v).0 == 1;
                for k in (0..arr_len).rev() {
                    let ib = slice_bit(&mut self.builder, in_v, k);
                    let eb = slice_bit(&mut self.builder, en_v, k);
                    let data_b = if matches!(gate_kw, "notif0" | "notif1") {
                        self.builder.alloc_op(NetOp::Not, vec![ib], 1, false, true, loc)
                    } else {
                        ib
                    };
                    let cond_b = if matches!(gate_kw, "bufif0" | "notif0" | "pmos" | "rpmos") {
                        self.builder.alloc_op(NetOp::Not, vec![eb], 1, false, true, loc)
                    } else {
                        eb
                    };
                    data_msb_first.push(data_b);
                    cond_msb_first.push(cond_b);
                }
                let out_data = if arr_len == 1 {
                    data_msb_first[0]
                } else {
                    self.builder.alloc_op(NetOp::Concat, data_msb_first, arr_len, false, true, loc)
                };
                let out_en = if arr_len == 1 || en_is_scalar {
                    TriEnable::Bit(cond_msb_first[0])
                } else {
                    let en_mask = self.builder.alloc_op(NetOp::Concat, cond_msb_first, arr_len, false, true, loc);
                    TriEnable::Mask(en_mask)
                };
                self.drive_bound_lhs_tristate(
                    &arena,
                    out_e,
                    TriObjVal::Packed { en: out_en, data: out_data },
                    DriverKind::ContinuousAssign,
                    loc,
                );
                continue;
            }

            if args.len() < 2 {
                self.builder.err(item.loc, format!("gate primitive '{gate_kw}' requires at least 2 terminals"));
                continue;
            }
            if matches!(gate_kw, "buf" | "not") {
                let in_node = *args.last().expect("len >= 2");
                let Some(in_e) = (if arr_len == 1 {
                    binder.bind_condition(item.tree, in_node)
                } else {
                    binder.bind_self(item.tree, in_node)
                }) else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                let mut out_es = Vec::new();
                for &on in &args[..args.len() - 1] {
                    if let Some(oe) = binder.bind_self(item.tree, on) {
                        out_es.push(oe);
                    }
                }
                self.flush_expr_diags(binder.diags);
                if out_es.len() != args.len() - 1 {
                    continue;
                }
                let Some(in_v) = self.eval_comb_expr(&arena, in_e).and_then(|o| o.as_packed()) else { continue };
                let in_sized = self.builder.resize_val(in_v, arr_len, false, false, loc);
                let res_v = if gate_kw == "not" {
                    self.builder.alloc_op(NetOp::Not, vec![in_sized], arr_len, false, true, loc)
                } else {
                    in_sized
                };
                for oe in out_es {
                    self.drive_bound_lhs_continuous(
                        &arena,
                        oe,
                        ObjVal::Packed(res_v),
                        DriverKind::ContinuousAssign,
                        loc,
                    );
                }
            } else {
                let Some(out_e) = binder.bind_self(item.tree, args[0]) else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                let mut in_es = Vec::new();
                for &inp in &args[1..] {
                    let ie_opt = if arr_len == 1 {
                        binder.bind_condition(item.tree, inp)
                    } else {
                        binder.bind_self(item.tree, inp)
                    };
                    if let Some(ie) = ie_opt {
                        in_es.push(ie);
                    }
                }
                self.flush_expr_diags(binder.diags);
                if in_es.len() != args.len() - 1 {
                    continue;
                }
                let mut acc: Option<ValueId> = None;
                for ie in in_es {
                    let Some(raw_iv) = self.eval_comb_expr(&arena, ie).and_then(|o| o.as_packed()) else { continue };
                    let iv = if arr_len > 1 && self.builder.node_shape(raw_iv).0 == 1 {
                        self.builder.alloc_op(NetOp::Concat, vec![raw_iv; arr_len as usize], arr_len, false, true, loc)
                    } else {
                        self.builder.resize_val(raw_iv, arr_len, false, false, loc)
                    };
                    acc = Some(match acc {
                        None => iv,
                        Some(prev) => {
                            let op = match gate_kw {
                                "and" | "nand" => NetOp::And,
                                "or" | "nor" => NetOp::Or,
                                _ => NetOp::Xor,
                            };
                            self.builder.alloc_op(op, vec![prev, iv], arr_len, false, true, loc)
                        }
                    });
                }
                if let Some(mut v) = acc {
                    if matches!(gate_kw, "nand" | "nor" | "xnor") {
                        v = self.builder.alloc_op(NetOp::Not, vec![v], arr_len, false, true, loc);
                    }
                    self.drive_bound_lhs_continuous(
                        &arena,
                        out_e,
                        ObjVal::Packed(v),
                        DriverKind::ContinuousAssign,
                        loc,
                    );
                }
            }
        }
    }

    fn lower_udp_inst(&mut self, inst_id: InstanceId, item: &sv_semantic::ElabItem) {
        use sv_semantic::elab_ir::{UdpInputSym, UdpOutSym};
        let t = &self.trees[item.tree];
        let Some(dt) = t.child(item.node, SyntaxKind::DataType) else { return };
        let udp_name: String =
            t.token_range(dt).into_iter().map(|i| &*t.tokens[i as usize].text).take_while(|&tk| tk != "#").collect();
        let Some(udp) = self.design.udps.get(&udp_name).cloned() else { return };
        let instances: Vec<NodeId> = t.children(item.node).filter(|&c| t.kind(c) == SyntaxKind::Instance).collect();

        for (u_idx, inst_node) in instances.into_iter().enumerate() {
            let Some(al) = t.child(inst_node, SyntaxKind::ArgList) else { continue };
            // Extract positional or named arguments (preserving empty slots `(, clk, d)`!).
            let mut port_exprs: Vec<Option<NodeId>> = vec![None; udp.ports.len()];
            let mut pos = 0usize;
            let mut need_arg = true;
            for ch in &t.node(al).children {
                match *ch {
                    Child::Token(ti) => match &*t.tokens[ti as usize].text {
                        "(" => need_arg = true,
                        "," => {
                            if need_arg {
                                pos += 1;
                            }
                            need_arg = true;
                        }
                        _ => {}
                    },
                    Child::Node(an) if t.kind(an) == SyntaxKind::Arg => {
                        need_arg = false;
                        let own: Vec<&str> = t
                            .node(an)
                            .children
                            .iter()
                            .filter_map(|c| match *c {
                                Child::Token(i) => Some(&*t.tokens[i as usize].text),
                                _ => None,
                            })
                            .collect();
                        let expr_n = t.children(an).find(|&c| t.kind(c) != SyntaxKind::Attribute);
                        if own.first() == Some(&".") {
                            if let Some(pname) = own.get(1).map(|s| s.strip_prefix('\\').unwrap_or(s)) {
                                if let Some(pidx) = udp.ports.iter().position(|p| p == pname) {
                                    port_exprs[pidx] = expr_n;
                                }
                            }
                        } else {
                            if pos < port_exprs.len() {
                                port_exprs[pos] = expr_n;
                            }
                            pos += 1;
                        }
                    }
                    _ => {}
                }
            }
            let mut arena = ExprArena::new();
            let mut binder =
                ExprBinder::new(self.trees, self.design, inst_id, &item.scope_prefix, &item.gen_consts, &mut arena);
            let loc = binder.loc_of(item.tree, inst_node);

            let out_eid = port_exprs[0].and_then(|on| binder.bind_self(item.tree, on));
            let mut in_eids = Vec::with_capacity(udp.ports.len() - 1);
            let mut ok_inputs = true;
            for inp_opt in &port_exprs[1..] {
                let Some(in_node) = *inp_opt else {
                    ok_inputs = false;
                    break;
                };
                match binder.bind_self(item.tree, in_node) {
                    Some(ie) => in_eids.push(ie),
                    None => {
                        ok_inputs = false;
                        break;
                    }
                }
            }
            self.flush_expr_diags(binder.diags);
            if !ok_inputs {
                continue;
            }
            let mut in_vals = Vec::with_capacity(in_eids.len());
            for ie in in_eids {
                let Some(iv) = self.eval_comb_expr(&arena, ie).and_then(|o| o.as_packed()) else {
                    ok_inputs = false;
                    break;
                };
                in_vals.push(extract_lsb_bit0(&mut self.builder, iv, loc));
            }
            if !ok_inputs {
                continue;
            }

            let level_match = |b: &mut NetBuilder, sig: ValueId, sym: UdpInputSym| -> Option<ValueId> {
                match sym {
                    UdpInputSym::LevelAny => Some(b.alloc_const(CVal::new(1, false, 1), false, loc)),
                    UdpInputSym::Level0 => {
                        let c0 = b.alloc_const(CVal::new(1, false, 0), true, loc);
                        Some(b.alloc_op(NetOp::CaseEq, vec![sig, c0], 1, false, false, loc))
                    }
                    UdpInputSym::Level1 => {
                        let c1 = b.alloc_const(CVal::new(1, false, 1), true, loc);
                        Some(b.alloc_op(NetOp::CaseEq, vec![sig, c1], 1, false, false, loc))
                    }
                    UdpInputSym::LevelX => {
                        let cx = b.alloc_const(CVal::all_x(1, false), true, loc);
                        Some(b.alloc_op(NetOp::CaseEq, vec![sig, cx], 1, false, false, loc))
                    }
                    UdpInputSym::LevelBit => {
                        let c0 = b.alloc_const(CVal::new(1, false, 0), true, loc);
                        let c1 = b.alloc_const(CVal::new(1, false, 1), true, loc);
                        let m0 = b.alloc_op(NetOp::CaseEq, vec![sig, c0], 1, false, false, loc);
                        let m1 = b.alloc_op(NetOp::CaseEq, vec![sig, c1], 1, false, false, loc);
                        Some(b.alloc_or1(m0, m1, loc))
                    }
                    _ => None,
                }
            };
            let out_const = |b: &mut NetBuilder, o: UdpOutSym, fallback: ValueId| -> ValueId {
                match o {
                    UdpOutSym::Zero => b.alloc_const(CVal::new(1, false, 0), true, loc),
                    UdpOutSym::One => b.alloc_const(CVal::new(1, false, 1), true, loc),
                    UdpOutSym::X => b.alloc_const(CVal::all_x(1, false), true, loc),
                    UdpOutSym::NoChange => fallback,
                }
            };

            if !udp.is_sequential {
                // Combinational UDP: unmatched combinations default to `1'bx` (IEEE 1800 §29.3.5).
                let mut acc = self.builder.alloc_const(CVal::all_x(1, false), true, loc);
                for row in udp.rows.iter().rev() {
                    let mut cond = self.builder.alloc_const(CVal::new(1, false, 1), false, loc);
                    let mut valid = true;
                    for (&iv, &sym) in in_vals.iter().zip(&row.inputs) {
                        if let Some(m) = level_match(&mut self.builder, iv, sym) {
                            cond = self.builder.alloc_and1(cond, m, loc);
                        } else {
                            valid = false;
                            break;
                        }
                    }
                    if valid {
                        let rv = out_const(&mut self.builder, row.output, acc);
                        acc = self.builder.alloc_op(NetOp::Mux, vec![cond, rv, acc], 1, false, true, loc);
                    }
                }
                if let Some(oe) = out_eid {
                    self.drive_bound_lhs_continuous(&arena, oe, ObjVal::Packed(acc), DriverKind::ContinuousAssign, loc);
                }
                continue;
            }

            // Sequential UDP: check for active edge column (excluding `NoChange` '-' rows with `? (??)`).
            let mut clk_col: Option<(usize, Edge)> = None;
            for row in &udp.rows {
                if row.output == UdpOutSym::NoChange {
                    continue;
                }
                for (ci, &sym) in row.inputs.iter().enumerate() {
                    let edge_opt = match sym {
                        UdpInputSym::Edge(b'0', b'1') | UdpInputSym::EdgePotPos => Some(Edge::Posedge),
                        UdpInputSym::Edge(b'1', b'0') | UdpInputSym::EdgePotNeg => Some(Edge::Negedge),
                        _ => None,
                    };
                    if let Some(ed) = edge_opt {
                        clk_col = Some((ci, ed));
                        break;
                    }
                }
                if clk_col.is_some() {
                    break;
                }
            }

            let inst_label = t
                .child(inst_node, SyntaxKind::Name)
                .map(|nm| t.bare_text(nm).trim().to_string())
                .unwrap_or_else(|| format!("udp_{udp_name}_{u_idx}"));
            let inst_path = &self.design.instance(inst_id).path;
            let state_name = if item.scope_prefix.is_empty() {
                format!("{inst_path}.{inst_label}.q")
            } else {
                format!("{inst_path}.{}.{inst_label}.q", item.scope_prefix)
            };
            let state_id = StateId(self.builder.states.len() as u32);
            let out_val =
                self.builder.alloc_raw(1, false, true, BuildKind::StateOut(state_id), Some(state_name.clone()), loc);
            let init_cv = match udp.init {
                Some(b'0') => Some(CVal::new(1, false, 0)),
                Some(b'1') => Some(CVal::new(1, false, 1)),
                Some(b'x') => Some(CVal::all_x(1, false)),
                _ => None,
            };

            if let Some((ccol, cedge)) = clk_col {
                // Edge-triggered sequential UDP (`State` clocked by `(in_vals[ccol], cedge)`).
                let mut sync_next = out_val;
                for row in udp.rows.iter().rev() {
                    let row_is_active_edge = match row.inputs[ccol] {
                        UdpInputSym::Edge(b'0', b'1') | UdpInputSym::EdgePotPos => cedge == Edge::Posedge,
                        UdpInputSym::Edge(b'1', b'0') | UdpInputSym::EdgePotNeg => cedge == Edge::Negedge,
                        UdpInputSym::EdgeAny => true,
                        _ => false,
                    };
                    if !row_is_active_edge {
                        continue;
                    }
                    let mut cond = self.builder.alloc_const(CVal::new(1, false, 1), false, loc);
                    let mut valid = true;
                    for (ci, (&iv, &sym)) in in_vals.iter().zip(&row.inputs).enumerate() {
                        if ci == ccol {
                            continue;
                        }
                        if let Some(m) = level_match(&mut self.builder, iv, sym) {
                            cond = self.builder.alloc_and1(cond, m, loc);
                        } else {
                            valid = false;
                            break;
                        }
                    }
                    if let Some(st_sym) = row.state {
                        if let Some(sm) = level_match(&mut self.builder, out_val, st_sym) {
                            cond = self.builder.alloc_and1(cond, sm, loc);
                        } else {
                            valid = false;
                        }
                    }
                    if valid {
                        let rv = out_const(&mut self.builder, row.output, out_val);
                        sync_next = self.builder.alloc_op(NetOp::Mux, vec![cond, rv, sync_next], 1, false, true, loc);
                    }
                }
                let clk = ClockSpec { signal: in_vals[ccol], edge: cedge };
                self.builder.states.push(State {
                    id: state_id,
                    name: state_name,
                    width: 1,
                    signed: false,
                    four_state: true,
                    clock: Some(clk),
                    async_reset: None,
                    latch_enable: None,
                    init: init_cv,
                    next: sync_next,
                    out: out_val,
                    loc,
                });
            } else {
                // Level-sensitive sequential UDP (transparent latch).
                let mut next_v = out_val;
                let mut latch_en = self.builder.alloc_const(CVal::new(1, false, 0), false, loc);
                for row in udp.rows.iter().rev() {
                    if row.output == UdpOutSym::NoChange {
                        continue;
                    }
                    let mut cond = self.builder.alloc_const(CVal::new(1, false, 1), false, loc);
                    let mut valid = true;
                    for (&iv, &sym) in in_vals.iter().zip(&row.inputs) {
                        if let Some(m) = level_match(&mut self.builder, iv, sym) {
                            cond = self.builder.alloc_and1(cond, m, loc);
                        } else {
                            valid = false;
                            break;
                        }
                    }
                    if let Some(st_sym) = row.state {
                        if let Some(sm) = level_match(&mut self.builder, out_val, st_sym) {
                            cond = self.builder.alloc_and1(cond, sm, loc);
                        } else {
                            valid = false;
                        }
                    }
                    if valid {
                        let rv = out_const(&mut self.builder, row.output, out_val);
                        next_v = self.builder.alloc_op(NetOp::Mux, vec![cond, rv, next_v], 1, false, true, loc);
                        latch_en = self.builder.alloc_or1(latch_en, cond, loc);
                    }
                }
                self.builder.states.push(State {
                    id: state_id,
                    name: state_name,
                    width: 1,
                    signed: false,
                    four_state: true,
                    clock: None,
                    async_reset: None,
                    latch_enable: Some(latch_en),
                    init: init_cv,
                    next: next_v,
                    out: out_val,
                    loc,
                });
            }

            if let Some(oe) = out_eid {
                self.drive_bound_lhs_continuous(&arena, oe, ObjVal::Packed(out_val), DriverKind::ContinuousAssign, loc);
            }
        }
    }

    fn lower_net_alias(&mut self, inst_id: InstanceId, item: &sv_semantic::ElabItem) {
        let t = &self.trees[item.tree];
        let terms: Vec<NodeId> = t.children(item.node).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
        if terms.len() < 2 {
            self.builder.err(item.loc, "malformed 'alias' statement");
            return;
        }
        let mut arena = ExprArena::new();
        let mut eids = Vec::with_capacity(terms.len());
        {
            let mut binder =
                ExprBinder::new(self.trees, self.design, inst_id, &item.scope_prefix, &item.gen_consts, &mut arena);
            for &term in &terms {
                if let Some(eid) = binder.bind_self(item.tree, term) {
                    eids.push(eid);
                }
            }
            self.flush_expr_diags(binder.diags);
        }
        if eids.len() != terms.len() {
            return;
        }
        let Some(w0) = arena.get(eids[0]).ty.bit_width() else {
            self.builder.unsup(item.loc, "'alias' target does not resolve to a packed net");
            return;
        };
        if w0 == 0 {
            self.builder.err(item.loc, "'alias' nets must have non-zero width");
            return;
        }
        let mut resolved = Vec::with_capacity(eids.len());
        for &eid in &eids {
            let Some(wi) = arena.get(eid).ty.bit_width() else {
                self.builder.unsup(item.loc, "'alias' target does not resolve to a packed net");
                return;
            };
            if wi != w0 {
                self.builder.err(item.loc, format!("'alias' nets must have equal non-zero width (got {w0} and {wi})"));
                return;
            }
            let Some((ObjSlot::Packed(sidx), lo, bit_w)) = self.resolve_const_lhs_slice(&arena, eid, item.loc) else {
                self.builder.unsup(item.loc, "'alias' expression cannot be resolved to a constant net slice");
                return;
            };
            if bit_w != w0 || !self.slots[sidx].is_net {
                self.builder.unsup(item.loc, "'alias' requires net operands with constant slice bounds");
                return;
            }
            resolved.push((sidx, lo));
        }
        let (sidx_0, lo_0) = resolved[0];
        for &(sidx_k, lo_k) in &resolved[1..] {
            self.net_equivs.push(NetEquiv {
                sidx_a: sidx_0,
                lo_a: lo_0,
                sidx_b: sidx_k,
                lo_b: lo_k,
                width: w0,
                loc: item.loc,
            });
        }
    }

    /// Infers input vs. output port connections on source-less black-box instances (`-bbox_m`
    /// where the module declaration is absent from the source files). Any connected signal or
    /// constant bit-slice in the parent instance that has no other driver is treated as an
    /// unconstrained black-box output ([`FreeKind::Cut`]); expressions and already-driven signals
    /// are treated as black-box inputs.
    fn stitch_sourceless_blackbox_stubs(&mut self, root_id: InstanceId) {
        let mut stubs = Vec::new();
        let mut stack = vec![root_id];
        while let Some(id) = stack.pop() {
            let inst = self.design.instance(id);
            if inst.is_blackbox_stub && self.boxed.contains(&id) {
                stubs.push(id);
            } else if !self.boxed.contains(&id) {
                for &cid in inst.children.iter().rev() {
                    stack.push(cid);
                }
            }
        }

        for child_id in stubs {
            let child = self.design.instance(child_id);
            let Some(parent_id) = child.parent else { continue };
            let def_name = child.definition.clone();
            let conns = child.port_conns.clone();
            for conn in conns {
                if conn.wildcard {
                    self.builder.unsup(
                        conn.loc,
                        format!(
                            "wildcard '.*' port connection on source-less black box '{def_name}' requires its module declaration"
                        ),
                    );
                    continue;
                }
                if conn.implicit_named {
                    let port_name = conn.port_name.as_deref().unwrap_or("");
                    if let Some(psid) = self.design.instance(parent_id).resolve_lexical(&conn.scope_prefix, port_name) {
                        if let Some(slot) = self.sym_slots.get(&psid).cloned() {
                            self.drive_undriven_stub_port_slot(&slot, conn.loc);
                        }
                    } else {
                        self.builder
                            .err(conn.loc, format!("undeclared identifier '{port_name}' in implicit port connection"));
                    }
                    continue;
                }
                if let Some((tr, nd)) = conn.expr {
                    let mut arena = ExprArena::new();
                    let eid_opt = {
                        let mut binder = ExprBinder::new(
                            self.trees,
                            self.design,
                            parent_id,
                            &conn.scope_prefix,
                            &conn.gen_consts,
                            &mut arena,
                        );
                        let out = binder.bind_self(tr, nd);
                        let diags = binder.diags;
                        self.flush_expr_diags(diags);
                        out
                    };
                    if let Some(eid) = eid_opt {
                        self.drive_undriven_stub_port_expr(&arena, eid, conn.loc);
                    }
                }
            }
        }
    }

    fn drive_undriven_stub_port_expr(&mut self, arena: &ExprArena, eid: ExprId, loc: Loc) {
        match &arena.get(eid).kind {
            ExprKind::Symbol(sid) => {
                if let Some(slot) = self.sym_slots.get(sid).cloned() {
                    self.drive_undriven_stub_port_slot(&slot, loc);
                }
            }
            ExprKind::Concat(parts) => {
                let parts = parts.clone();
                for part_eid in parts {
                    self.drive_undriven_stub_port_expr(arena, part_eid, loc);
                }
            }
            ExprKind::Member { .. }
            | ExprKind::BitSelect { .. }
            | ExprKind::PartSelect { .. }
            | ExprKind::IndexedPartSelect { .. }
            | ExprKind::ArrayIndex { .. } => {
                if let Some((slot, bit_lo, bit_w)) = self.resolve_const_lhs_slice(arena, eid, loc) {
                    if let ObjSlot::Packed(sidx) = slot {
                        if bit_w > 0 {
                            self.drive_undriven_stub_packed_slice(sidx, bit_lo, bit_lo + bit_w - 1, loc);
                        }
                    } else if bit_lo == 0 {
                        self.drive_undriven_stub_port_slot(&slot, loc);
                    }
                }
            }
            _ => {}
        }
    }

    fn drive_undriven_stub_port_slot(&mut self, slot: &ObjSlot, loc: Loc) {
        match slot {
            ObjSlot::Packed(sidx) => {
                let w = self.slots[*sidx].width;
                if w > 0 {
                    self.drive_undriven_stub_packed_slice(*sidx, 0, w - 1, loc);
                }
            }
            ObjSlot::Struct(fields) => {
                for (_, fslot) in fields {
                    self.drive_undriven_stub_port_slot(fslot, loc);
                }
            }
            ObjSlot::Elems { elems, .. } => {
                for eslot in elems {
                    self.drive_undriven_stub_port_slot(eslot, loc);
                }
            }
            ObjSlot::Memory(_) | ObjSlot::Const(_, _) => {}
        }
    }

    fn drive_undriven_stub_packed_slice(&mut self, sidx: usize, lo: u32, hi: u32, loc: Loc) {
        let slot = &self.slots[sidx];
        if lo > hi || hi >= slot.width {
            return;
        }
        if slot.free != FreeKind::Undriven || slot.init.is_some() || slot.pull.is_some() {
            return;
        }
        if slot.drivers.iter().any(|d| d.lo <= hi && lo <= d.hi) {
            return;
        }
        let w = hi - lo + 1;
        let whole = lo == 0 && hi + 1 == slot.width;
        let sig = if whole { slot.name.clone() } else { format!("{}[{hi}:{lo}]", slot.name) };
        let signed = whole && slot.signed;
        let four = slot.four_state;
        if slot.top_inout.is_some() {
            let oe_sig = format!("{sig}$stub_oe");
            let out_sig = format!("{sig}$stub_out");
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
            let out_val =
                self.builder.alloc_raw(w, signed, four, BuildKind::Undriven(out_uid), Some(out_sig.clone()), loc);
            self.builder.undriven.push(UndrivenSlice {
                signal: out_sig,
                hi: w - 1,
                lo: 0,
                value: out_val,
                loc,
                free: FreeKind::Cut,
            });
            let en = if w == 1 { TriEnable::Bit(oe_val) } else { TriEnable::Mask(oe_val) };
            self.slots[sidx].add_tristate_driver(lo, hi, out_val, en, DriverKind::BlackBoxInout, loc);
            return;
        }
        let uid = self.builder.undriven.len();
        let uval = self.builder.alloc_raw(w, signed, four, BuildKind::Undriven(uid), Some(sig.clone()), loc);
        self.builder.undriven.push(UndrivenSlice {
            signal: sig,
            hi: w - 1,
            lo: 0,
            value: uval,
            loc,
            free: FreeKind::Cut,
        });
        self.slots[sidx].add_driver(lo, hi, uval, DriverKind::ChildOutput, loc);
    }

    #[allow(clippy::too_many_arguments)]
    fn drive_lhs_expr_continuous(
        &mut self,
        inst_id: InstanceId,
        tree_idx: usize,
        lhs_node: NodeId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        rhs_val: ObjVal,
        rhs_ty: &RtlType,
        kind: DriverKind,
        loc: Loc,
    ) {
        self.check_modport_lhs_legality(inst_id, tree_idx, lhs_node, scope_prefix, loc);
        let mut arena = ExprArena::new();
        let mut binder = ExprBinder::new(self.trees, self.design, inst_id, scope_prefix, gen_consts, &mut arena);
        let Some(lhs_eid) = binder.bind_self(tree_idx, lhs_node) else {
            self.flush_expr_diags(binder.diags);
            return;
        };
        self.flush_expr_diags(binder.diags);
        let lhs_ty = arena.get(lhs_eid).ty.clone();
        let coerced = self.coerce_obj_val(rhs_val, rhs_ty, &lhs_ty, loc);
        self.drive_bound_lhs_continuous(&arena, lhs_eid, coerced, kind, loc);
    }

    fn drive_bound_lhs_continuous(
        &mut self,
        arena: &ExprArena,
        lhs_eid: ExprId,
        rhs_val: ObjVal,
        kind: DriverKind,
        loc: Loc,
    ) {
        let lhs_expr = arena.get(lhs_eid);
        match &lhs_expr.kind {
            ExprKind::Symbol(sid) => {
                if let Some(slot) = self.sym_slots.get(sid).cloned() {
                    self.drive_obj_slot(&slot, rhs_val, kind, loc);
                }
            }
            ExprKind::Concat(parts) => {
                let Some(rv) = rhs_val.as_packed() else {
                    self.builder.err(loc, "concatenation LHS requires packed RHS value");
                    return;
                };
                let (total_w, _, four) = self.builder.node_shape(rv);
                let mut hi_cursor = total_w;
                for &part_eid in parts {
                    let pw = arena.get(part_eid).ty.bit_width().unwrap_or(1);
                    if hi_cursor < pw {
                        break;
                    }
                    let lo = hi_cursor - pw;
                    let slice =
                        self.builder.alloc_op(NetOp::Slice { hi: hi_cursor - 1, lo }, vec![rv], pw, false, four, loc);
                    self.drive_bound_lhs_continuous(arena, part_eid, ObjVal::Packed(slice), kind, loc);
                    hi_cursor = lo;
                }
            }
            _ => {
                // Constant bit-select / part-select / member chain on a signal (`assign w[3:0] = a;`, `assign s.field = b;`)!
                if let Some((slot, bit_lo, bit_w)) = self.resolve_const_lhs_slice(arena, lhs_eid, loc) {
                    if let ObjSlot::Packed(sidx) = slot {
                        if let Some(rv) = rhs_val.as_packed() {
                            let resized = self.builder.resize_val(rv, bit_w, false, false, loc);
                            self.slots[sidx].add_driver(bit_lo, bit_lo + bit_w - 1, resized, kind, loc);
                        }
                    } else if bit_lo == 0 {
                        self.drive_obj_slot(&slot, rhs_val, kind, loc);
                    }
                } else {
                    self.builder.err(loc, "continuous assignment LHS must have constant bit/element bounds");
                }
            }
        }
    }

    fn equate_inout_slots(&mut self, child_slot: &ObjSlot, parent_slot: &ObjSlot, parent_is_net: bool, loc: Loc) {
        match (child_slot, parent_slot) {
            (ObjSlot::Packed(cs), ObjSlot::Packed(ps)) => {
                if !self.slots[*ps].is_net && !parent_is_net {
                    self.builder.err(
                        loc,
                        format!("inout port connection '{}' must be a net, not a variable", self.slots[*ps].name),
                    );
                    return;
                }
                let common_w = self.slots[*cs].width.min(self.slots[*ps].width);
                if common_w > 0 {
                    self.net_equivs.push(NetEquiv { sidx_a: *cs, lo_a: 0, sidx_b: *ps, lo_b: 0, width: common_w, loc });
                }
            }
            (ObjSlot::Struct(cf), ObjSlot::Struct(pf)) => {
                for (fname, csub) in cf {
                    if let Some((_, psub)) = pf.iter().find(|(n, _)| n == fname) {
                        self.equate_inout_slots(csub, psub, parent_is_net, loc);
                    }
                }
            }
            (ObjSlot::Elems { elems: ce, .. }, ObjSlot::Elems { elems: pe, .. }) => {
                for (csub, psub) in ce.iter().zip(pe) {
                    self.equate_inout_slots(csub, psub, parent_is_net, loc);
                }
            }
            _ => {
                self.builder.err(loc, "incompatible aggregate inout port connection");
            }
        }
    }

    fn equate_inout_bound_expr(&mut self, arena: &ExprArena, eid: ExprId, child_slot: &ObjSlot, loc: Loc) {
        match child_slot {
            ObjSlot::Packed(cs) => {
                let cw = self.slots[*cs].width;
                if cw > 0 {
                    self.equate_inout_bound_slice(arena, eid, *cs, 0, 0, cw, loc);
                }
            }
            ObjSlot::Struct(_) | ObjSlot::Elems { .. } => {
                let root_is_net = expr_root_symbol(arena, eid).is_some_and(|sid| is_net_symbol(self.design, sid));
                if let Some((pslot, 0, _)) = self.resolve_const_lhs_slice(arena, eid, loc) {
                    self.equate_inout_slots(child_slot, &pslot, root_is_net, loc);
                } else {
                    self.builder.err(loc, "aggregate inout port connection must resolve to a net");
                }
            }
            _ => {}
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn equate_inout_bound_slice(
        &mut self,
        arena: &ExprArena,
        eid: ExprId,
        child_sidx: usize,
        child_lo: u32,
        parent_sub_lo: u32,
        req_w: u32,
        loc: Loc,
    ) {
        if req_w == 0 {
            return;
        }
        if let ExprKind::Concat(parts) = &arena.get(eid).kind {
            let parts = parts.clone();
            let mut non_empty = Vec::with_capacity(parts.len());
            let mut total_pw = 0u32;
            for p in parts {
                if matches!(arena.get(p).kind, ExprKind::Replicate { count: 0, .. }) {
                    continue;
                }
                let Some(pw) = arena.get(p).ty.bit_width() else {
                    self.builder.err(loc, "inout concatenation element must be a packed net");
                    return;
                };
                total_pw = total_pw.saturating_add(pw);
                non_empty.push((p, pw));
            }
            let mut part_hi_end = total_pw;
            for (part_eid, pw) in non_empty {
                let part_lo_in_concat = part_hi_end - pw;
                part_hi_end = part_lo_in_concat;
                let ov_lo = part_lo_in_concat.max(parent_sub_lo);
                let ov_end = (part_lo_in_concat + pw).min(parent_sub_lo + req_w);
                if ov_lo < ov_end {
                    let sub_w = ov_end - ov_lo;
                    let c_off = ov_lo - parent_sub_lo;
                    let p_off = ov_lo - part_lo_in_concat;
                    self.equate_inout_bound_slice(arena, part_eid, child_sidx, child_lo + c_off, p_off, sub_w, loc);
                }
            }
            return;
        }

        let root_is_net = expr_root_symbol(arena, eid).is_some_and(|sid| is_net_symbol(self.design, sid));
        let Some((ObjSlot::Packed(ps), p_lo, p_w)) = self.resolve_const_lhs_slice(arena, eid, loc) else {
            self.builder.err(loc, "inout port connection must be a net, constant net slice, or net concatenation");
            return;
        };
        if !self.slots[ps].is_net && !root_is_net {
            self.builder
                .err(loc, format!("inout port connection '{}' must be a net, not a variable", self.slots[ps].name));
            return;
        }
        if parent_sub_lo >= p_w {
            return;
        }
        let common_w = req_w.min(p_w - parent_sub_lo);
        if common_w > 0 {
            self.net_equivs.push(NetEquiv {
                sidx_a: child_sidx,
                lo_a: child_lo,
                sidx_b: ps,
                lo_b: p_lo + parent_sub_lo,
                width: common_w,
                loc,
            });
        }
    }

    fn eval_tristate_rhs(&mut self, arena: &ExprArena, eid: ExprId) -> Option<TriObjVal> {
        if !expr_may_contain_z(arena, eid) {
            let val = self.eval_comb_expr(arena, eid)?;
            return Some(lift_always_tri_val(val));
        }
        let expr = arena.get(eid);
        let loc = expr.loc;
        if let Some(cv) = &expr.cval {
            if expr.ty.is_packed() {
                return Some(self.const_to_tri_val(cv, expr.ty.is_four_state(), loc));
            }
        }
        match &expr.kind {
            ExprKind::Const(cv) => Some(self.const_to_tri_val(cv, expr.ty.is_four_state(), loc)),
            ExprKind::UnbasedUnsized(bs) => {
                let (w, s, four) = expr.ty.integral_shape().unwrap_or((1, false, true));
                let cv = match bs {
                    sv_semantic::BitState::Zero => CVal::new(w, s, 0),
                    sv_semantic::BitState::One => CVal::new(w, s, -1),
                    sv_semantic::BitState::X => CVal::all_x(w, s),
                    sv_semantic::BitState::Z => CVal::all_z(w, s),
                };
                Some(self.const_to_tri_val(&cv, four, loc))
            }
            ExprKind::Cond { cond, then_val, else_val } => {
                let raw_c = self.eval_comb_expr(arena, *cond)?.as_packed()?;
                let cv = self.builder.alloc_bool(raw_c, loc);
                let tv = self.eval_tristate_rhs(arena, *then_val)?;
                let ev = self.eval_tristate_rhs(arena, *else_val)?;
                self.mux_tri_obj_val(cv, tv, ev, &expr.ty, loc)
            }
            ExprKind::Concat(parts) => {
                let (w, s, four) = expr.ty.integral_shape()?;
                let mut items = Vec::with_capacity(parts.len());
                for &p in parts {
                    if matches!(arena.get(p).kind, ExprKind::Replicate { count: 0, .. }) {
                        continue;
                    }
                    let pw = arena.get(p).ty.bit_width()?;
                    let TriObjVal::Packed { en, data } = self.eval_tristate_rhs(arena, p)? else { return None };
                    let du = self.builder.resize_val(data, pw, false, false, loc);
                    items.push((pw, en, du));
                }
                if items.is_empty() {
                    self.builder.unsup(loc, "zero-width concatenation is not supported");
                    return None;
                }
                let datas: Vec<ValueId> = items.iter().map(|&(_, _, d)| d).collect();
                let data_cat = self.builder.alloc_op(NetOp::Concat, datas, w, s, four, loc);
                let en = if items.iter().all(|&(_, e, _)| e == TriEnable::Never) {
                    TriEnable::Never
                } else if items.iter().all(|&(_, e, _)| e == TriEnable::Always) {
                    TriEnable::Always
                } else if let TriEnable::Bit(b0) = items[0].1 {
                    if items.iter().all(|&(_, e, _)| e == TriEnable::Bit(b0)) {
                        TriEnable::Bit(b0)
                    } else {
                        let masks: Vec<ValueId> =
                            items.iter().map(|&(pw, e, _)| self.tri_enable_to_mask(e, pw, loc)).collect();
                        let mcat = self.builder.alloc_op(NetOp::Concat, masks, w, false, false, loc);
                        if w == 1 {
                            TriEnable::Bit(mcat)
                        } else {
                            TriEnable::Mask(mcat)
                        }
                    }
                } else {
                    let masks: Vec<ValueId> =
                        items.iter().map(|&(pw, e, _)| self.tri_enable_to_mask(e, pw, loc)).collect();
                    let mcat = self.builder.alloc_op(NetOp::Concat, masks, w, false, false, loc);
                    if w == 1 {
                        TriEnable::Bit(mcat)
                    } else {
                        TriEnable::Mask(mcat)
                    }
                };
                Some(TriObjVal::Packed { en, data: data_cat })
            }
            ExprKind::Replicate { count, expr: inner } => {
                let (w, s, four) = expr.ty.integral_shape()?;
                if *count == 0 {
                    let z = self.builder.alloc_const(CVal::new(1, false, 0), false, loc);
                    return Some(TriObjVal::Packed { en: TriEnable::Always, data: z });
                }
                let iw = arena.get(*inner).ty.bit_width()?;
                let TriObjVal::Packed { en: ien, data: idata } = self.eval_tristate_rhs(arena, *inner)? else {
                    return None;
                };
                let idu = self.builder.resize_val(idata, iw, false, false, loc);
                let data = self.builder.alloc_op(NetOp::Concat, vec![idu; *count as usize], w, s, four, loc);
                let en = match ien {
                    TriEnable::Always => TriEnable::Always,
                    TriEnable::Never => TriEnable::Never,
                    TriEnable::Bit(b) => TriEnable::Bit(b),
                    TriEnable::Mask(m) => {
                        let mu = self.builder.resize_val(m, iw, false, false, loc);
                        let mcat =
                            self.builder.alloc_op(NetOp::Concat, vec![mu; *count as usize], w, false, false, loc);
                        if w == 1 {
                            TriEnable::Bit(mcat)
                        } else {
                            TriEnable::Mask(mcat)
                        }
                    }
                };
                Some(TriObjVal::Packed { en, data })
            }
            ExprKind::Resize { arg, width, signed: ext_signed } => {
                let aw = arena.get(*arg).ty.bit_width()?;
                let TriObjVal::Packed { en: aen, data: adata } = self.eval_tristate_rhs(arena, *arg)? else {
                    return None;
                };
                let out_s = expr.ty.is_signed();
                let data = self.builder.resize_val(adata, *width, *ext_signed, out_s, loc);
                let en = if *width <= aw {
                    self.slice_tri_rhs_en(aen, 0, *width, loc)
                } else {
                    let pad_w = *width - aw;
                    match aen {
                        TriEnable::Always => TriEnable::Always,
                        TriEnable::Never if *ext_signed => TriEnable::Never,
                        TriEnable::Bit(b) if *ext_signed => TriEnable::Bit(b),
                        _ => {
                            let lo_m = self.tri_enable_to_mask(aen, aw, loc);
                            let hi_m = if *ext_signed {
                                let msb = self.builder.alloc_op(
                                    NetOp::Slice { hi: aw - 1, lo: aw - 1 },
                                    vec![lo_m],
                                    1,
                                    false,
                                    false,
                                    loc,
                                );
                                if pad_w == 1 {
                                    msb
                                } else {
                                    self.builder.alloc_op(
                                        NetOp::Concat,
                                        vec![msb; pad_w as usize],
                                        pad_w,
                                        false,
                                        false,
                                        loc,
                                    )
                                }
                            } else {
                                self.builder.alloc_const(CVal::new(pad_w, false, -1), false, loc)
                            };
                            let cat = self.builder.alloc_op(NetOp::Concat, vec![hi_m, lo_m], *width, false, false, loc);
                            TriEnable::Mask(cat)
                        }
                    }
                };
                Some(TriObjVal::Packed { en, data })
            }
            ExprKind::CastSign { arg, signed: target_s } => {
                let TriObjVal::Packed { en, data: av } = self.eval_tristate_rhs(arena, *arg)? else { return None };
                let (w, cur_s, four) = self.builder.node_shape(av);
                let data = if cur_s == *target_s {
                    av
                } else {
                    self.builder.alloc_op(NetOp::Slice { hi: w - 1, lo: 0 }, vec![av], w, *target_s, four, loc)
                };
                Some(TriObjVal::Packed { en, data })
            }
            ExprKind::CastFourState { arg, four_state } => {
                if !*four_state {
                    let val = self.eval_comb_expr(arena, eid)?;
                    return Some(lift_always_tri_val(val));
                }
                let TriObjVal::Packed { en, data: av } = self.eval_tristate_rhs(arena, *arg)? else { return None };
                let (w, s, cur_four) = self.builder.node_shape(av);
                let data = if cur_four == *four_state {
                    av
                } else {
                    self.builder.alloc_op(
                        NetOp::CastFourState { four_state: *four_state },
                        vec![av],
                        w,
                        s,
                        *four_state,
                        loc,
                    )
                };
                Some(TriObjVal::Packed { en, data })
            }
            ExprKind::Member { base, field, packed_slice } => {
                let bv = self.eval_tristate_rhs(arena, *base)?;
                if let Some((lo, slice_w)) = *packed_slice {
                    let TriObjVal::Packed { en, data } = bv else { return None };
                    let (_, s, four) = expr.ty.integral_shape()?;
                    let sd = self.builder.alloc_op(
                        NetOp::Slice { hi: lo + slice_w - 1, lo },
                        vec![data],
                        slice_w,
                        s,
                        four,
                        loc,
                    );
                    let sen = self.slice_tri_rhs_en(en, lo, slice_w, loc);
                    return Some(TriObjVal::Packed { en: sen, data: sd });
                }
                match bv {
                    TriObjVal::Struct(fields) => fields.into_iter().find(|(n, _)| n == field).map(|(_, v)| v),
                    _ => None,
                }
            }
            ExprKind::BitSelect { base, index, bounds, elem_width } => {
                if let Some(icv) = arena.get(*index).cval.clone() {
                    if icv.known() {
                        let TriObjVal::Packed { en, data } = self.eval_tristate_rhs(arena, *base)? else { return None };
                        let (total_w, _, _) = self.builder.node_shape(data);
                        let (out_w, out_s, out_four) = expr.ty.integral_shape()?;
                        if let Some(bit_lo) = sv_semantic::expr::map_bit_offset(icv.i(), *bounds, *elem_width, total_w)
                        {
                            let sd = self.builder.alloc_op(
                                NetOp::Slice { hi: bit_lo + *elem_width - 1, lo: bit_lo },
                                vec![data],
                                out_w,
                                out_s,
                                out_four,
                                loc,
                            );
                            let sen = self.slice_tri_rhs_en(en, bit_lo, out_w, loc);
                            return Some(TriObjVal::Packed { en: sen, data: sd });
                        }
                    }
                }
                let val = self.eval_comb_expr(arena, eid)?;
                Some(lift_always_tri_val(val))
            }
            ExprKind::PartSelect { base, msb, lsb, bounds, elem_width } => {
                let TriObjVal::Packed { en, data } = self.eval_tristate_rhs(arena, *base)? else { return None };
                let (total_w, _, _) = self.builder.node_shape(data);
                let (out_w, out_s, out_four) = expr.ty.integral_shape()?;
                let count = ((*msb - *lsb).unsigned_abs() as usize) + 1;
                let step = if bounds.0 >= bounds.1 { 1i128 } else { -1i128 };
                let low_idx = if bounds.0 >= bounds.1 { (*msb).min(*lsb) } else { (*msb).max(*lsb) };
                let first_off = sv_semantic::expr::map_bit_offset(low_idx, *bounds, *elem_width, total_w);
                let last_idx = low_idx + ((count.saturating_sub(1)) as i128) * step;
                let last_off = sv_semantic::expr::map_bit_offset(last_idx, *bounds, *elem_width, total_w);
                if let (Some(lo_bit), Some(hi_elem_bit)) = (first_off, last_off) {
                    if lo_bit <= hi_elem_bit && (hi_elem_bit + *elem_width - lo_bit) == out_w {
                        let sd = self.builder.alloc_op(
                            NetOp::Slice { hi: lo_bit + out_w - 1, lo: lo_bit },
                            vec![data],
                            out_w,
                            out_s,
                            out_four,
                            loc,
                        );
                        let sen = self.slice_tri_rhs_en(en, lo_bit, out_w, loc);
                        return Some(TriObjVal::Packed { en: sen, data: sd });
                    }
                }
                let val = self.eval_comb_expr(arena, eid)?;
                Some(lift_always_tri_val(val))
            }
            ExprKind::AssignPattern(entries) => match &expr.ty {
                RtlType::UnpackedStruct { fields, .. } => {
                    let mut out = Vec::with_capacity(fields.len());
                    for (idx, (fname, _)) in fields.iter().enumerate() {
                        let e_id = entries
                            .iter()
                            .find(|(k, _)| k.as_deref() == Some(fname.as_str()))
                            .or_else(|| entries.get(idx))
                            .map(|(_, e)| *e)?;
                        out.push((fname.clone(), self.eval_tristate_rhs(arena, e_id)?));
                    }
                    Some(TriObjVal::Struct(out))
                }
                RtlType::UnpackedArray { dims, .. } if !dims.is_empty() => {
                    let (left, right) = dims[0];
                    let mut elems = Vec::with_capacity(entries.len());
                    for (_, e_id) in entries {
                        elems.push(self.eval_tristate_rhs(arena, *e_id)?);
                    }
                    if left > right {
                        elems.reverse();
                    }
                    Some(TriObjVal::Elems { left, right, elems })
                }
                _ => {
                    let val = self.eval_comb_expr(arena, eid)?;
                    Some(lift_always_tri_val(val))
                }
            },
            // Per IEEE 1800 §11.4, arithmetic, bitwise, relational, and reduction operators convert
            // any 'z' input bits to 'x' and never produce high-impedance 'z' outputs.
            _ => {
                let val = self.eval_comb_expr(arena, eid)?;
                Some(lift_always_tri_val(val))
            }
        }
    }

    fn const_to_tri_val(&mut self, cv: &CVal, four_state: bool, loc: Loc) -> TriObjVal {
        let w = cv.w.max(1);
        let cu = cv.cast(w, false);
        let z_mask = cu.u.and(&cu.v);
        if z_mask.is_zero() {
            let data = self.builder.alloc_const(cv.clone(), four_state, loc);
            return TriObjVal::Packed { en: TriEnable::Always, data };
        }
        let non_z = z_mask.not().trunc(w, false);
        if non_z.is_zero() {
            let data = self.builder.alloc_const(CVal::new(w, cv.s, 0), false, loc);
            return TriObjVal::Packed { en: TriEnable::Never, data };
        }
        let en_cv = CVal::new(w, false, non_z.clone());
        let en_val = self.builder.alloc_const(en_cv, false, loc);
        let data_u = CVal { w, s: false, v: cu.v.and(&non_z), u: cu.u.and(&non_z) };
        let data_cv = data_u.cast(w, cv.s);
        let has_x = !data_cv.u.is_zero();
        let data = self.builder.alloc_const(data_cv, four_state && has_x, loc);
        let en = if w == 1 { TriEnable::Bit(en_val) } else { TriEnable::Mask(en_val) };
        TriObjVal::Packed { en, data }
    }

    fn tri_enable_to_mask(&mut self, en: TriEnable, width: u32, loc: Loc) -> ValueId {
        match en {
            TriEnable::Always => self.builder.alloc_const(CVal::new(width, false, -1), false, loc),
            TriEnable::Never => self.builder.alloc_const(CVal::new(width, false, 0), false, loc),
            TriEnable::Bit(b) => {
                let b1 = self.builder.alloc_bool(b, loc);
                if width == 1 {
                    b1
                } else {
                    let (_, _, f4) = self.builder.node_shape(b1);
                    self.builder.alloc_op(NetOp::Concat, vec![b1; width as usize], width, false, f4, loc)
                }
            }
            TriEnable::Mask(m) => self.builder.resize_val(m, width, false, false, loc),
        }
    }

    fn slice_tri_rhs_en(&mut self, en: TriEnable, lo: u32, width: u32, loc: Loc) -> TriEnable {
        match en {
            TriEnable::Always => TriEnable::Always,
            TriEnable::Never => TriEnable::Never,
            TriEnable::Bit(b) => TriEnable::Bit(b),
            TriEnable::Mask(m) => {
                let (mw, _, f4) = self.builder.node_shape(m);
                let s = if lo == 0 && width == mw {
                    m
                } else {
                    self.builder.alloc_op(NetOp::Slice { hi: lo + width - 1, lo }, vec![m], width, false, f4, loc)
                };
                if width == 1 {
                    TriEnable::Bit(s)
                } else {
                    TriEnable::Mask(s)
                }
            }
        }
    }

    fn mux_tri_obj_val(
        &mut self,
        cond_1b: ValueId,
        tv: TriObjVal,
        ev: TriObjVal,
        ty: &RtlType,
        loc: Loc,
    ) -> Option<TriObjVal> {
        match (tv, ev) {
            (TriObjVal::Packed { en: t_en, data: t_d }, TriObjVal::Packed { en: e_en, data: e_d }) => {
                let (w, s, four) = ty.integral_shape()?;
                let td = self.builder.resize_val(t_d, w, false, s, loc);
                let ed = self.builder.resize_val(e_d, w, false, s, loc);
                let (_, _, cf) = self.builder.node_shape(cond_1b);
                let data = match (t_en, e_en) {
                    (TriEnable::Never, _) => ed,
                    (_, TriEnable::Never) => td,
                    _ => {
                        let f4 = four || cf || self.builder.node_shape(td).2 || self.builder.node_shape(ed).2;
                        self.builder.alloc_op(NetOp::Mux, vec![cond_1b, td, ed], w, s, f4, loc)
                    }
                };
                let en = match (t_en, e_en) {
                    (TriEnable::Never, TriEnable::Never) => TriEnable::Never,
                    (TriEnable::Always, TriEnable::Always) => TriEnable::Always,
                    (TriEnable::Always, TriEnable::Never) => TriEnable::Bit(cond_1b),
                    (TriEnable::Never, TriEnable::Always) => TriEnable::Bit(self.builder.alloc_not1(cond_1b, loc)),
                    (TriEnable::Bit(tb), TriEnable::Never) => TriEnable::Bit(self.builder.alloc_and1(cond_1b, tb, loc)),
                    (TriEnable::Never, TriEnable::Bit(eb)) => {
                        let nc = self.builder.alloc_not1(cond_1b, loc);
                        TriEnable::Bit(self.builder.alloc_and1(nc, eb, loc))
                    }
                    (TriEnable::Always, TriEnable::Bit(eb)) => TriEnable::Bit(self.builder.alloc_or1(cond_1b, eb, loc)),
                    (TriEnable::Bit(tb), TriEnable::Always) => {
                        let nc = self.builder.alloc_not1(cond_1b, loc);
                        TriEnable::Bit(self.builder.alloc_or1(nc, tb, loc))
                    }
                    (TriEnable::Bit(tb), TriEnable::Bit(eb)) => {
                        if tb == eb {
                            TriEnable::Bit(tb)
                        } else {
                            let f4 = cf || self.builder.node_shape(tb).2 || self.builder.node_shape(eb).2;
                            let m = self.builder.alloc_op(NetOp::Mux, vec![cond_1b, tb, eb], 1, false, f4, loc);
                            TriEnable::Bit(m)
                        }
                    }
                    _ => {
                        let tm = self.tri_enable_to_mask(t_en, w, loc);
                        let em = self.tri_enable_to_mask(e_en, w, loc);
                        let f4 = cf || self.builder.node_shape(tm).2 || self.builder.node_shape(em).2;
                        let m = self.builder.alloc_op(NetOp::Mux, vec![cond_1b, tm, em], w, false, f4, loc);
                        if w == 1 {
                            TriEnable::Bit(m)
                        } else {
                            TriEnable::Mask(m)
                        }
                    }
                };
                Some(TriObjVal::Packed { en, data })
            }
            (TriObjVal::Struct(tf), TriObjVal::Struct(ef)) => {
                let ty_fields = match ty {
                    RtlType::UnpackedStruct { fields, .. } => fields.as_slice(),
                    _ => &[],
                };
                let mut out = Vec::with_capacity(tf.len());
                for ((fname, tsub), (_, esub)) in tf.into_iter().zip(ef) {
                    let fty = ty_fields.iter().find(|(n, _)| n == &fname).map(|(_, t)| t)?;
                    out.push((fname, self.mux_tri_obj_val(cond_1b, tsub, esub, fty, loc)?));
                }
                Some(TriObjVal::Struct(out))
            }
            (TriObjVal::Elems { left, right, elems: te }, TriObjVal::Elems { elems: ee, .. }) => {
                let elem_ty = match ty {
                    RtlType::UnpackedArray { elem, dims } if dims.len() > 1 => {
                        RtlType::UnpackedArray { elem: elem.clone(), dims: dims[1..].to_vec() }
                    }
                    RtlType::UnpackedArray { elem, .. } => (**elem).clone(),
                    _ => return None,
                };
                let mut out = Vec::with_capacity(te.len());
                for (tsub, esub) in te.into_iter().zip(ee) {
                    out.push(self.mux_tri_obj_val(cond_1b, tsub, esub, &elem_ty, loc)?);
                }
                Some(TriObjVal::Elems { left, right, elems: out })
            }
            _ => None,
        }
    }

    fn drive_bound_lhs_tristate(
        &mut self,
        arena: &ExprArena,
        lhs_eid: ExprId,
        rhs_val: TriObjVal,
        kind: DriverKind,
        loc: Loc,
    ) {
        let lhs_expr = arena.get(lhs_eid);
        match &lhs_expr.kind {
            ExprKind::Symbol(sid) => {
                if let Some(slot) = self.sym_slots.get(sid).cloned() {
                    self.drive_obj_slot_tristate(&slot, rhs_val, kind, loc);
                }
            }
            ExprKind::Concat(parts) => {
                let TriObjVal::Packed { en, data: rv } = rhs_val else {
                    self.builder.err(loc, "concatenation LHS requires packed RHS value");
                    return;
                };
                let (total_w, _, four) = self.builder.node_shape(rv);
                let mut hi_cursor = total_w;
                for &part_eid in parts {
                    let pw = arena.get(part_eid).ty.bit_width().unwrap_or(1);
                    if hi_cursor < pw {
                        break;
                    }
                    let lo = hi_cursor - pw;
                    let slice =
                        self.builder.alloc_op(NetOp::Slice { hi: hi_cursor - 1, lo }, vec![rv], pw, false, four, loc);
                    let part_en = self.slice_tri_rhs_en(en, lo, pw, loc);
                    self.drive_bound_lhs_tristate(
                        arena,
                        part_eid,
                        TriObjVal::Packed { en: part_en, data: slice },
                        kind,
                        loc,
                    );
                    hi_cursor = lo;
                }
            }
            _ => {
                if let Some((slot, bit_lo, bit_w)) = self.resolve_const_lhs_slice(arena, lhs_eid, loc) {
                    if let ObjSlot::Packed(sidx) = slot {
                        if let TriObjVal::Packed { en, data: rv } = rhs_val {
                            let resized = self.builder.resize_val(rv, bit_w, false, false, loc);
                            let resized_en = match en {
                                TriEnable::Mask(m) => {
                                    let rm = self.builder.resize_val(m, bit_w, false, false, loc);
                                    if bit_w == 1 {
                                        TriEnable::Bit(rm)
                                    } else {
                                        TriEnable::Mask(rm)
                                    }
                                }
                                other => other,
                            };
                            self.slots[sidx].add_tristate_driver(
                                bit_lo,
                                bit_lo + bit_w - 1,
                                resized,
                                resized_en,
                                kind,
                                loc,
                            );
                        }
                    } else if bit_lo == 0 {
                        self.drive_obj_slot_tristate(&slot, rhs_val, kind, loc);
                    }
                } else {
                    self.builder.err(loc, "continuous assignment LHS must have constant bit/element bounds");
                }
            }
        }
    }

    fn drive_obj_slot_tristate(&mut self, slot: &ObjSlot, val: TriObjVal, kind: DriverKind, loc: Loc) {
        match (slot, val) {
            (ObjSlot::Packed(sidx), TriObjVal::Packed { en, data }) => {
                let w = self.slots[*sidx].width;
                let resized = self.builder.resize_val(data, w, false, self.slots[*sidx].signed, loc);
                let resized_en = match en {
                    TriEnable::Mask(m) => {
                        let rm = self.builder.resize_val(m, w, false, false, loc);
                        if w == 1 {
                            TriEnable::Bit(rm)
                        } else {
                            TriEnable::Mask(rm)
                        }
                    }
                    other => other,
                };
                self.slots[*sidx].add_tristate_driver(0, w - 1, resized, resized_en, kind, loc);
            }
            (ObjSlot::Struct(sfields), TriObjVal::Struct(vfields)) => {
                for (fname, fslot) in sfields {
                    if let Some((_, fv)) = vfields.iter().find(|(n, _)| n == fname) {
                        self.drive_obj_slot_tristate(fslot, fv.clone(), kind, loc);
                    }
                }
            }
            (ObjSlot::Elems { elems: selems, .. }, TriObjVal::Elems { elems: velems, .. }) => {
                for (es, ev) in selems.iter().zip(velems) {
                    self.drive_obj_slot_tristate(es, ev, kind, loc);
                }
            }
            _ => {
                self.builder.err(loc, "incompatible aggregate port/continuous connection");
            }
        }
    }

    fn resolve_const_lhs_slice(&mut self, arena: &ExprArena, eid: ExprId, _loc: Loc) -> Option<(ObjSlot, u32, u32)> {
        let e = arena.get(eid);
        match &e.kind {
            ExprKind::Symbol(sid) => {
                let slot = self.sym_slots.get(sid)?.clone();
                let w = e.ty.bit_width().unwrap_or(0);
                Some((slot, 0, w))
            }
            ExprKind::Member { base, field, packed_slice } => {
                let (base_slot, base_lo, _) = self.resolve_const_lhs_slice(arena, *base, _loc)?;
                if let Some((f_lo, f_w)) = *packed_slice {
                    return Some((base_slot, base_lo + f_lo, f_w));
                }
                if let ObjSlot::Struct(fields) = base_slot {
                    let (_, fslot) = fields.into_iter().find(|(n, _)| n == field)?;
                    let w = e.ty.bit_width().unwrap_or(0);
                    return Some((fslot, 0, w));
                }
                None
            }
            ExprKind::BitSelect { base, index, bounds, elem_width } => {
                let (base_slot, base_lo, base_w) = self.resolve_const_lhs_slice(arena, *base, _loc)?;
                let icv = arena.get(*index).cval.as_ref()?;
                if !icv.known() {
                    return None;
                }
                let off = sv_semantic::expr::map_bit_offset(icv.i(), *bounds, *elem_width, base_w)?;
                Some((base_slot, base_lo + off, *elem_width))
            }
            ExprKind::PartSelect { base, msb, lsb, bounds, elem_width } => {
                let (base_slot, base_lo, base_w) = self.resolve_const_lhs_slice(arena, *base, _loc)?;
                let low_idx = if bounds.0 >= bounds.1 { (*msb).min(*lsb) } else { (*msb).max(*lsb) };
                let count = (((*msb - *lsb).unsigned_abs() as u32) + 1) * (*elem_width);
                let off = sv_semantic::expr::map_bit_offset(low_idx, *bounds, *elem_width, base_w)?;
                Some((base_slot, base_lo + off, count))
            }
            ExprKind::IndexedPartSelect { base, base_idx, width, ascending, bounds, elem_width } => {
                let (base_slot, base_lo, base_w) = self.resolve_const_lhs_slice(arena, *base, _loc)?;
                let icv = arena.get(*base_idx).cval.as_ref()?;
                if !icv.known() {
                    return None;
                }
                let span = (width.saturating_sub(1)) as i128;
                let (lo_sv, hi_sv) = if *ascending { (icv.i(), icv.i() + span) } else { (icv.i() - span, icv.i()) };
                let phys_idx = if bounds.0 >= bounds.1 { lo_sv } else { hi_sv };
                let off = sv_semantic::expr::map_bit_offset(phys_idx, *bounds, *elem_width, base_w)?;
                Some((base_slot, base_lo + off, (*width) * (*elem_width)))
            }
            ExprKind::ArrayIndex { base, index, dim } => {
                let (base_slot, _, _) = self.resolve_const_lhs_slice(arena, *base, _loc)?;
                let icv = arena.get(*index).cval.as_ref()?;
                if !icv.known() {
                    return None;
                }
                let min_b = dim.0.min(dim.1);
                let max_b = dim.0.max(dim.1);
                if icv.i() < min_b || icv.i() > max_b {
                    return None;
                }
                if let ObjSlot::Elems { elems, .. } = base_slot {
                    let eslot = elems.get((icv.i() - min_b) as usize)?.clone();
                    let w = e.ty.bit_width().unwrap_or(0);
                    return Some((eslot, 0, w));
                }
                None
            }
            _ => None,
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
            (ObjSlot::Elems { elems: selems, .. }, ObjVal::Elems { elems: velems, .. }) => {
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

    fn collect_sva_recursive(
        &mut self,
        inst_id: InstanceId,
        sva_arena: &mut ExprArena,
        properties: &mut Vec<BoundProperty>,
    ) {
        if self.boxed.contains(&inst_id) {
            return;
        }
        let mut binder = SvaBinder::new(self.trees, self.design, sva_arena);
        let bound = binder.bind_instance_properties(inst_id);
        let diags = binder.diags;
        self.flush_expr_diags(diags);
        properties.extend(bound);

        let children = self.design.instance(inst_id).children.clone();
        for cid in children {
            self.collect_sva_recursive(cid, sva_arena, properties);
        }
    }

    fn collect_unrolled_sva(
        &mut self,
        sva_arena: &mut ExprArena,
        properties: &mut Vec<BoundProperty>,
        prop_locals: &mut Vec<Option<FxMap<LocalId, ObjVal>>>,
        unrolled_enables: &mut Vec<Option<ValueId>>,
    ) {
        if self.proc_unrolled_asserts.is_empty() {
            return;
        }
        let unrolled = std::mem::take(&mut self.proc_unrolled_asserts);
        for ua in unrolled {
            if self.boxed.contains(&ua.inst_id) {
                continue;
            }
            let mut binder = SvaBinder::new(self.trees, self.design, sva_arena);
            binder.extra_local_decls = ua.local_decls;
            binder.extra_local_typedefs = ua.local_typedefs;
            let inherited_clk = ua.proc_root.as_ref().and_then(|(ptree, pnode, pinst, pscope, pgens)| {
                binder.extract_procedural_clock(*ptree, *pnode, *pinst, pscope, pgens)
            });
            let bound = binder.bind_concurrent_assert(
                ua.tree_idx,
                ua.node,
                ua.inst_id,
                &ua.scope_prefix,
                &ua.gen_consts,
                inherited_clk,
            );
            let diags = binder.diags;
            self.flush_expr_diags(diags);
            if let Some(bp) = bound {
                properties.push(bp);
                prop_locals.push(Some(ua.local_vals));
                unrolled_enables.push(Some(ua.reach));
            }
        }
    }

    fn lower_sva_properties(
        &mut self,
        sva_arena: &ExprArena,
        properties: &[BoundProperty],
        prop_locals: &[Option<FxMap<LocalId, ObjVal>>],
    ) -> Vec<Option<ValueId>> {
        let mut out = vec![None; sva_arena.exprs.len()];
        let empty_syms = FxMap::default();
        let empty_locals = FxMap::default();
        let sym_slots = std::rc::Rc::clone(&self.sym_slots);
        let placeholders = std::rc::Rc::clone(&self.slot_placeholders);
        let config = self.config;
        let mut builder = std::mem::replace(&mut self.builder, NetBuilder::new(String::new(), Vec::new()));

        for (idx, prop) in properties.iter().enumerate() {
            let cur_locals = prop_locals.get(idx).and_then(|o| o.as_ref()).unwrap_or(&empty_locals);
            lower_bound_property_exprs(
                sva_arena,
                prop,
                config,
                &sym_slots,
                &placeholders,
                &empty_syms,
                cur_locals,
                self,
                &mut builder,
                &mut out,
            );
        }

        self.builder = builder;
        out
    }
}

#[allow(clippy::too_many_arguments)]
fn lower_bound_property_exprs<I: FuncInliner>(
    arena: &ExprArena,
    prop: &BoundProperty,
    config: &LowerConfig,
    sym_slots: &FxMap<SymbolId, ObjSlot>,
    placeholders: &[ValueId],
    empty_syms: &FxMap<SymbolId, ObjVal>,
    empty_locals: &FxMap<sv_semantic::LocalId, ObjVal>,
    inliner: &mut I,
    builder: &mut NetBuilder,
    out: &mut [Option<ValueId>],
) {
    let mut lower_one =
        |eid: ExprId, is_clk_sig: bool, active_clock: Option<ClockSpec>, builder: &mut NetBuilder| -> Option<ValueId> {
            let idx = eid.0 as usize;
            if let Some(existing) = out.get(idx).and_then(|v| *v) {
                return Some(existing);
            }
            let loc = arena.get(eid).loc;
            let mut lowerer = ExprLowerer {
                arena,
                config,
                active_clock,
                sym_slots,
                slot_placeholders: placeholders,
                cur_syms: empty_syms,
                cur_locals: empty_locals,
                inliner,
            };
            let raw = lowerer.lower_packed(builder, eid)?;
            let val = if is_clk_sig { extract_lsb_bit0(builder, raw, loc) } else { raw };
            if let Some(slot) = out.get_mut(idx) {
                *slot = Some(val);
            }
            Some(val)
        };

    fn resolve_sva_clock<F>(clock: &SvaClock, lower_one: &mut F, builder: &mut NetBuilder) -> Option<ClockSpec>
    where
        F: FnMut(ExprId, bool, Option<ClockSpec>, &mut NetBuilder) -> Option<ValueId>,
    {
        let sig_val = lower_one(clock.signal, true, None, builder);
        let clk_spec = sig_val.and_then(|signal| match clock.edge {
            SvaEdge::Posedge => Some(ClockSpec { signal, edge: Edge::Posedge }),
            SvaEdge::Negedge => Some(ClockSpec { signal, edge: Edge::Negedge }),
            SvaEdge::AnyEdge => None,
        });
        if let Some(iff_e) = clock.iff {
            let _ = lower_one(iff_e, false, clk_spec, builder);
        }
        clk_spec
    }

    fn walk_seq<F>(seq: &SeqExpr, clk: Option<ClockSpec>, lower_one: &mut F, builder: &mut NetBuilder)
    where
        F: FnMut(ExprId, bool, Option<ClockSpec>, &mut NetBuilder) -> Option<ValueId>,
    {
        match seq {
            SeqExpr::Bool(e) => {
                let _ = lower_one(*e, false, clk, builder);
            }
            SeqExpr::Delay { lhs, rhs, .. } => {
                if let Some(l) = lhs {
                    walk_seq(l, clk, lower_one, builder);
                }
                walk_seq(rhs, clk, lower_one, builder);
            }
            SeqExpr::Fusion(a, b)
            | SeqExpr::And(a, b)
            | SeqExpr::Or(a, b)
            | SeqExpr::Intersect(a, b)
            | SeqExpr::Within(a, b) => {
                walk_seq(a, clk, lower_one, builder);
                walk_seq(b, clk, lower_one, builder);
            }
            SeqExpr::Repeat { seq: inner, .. } | SeqExpr::FirstMatch(inner) => {
                walk_seq(inner, clk, lower_one, builder);
            }
            SeqExpr::MatchItems { seq: inner, assigns, calls } => {
                walk_seq(inner, clk, lower_one, builder);
                for (_, rhs) in assigns {
                    let _ = lower_one(*rhs, false, clk, builder);
                }
                for call in calls {
                    for &arg in &call.args {
                        let _ = lower_one(arg, false, clk, builder);
                    }
                }
            }
            SeqExpr::Throughout { cond, seq: inner } => {
                let _ = lower_one(*cond, false, clk, builder);
                walk_seq(inner, clk, lower_one, builder);
            }
            SeqExpr::Clocked { clock, seq: inner } => {
                let inner_clk = resolve_sva_clock(clock, lower_one, builder).or(clk);
                walk_seq(inner, inner_clk, lower_one, builder);
            }
        }
    }

    fn walk_prop<F>(p: &PropExpr, clk: Option<ClockSpec>, lower_one: &mut F, builder: &mut NetBuilder)
    where
        F: FnMut(ExprId, bool, Option<ClockSpec>, &mut NetBuilder) -> Option<ValueId>,
    {
        match p {
            PropExpr::Seq(s) | PropExpr::Strong(s) | PropExpr::Weak(s) => walk_seq(s, clk, lower_one, builder),
            PropExpr::Not(inner)
            | PropExpr::Nexttime { prop: inner, .. }
            | PropExpr::Always { prop: inner, .. }
            | PropExpr::Eventually { prop: inner, .. } => walk_prop(inner, clk, lower_one, builder),
            PropExpr::And(a, b)
            | PropExpr::Or(a, b)
            | PropExpr::Implies(a, b)
            | PropExpr::Iff(a, b)
            | PropExpr::Until { lhs: a, rhs: b, .. } => {
                walk_prop(a, clk, lower_one, builder);
                walk_prop(b, clk, lower_one, builder);
            }
            PropExpr::OverlappedImplication { lhs, rhs }
            | PropExpr::NonOverlappedImplication { lhs, rhs }
            | PropExpr::FollowedBy { lhs, rhs, .. } => {
                walk_seq(lhs, clk, lower_one, builder);
                walk_prop(rhs, clk, lower_one, builder);
            }
            PropExpr::IfElse { cond, then_prop, else_prop } => {
                let _ = lower_one(*cond, false, clk, builder);
                walk_prop(then_prop, clk, lower_one, builder);
                if let Some(ep) = else_prop {
                    walk_prop(ep, clk, lower_one, builder);
                }
            }
            PropExpr::AcceptOn { cond, prop: inner, .. } => {
                let _ = lower_one(*cond, false, clk, builder);
                walk_prop(inner, clk, lower_one, builder);
            }
            PropExpr::Clocked { clock, prop: inner } => {
                let inner_clk = resolve_sva_clock(clock, lower_one, builder).or(clk);
                walk_prop(inner, inner_clk, lower_one, builder);
            }
        }
    }

    let top_clk = prop.clock.as_ref().and_then(|c| resolve_sva_clock(c, &mut lower_one, builder));
    if let Some(dis) = prop.disable_iff {
        let _ = lower_one(dis, false, top_clk, builder);
    }
    walk_prop(&prop.expr, top_clk, &mut lower_one, builder);
}

struct ExternalPropInliner;

impl FuncInliner for ExternalPropInliner {
    fn inline_func_call(
        &mut self,
        builder: &mut NetBuilder,
        _callee: (usize, NodeId),
        _callee_inst: Option<InstanceId>,
        _callee_scope_prefix: &str,
        _name: &str,
        args: &[ObjVal],
        _ret_ty: &RtlType,
        loc: Loc,
    ) -> Option<ObjVal> {
        let _ = args;
        builder.unsup(loc, "non-constant user function call in external SVA property is not supported");
        None
    }
}

/// Assigns unique full hierarchical names (`<inst_path>.[<scope>.]<leaf>[_<k>]`) to every
/// immediate [`Check`] and concurrent [`BoundProperty`] across the elaborated design.
///
/// Unlabelled checks and properties synthesize `_assert_<n>`, `_assume_<n>`, `_cover_<n>`, or
/// `_restrict_<n>` counted from 1 over the design; repeated names (such as unrolled loop
/// iterations, repeated task calls, or split reset/sync branches) receive a `_<k>` suffix.
fn assign_check_and_property_names(
    design: &ElaboratedDesign,
    checks: &mut [Check],
    check_scopes: &[(InstanceId, String)],
    properties: &[BoundProperty],
) -> Vec<String> {
    debug_assert_eq!(checks.len(), check_scopes.len());
    let mut unnamed = [0u32; 4];
    let mut seen: FxMap<String, u32> = FxMap::default();
    let mut qualify = |inst: InstanceId, scope_prefix: &str, label: Option<String>, slot: usize, kind: &str| {
        let leaf = label.unwrap_or_else(|| {
            unnamed[slot] += 1;
            format!("_{kind}_{}", unnamed[slot])
        });
        let scope = scope_prefix.trim_matches('.');
        let path = &design.instance(inst).path;
        let name = if scope.is_empty() { format!("{path}.{leaf}") } else { format!("{path}.{scope}.{leaf}") };
        let n = seen.entry(name.clone()).or_insert(0);
        *n += 1;
        if *n == 1 {
            name
        } else {
            format!("{name}_{n}")
        }
    };

    for (c, (inst, scope)) in checks.iter_mut().zip(check_scopes) {
        let (slot, kind) = match c.kind {
            CheckKind::Assert => (0, "assert"),
            CheckKind::Assume => (1, "assume"),
            CheckKind::Cover => (2, "cover"),
        };
        let raw = c.label.take();
        c.label = Some(qualify(*inst, scope, raw, slot, kind));
    }

    properties
        .iter()
        .map(|p| {
            let (slot, kind) = match p.kind {
                sv_semantic::PropKind::Assert => (0, "assert"),
                sv_semantic::PropKind::Assume => (1, "assume"),
                sv_semantic::PropKind::Cover => (2, "cover"),
                sv_semantic::PropKind::Restrict => (3, "restrict"),
            };
            qualify(p.instance, &p.scope_prefix, p.label.clone(), slot, kind)
        })
        .collect()
}

pub(crate) fn lower_external_property_on_netlist(
    nl: &mut Netlist,
    trees: &[Tree],
    design: &ElaboratedDesign,
    arena: &ExprArena,
    prop: &BoundProperty,
    allow_four_state_ops: bool,
) -> Result<Vec<(ExprId, ValueId)>, Vec<NetlistDiag>> {
    let mut builder = NetBuilder::from_netlist(nl);
    let max_file = arena
        .exprs
        .iter()
        .map(|e| e.loc.file as usize)
        .chain(std::iter::once(prop.loc.file as usize))
        .max()
        .unwrap_or(0);
    while builder.files.len() <= max_file {
        let idx = builder.files.len();
        let name = design.files.get(idx).cloned().unwrap_or_else(|| "<property>".into());
        builder.files.push(name);
    }

    let trace_map: FxMap<&str, ValueId> =
        nl.traces.iter().chain(&nl.table_words).map(|tr| (tr.name.as_str(), tr.value)).collect();
    let mem_map: FxMap<&str, MemId> = nl.memories.iter().map(|m| (m.name.as_str(), m.id)).collect();
    let mut sym_slots: FxMap<SymbolId, ObjSlot> = FxMap::default();
    let mut placeholders: Vec<ValueId> = Vec::new();

    fn rebuild_agg_slot(
        full_path: &str,
        ty: &RtlType,
        trace_map: &FxMap<&str, ValueId>,
        placeholders: &mut Vec<ValueId>,
    ) -> Option<ObjSlot> {
        if ty.integral_shape().is_some() {
            let vid = *trace_map.get(full_path)?;
            let idx = placeholders.len();
            placeholders.push(vid);
            return Some(ObjSlot::Packed(idx));
        }
        match ty {
            RtlType::UnpackedStruct { is_union: false, fields, .. } => {
                let mut out = Vec::with_capacity(fields.len());
                for (fname, fty) in fields {
                    let sub_path = format!("{full_path}.{fname}");
                    out.push((fname.clone(), rebuild_agg_slot(&sub_path, fty, trace_map, placeholders)?));
                }
                Some(ObjSlot::Struct(out))
            }
            RtlType::UnpackedArray { elem, dims } if !dims.is_empty() => {
                let (left, right) = dims[0];
                let min_b = left.min(right);
                let max_b = left.max(right);
                let sub_ty = if dims.len() > 1 {
                    RtlType::UnpackedArray { elem: elem.clone(), dims: dims[1..].to_vec() }
                } else {
                    (**elem).clone()
                };
                let mut elems = Vec::new();
                for sv_idx in min_b..=max_b {
                    let sub_path = format!("{full_path}[{sv_idx}]");
                    elems.push(rebuild_agg_slot(&sub_path, &sub_ty, trace_map, placeholders)?);
                }
                Some(ObjSlot::Elems { left, right, elems })
            }
            _ => None,
        }
    }

    for (idx, sym) in design.symbols.iter().enumerate() {
        let sid = SymbolId(idx as u32);
        if let Some(vid) = nl.symbol_value(sid) {
            let sidx = placeholders.len();
            placeholders.push(vid);
            sym_slots.insert(sid, ObjSlot::Packed(sidx));
        } else if matches!(sym.kind, SymbolKind::Param { .. } | SymbolKind::Genvar) {
            if let Some(cv) = &sym.cval {
                sym_slots.insert(sid, ObjSlot::Const(cv.clone(), sym.ty.is_four_state()));
            }
        } else if let Some(&mid) = mem_map.get(sym.full_path.as_str()) {
            sym_slots.insert(sid, ObjSlot::Memory(mid));
        } else if let Some(slot) = rebuild_agg_slot(&sym.full_path, &sym.ty, &trace_map, &mut placeholders) {
            sym_slots.insert(sid, slot);
        }
    }

    let config = LowerConfig { allow_four_state_ops, ..LowerConfig::default() };
    let empty_syms = FxMap::default();
    let mut owned_arena;
    let mut owned_prop;
    let mut ext_locals = FxMap::default();
    let mut ext_prophecy_sids = Vec::new();
    let (arena_ref, prop_ref): (&ExprArena, &BoundProperty) = if !prop.sva_locals.is_empty() {
        owned_arena = arena.clone();
        owned_prop = prop.clone();
        let prophecy = if crate::sva_locals::prop_has_match_items(&owned_prop.expr) {
            crate::sva_locals::desugar_property_locals(&mut owned_arena, &mut owned_prop)
        } else {
            owned_prop.sva_locals.iter().map(|(id, ty, _)| (*id, ty.clone())).collect()
        };
        if !prophecy.is_empty() {
            ext_prophecy_sids =
                crate::sva_locals::alloc_prophecy_states(&mut builder, &prophecy, owned_prop.loc, &mut ext_locals);
        } else if !owned_prop.sva_locals.is_empty() {
            for (lid, ty, _) in &owned_prop.sva_locals {
                if let Some((w, s, four)) = ty.integral_shape() {
                    let z = builder.alloc_const(CVal::new(w, s, 0), four, owned_prop.loc);
                    ext_locals.insert(*lid, ObjVal::Packed(z));
                }
            }
        }
        (&owned_arena, &owned_prop)
    } else {
        (arena, prop)
    };
    let mut lowered_map: Vec<Option<ValueId>> = vec![None; arena_ref.exprs.len()];

    if trees.is_empty() {
        let mut inliner = ExternalPropInliner;
        lower_bound_property_exprs(
            arena_ref,
            prop_ref,
            &config,
            &sym_slots,
            &placeholders,
            &empty_syms,
            &ext_locals,
            &mut inliner,
            &mut builder,
            &mut lowered_map,
        );
    } else {
        let slots: Vec<SignalSlot> = placeholders
            .iter()
            .map(|&vid| {
                let vn = nl.value(vid);
                SignalSlot {
                    name: vn.name.clone().unwrap_or_default(),
                    width: vn.width,
                    signed: vn.signed,
                    four_state: vn.four_state,
                    is_net: false,
                    placeholder: vid,
                    init: None,
                    loc: vn.loc,
                    drivers: Vec::new(),
                    free: FreeKind::Undriven,
                    pull: None,
                    wired_op: None,
                    top_inout: None,
                }
            })
            .collect();
        let sym_rc = std::rc::Rc::new(sym_slots);
        let ph_rc = std::rc::Rc::new(placeholders);
        let mut lowerer = DesignLowerer {
            trees,
            design,
            config: &config,
            builder: NetBuilder::new(nl.top.clone(), Vec::new()),
            slots,
            slot_placeholders: std::rc::Rc::clone(&ph_rc),
            sym_slots: std::rc::Rc::clone(&sym_rc),
            eligible_memories: FxSet::default(),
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
            translate_off_lines: FxMap::default(),
            static_local_slots: FxMap::default(),
            static_local_bindings: FxMap::default(),
        };
        lower_bound_property_exprs(
            arena_ref,
            prop_ref,
            &config,
            &sym_rc,
            &ph_rc,
            &empty_syms,
            &ext_locals,
            &mut lowerer,
            &mut builder,
            &mut lowered_map,
        );
    }

    if !builder.diags.is_empty() {
        return Err(builder.diags);
    }

    if !ext_prophecy_sids.is_empty() {
        if let Some(clk) = &prop_ref.clock {
            let edge = match clk.edge {
                sv_semantic::sva_ir::SvaEdge::Negedge => Edge::Negedge,
                _ => Edge::Posedge,
            };
            if let Some(sig) = lowered_map.get(clk.signal.0 as usize).copied().flatten() {
                let cspec = ClockSpec { signal: sig, edge };
                for sid in ext_prophecy_sids {
                    builder.states[sid.0 as usize].clock = Some(cspec);
                }
            }
        }
    }

    let mut pairs: Vec<(ExprId, ValueId)> =
        lowered_map.into_iter().enumerate().filter_map(|(i, opt)| opt.map(|vid| (ExprId(i as u32), vid))).collect();

    let old_val_len = nl.values.len();
    let old_samp_len = nl.sampled.len();
    let old_state_len = nl.states.len();
    if builder.nodes.len() > old_val_len || builder.sampled.len() > old_samp_len || builder.states.len() > old_state_len
    {
        let resolve_alias = |mut v: ValueId| -> ValueId {
            while let BuildKind::Alias(next) = builder.nodes[v.0 as usize].kind {
                v = next;
            }
            v
        };
        // The index is also the value id / bit number, and the body borrows the container again.
        #[allow(clippy::needless_range_loop)]
        for i in old_val_len..builder.nodes.len() {
            let bn = &builder.nodes[i];
            let kind = match &bn.kind {
                BuildKind::Placeholder | BuildKind::Alias(_) => ValueKind::Const(CVal::new(bn.width, bn.signed, 0)),
                BuildKind::Input(pi) => ValueKind::Input(*pi),
                BuildKind::Const(cv) => ValueKind::Const(cv.clone()),
                BuildKind::StateOut(sid) => ValueKind::StateOut(*sid),
                BuildKind::Op { op, args } => {
                    ValueKind::Op { op: op.clone(), args: args.iter().map(|&a| resolve_alias(a)).collect() }
                }
                BuildKind::MemRead { mem, addr } => ValueKind::MemRead { mem: *mem, addr: resolve_alias(*addr) },
                BuildKind::Sampled(si) => ValueKind::Sampled(*si),
                BuildKind::Undriven(ui) => ValueKind::Undriven(*ui),
            };
            nl.values.push(ValueNode {
                id: ValueId(i as u32),
                width: bn.width,
                signed: bn.signed,
                four_state: bn.four_state,
                kind,
                name: bn.name.clone(),
                loc: bn.loc,
            });
        }
        for sn in builder.sampled.into_iter().skip(old_samp_len) {
            let mut sn = sn;
            sn.expr = resolve_alias(sn.expr);
            if let Some(clk) = &mut sn.clock {
                clk.signal = resolve_alias(clk.signal);
            }
            if let Some(g) = &mut sn.gate {
                *g = resolve_alias(*g);
            }
            sn.out = resolve_alias(sn.out);
            nl.sampled.push(sn);
        }
        for mut st in builder.states.into_iter().skip(old_state_len) {
            st.next = resolve_alias(st.next);
            st.out = resolve_alias(st.out);
            if let Some(clk) = &mut st.clock {
                clk.signal = resolve_alias(clk.signal);
            }
            if let Some(le) = &mut st.latch_enable {
                *le = resolve_alias(*le);
            }
            nl.states.push(st);
        }
        for (_, vid) in &mut pairs {
            *vid = resolve_alias(*vid);
        }

        let orig_prop_len = nl.prop_expr_values.len();
        for &(_, vid) in &pairs {
            nl.prop_expr_values.push(Some(vid));
        }
        nl.toposort();
        for (idx, (_, vid)) in pairs.iter_mut().enumerate() {
            if let Some(Some(remapped)) = nl.prop_expr_values.get(orig_prop_len + idx) {
                *vid = *remapped;
            }
        }
        nl.prop_expr_values.truncate(orig_prop_len);
    }

    Ok(pairs)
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

#[derive(Clone, Copy, PartialEq, Eq)]
enum ProcScanMode {
    Initial,
    Comb,
    Clocked((InstanceId, usize)),
}

fn prescan_eligible_memories(trees: &[Tree], design: &ElaboratedDesign, top_id: InstanceId) -> FxSet<SymbolId> {
    let mut candidates: FxSet<SymbolId> = FxSet::default();
    let mut all_insts: Vec<InstanceId> = Vec::new();
    fn gather_insts(
        design: &ElaboratedDesign,
        id: InstanceId,
        insts: &mut Vec<InstanceId>,
        cands: &mut FxSet<SymbolId>,
    ) {
        insts.push(id);
        let inst = design.instance(id);
        for &sid in &inst.symbols {
            let sym = design.symbol(sid);
            if sym.kind == SymbolKind::Var {
                if let RtlType::UnpackedArray { elem, dims } = &sym.ty {
                    if dims.len() == 1 && elem.integral_shape().is_some_and(|(w, _, _)| w > 0) {
                        cands.insert(sid);
                    }
                }
            }
        }
        for &cid in &inst.children {
            gather_insts(design, cid, insts, cands);
        }
    }
    gather_insts(design, top_id, &mut all_insts, &mut candidates);
    if candidates.is_empty() {
        return candidates;
    }

    let mut disqualified: FxSet<SymbolId> = FxSet::default();
    let mut clocked_writers: FxMap<SymbolId, FxSet<(InstanceId, usize)>> = FxMap::default();

    let mark_aggregate_sym_uses = |arena: &ExprArena, disq: &mut FxSet<SymbolId>| {
        let mut indexed_bases: FxSet<u32> = FxSet::default();
        for e in &arena.exprs {
            if let ExprKind::ArrayIndex { base, .. } = &e.kind {
                if matches!(arena.get(*base).kind, ExprKind::Symbol(_)) {
                    indexed_bases.insert(base.0);
                }
            }
        }
        for (idx, e) in arena.exprs.iter().enumerate() {
            if let ExprKind::Symbol(sid) = e.kind {
                if candidates.contains(&sid) && !indexed_bases.contains(&(idx as u32)) {
                    disq.insert(sid);
                }
            }
        }
    };

    fn mark_lhs_root_syms(arena: &ExprArena, eid: ExprId, cands: &FxSet<SymbolId>, disq: &mut FxSet<SymbolId>) {
        match &arena.get(eid).kind {
            ExprKind::Symbol(sid) => {
                if cands.contains(sid) {
                    disq.insert(*sid);
                }
            }
            ExprKind::Concat(parts) => {
                for &p in parts {
                    mark_lhs_root_syms(arena, p, cands, disq);
                }
            }
            ExprKind::Member { base, .. }
            | ExprKind::BitSelect { base, .. }
            | ExprKind::PartSelect { base, .. }
            | ExprKind::IndexedPartSelect { base, .. }
            | ExprKind::ArrayIndex { base, .. } => {
                mark_lhs_root_syms(arena, *base, cands, disq);
            }
            _ => {}
        }
    }

    let scope_gen_consts = |inst_id: InstanceId, scope_prefix: &str| -> Vec<(String, CVal)> {
        let inst = design.instance(inst_id);
        let mut scoped: Vec<(usize, String, CVal)> = Vec::new();
        for &sid in &inst.symbols {
            let sym = design.symbol(sid);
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
        scoped.into_iter().map(|(_, n, cv)| (n, cv)).collect()
    };

    for &inst_id in &all_insts {
        let inst = design.instance(inst_id);

        // 1. Net declaration continuous assignments.
        for &sid in &inst.symbols {
            let sym = design.symbol(sid);
            if sym.is_net_with_init() {
                if let Some((tr, nd)) = sym.init_node {
                    let gcs = scope_gen_consts(inst_id, &sym.init_scope_prefix);
                    let mut arena = ExprArena::new();
                    let mut binder = ExprBinder::new(trees, design, inst_id, &sym.init_scope_prefix, &gcs, &mut arena);
                    if binder.bind_assigned(tr, nd, &sym.ty).is_some() {
                        mark_aggregate_sym_uses(&arena, &mut disqualified);
                    }
                }
            } else if let Some((tr, nd)) = sym.init_node {
                let gcs = scope_gen_consts(inst_id, &sym.init_scope_prefix);
                let mut arena = ExprArena::new();
                let mut binder = ExprBinder::new(trees, design, inst_id, &sym.init_scope_prefix, &gcs, &mut arena);
                if binder.bind_assigned(tr, nd, &sym.ty).is_some() {
                    mark_aggregate_sym_uses(&arena, &mut disqualified);
                }
            }
        }

        // 2. Child port connections.
        for &cid in &inst.children {
            let child = design.instance(cid);
            for (port_idx, &port_sid) in child.ports.iter().enumerate() {
                let port_sym = design.symbol(port_sid);
                if matches!(port_sym.ty, RtlType::Interface { .. }) {
                    continue;
                }
                let SymbolKind::Port { dir, .. } = port_sym.kind else { continue };
                let conn_opt = child
                    .port_conns
                    .iter()
                    .find(|c| c.port_name.as_deref() == Some(port_sym.name.as_str()))
                    .or_else(|| {
                        child
                            .port_conns
                            .iter()
                            .find(|c| c.port_name.is_none() && !c.wildcard && c.arg_index == port_idx)
                    })
                    .or_else(|| child.port_conns.iter().find(|c| c.wildcard));
                if let Some(conn) = conn_opt {
                    if conn.implicit_named || conn.wildcard {
                        if let Some(psid) = inst.resolve_lexical(&conn.scope_prefix, &port_sym.name) {
                            if candidates.contains(&psid) {
                                disqualified.insert(psid);
                            }
                        }
                    } else if let Some((tr, nd)) = conn.expr {
                        let mut arena = ExprArena::new();
                        let mut binder =
                            ExprBinder::new(trees, design, inst_id, &conn.scope_prefix, &conn.gen_consts, &mut arena);
                        if let Some(eid) = binder.bind_self(tr, nd) {
                            mark_aggregate_sym_uses(&arena, &mut disqualified);
                            if dir != PortDir::Input {
                                mark_lhs_root_syms(&arena, eid, &candidates, &mut disqualified);
                            }
                        }
                    }
                }
            }
        }

        // 3. Concurrent SVA properties.
        {
            let mut sva_arena = ExprArena::new();
            let mut sva_binder = SvaBinder::new(trees, design, &mut sva_arena);
            let _ = sva_binder.bind_instance_properties(inst_id);
            mark_aggregate_sym_uses(&sva_arena, &mut disqualified);
        }

        // 4. Active items (`assign`, gates, `alias`, immediate assertions, procedural blocks).
        for (item_idx, item) in inst.items.iter().enumerate() {
            let t = &trees[item.tree];
            match item.kind {
                ElabItemKind::ContinuousAssign => {
                    for assign_expr in t.children(item.node).filter(|&c| t.kind(c) == SyntaxKind::BinaryExpr) {
                        let kids: Vec<NodeId> =
                            t.children(assign_expr).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
                        if kids.len() != 2 {
                            continue;
                        }
                        let mut arena = ExprArena::new();
                        let le_opt = {
                            let mut binder = ExprBinder::new(
                                trees,
                                design,
                                inst_id,
                                &item.scope_prefix,
                                &item.gen_consts,
                                &mut arena,
                            );
                            let le = binder.bind_self(item.tree, kids[0]);
                            let _ = binder.bind_self(item.tree, kids[1]);
                            le
                        };
                        if let Some(le) = le_opt {
                            mark_lhs_root_syms(&arena, le, &candidates, &mut disqualified);
                        }
                        mark_aggregate_sym_uses(&arena, &mut disqualified);
                    }
                }
                ElabItemKind::GateInst => {
                    let gate_kw = own_first_tok(t, item.node).unwrap_or("");
                    let arg_lists: Vec<NodeId> = subtree_preorder(t, item.node)
                        .into_iter()
                        .filter(|&n| t.kind(n) == SyntaxKind::ArgList)
                        .collect();
                    for al in arg_lists {
                        let args: Vec<NodeId> = t
                            .children(al)
                            .filter(|&c| t.kind(c) != SyntaxKind::Attribute)
                            .filter_map(|c| {
                                if t.kind(c) == SyntaxKind::Arg {
                                    t.children(c).find(|&k| t.kind(k) != SyntaxKind::Attribute)
                                } else {
                                    Some(c)
                                }
                            })
                            .collect();
                        if args.len() < 2 {
                            continue;
                        }
                        let mut arena = ExprArena::new();
                        let out_eids = {
                            let mut binder = ExprBinder::new(
                                trees,
                                design,
                                inst_id,
                                &item.scope_prefix,
                                &item.gen_consts,
                                &mut arena,
                            );
                            let out_slice =
                                if matches!(gate_kw, "buf" | "not") { &args[..args.len() - 1] } else { &args[..1] };
                            let mut outs = Vec::new();
                            for &on in out_slice {
                                if let Some(oe) = binder.bind_self(item.tree, on) {
                                    outs.push(oe);
                                }
                            }
                            for &an in &args {
                                let _ = binder.bind_self(item.tree, an);
                            }
                            outs
                        };
                        for oe in out_eids {
                            mark_lhs_root_syms(&arena, oe, &candidates, &mut disqualified);
                        }
                        mark_aggregate_sym_uses(&arena, &mut disqualified);
                    }
                }
                ElabItemKind::UdpInst => {
                    let arg_lists: Vec<NodeId> = subtree_preorder(t, item.node)
                        .into_iter()
                        .filter(|&n| t.kind(n) == SyntaxKind::ArgList)
                        .collect();
                    for al in arg_lists {
                        let args: Vec<NodeId> = t
                            .children(al)
                            .filter(|&c| t.kind(c) != SyntaxKind::Attribute)
                            .filter_map(|c| {
                                if t.kind(c) == SyntaxKind::Arg {
                                    t.children(c).find(|&k| t.kind(k) != SyntaxKind::Attribute)
                                } else {
                                    Some(c)
                                }
                            })
                            .collect();
                        let mut arena = ExprArena::new();
                        let out_eid = {
                            let mut binder = ExprBinder::new(
                                trees,
                                design,
                                inst_id,
                                &item.scope_prefix,
                                &item.gen_consts,
                                &mut arena,
                            );
                            let oe = args.first().and_then(|&on| binder.bind_self(item.tree, on));
                            for &an in &args {
                                let _ = binder.bind_self(item.tree, an);
                            }
                            oe
                        };
                        if let Some(oe) = out_eid {
                            mark_lhs_root_syms(&arena, oe, &candidates, &mut disqualified);
                        }
                        mark_aggregate_sym_uses(&arena, &mut disqualified);
                    }
                }
                ElabItemKind::NetAlias => {
                    let mut arena = ExprArena::new();
                    let term_eids = {
                        let mut binder =
                            ExprBinder::new(trees, design, inst_id, &item.scope_prefix, &item.gen_consts, &mut arena);
                        let mut outs = Vec::new();
                        for term in t.children(item.node).filter(|&c| t.kind(c) != SyntaxKind::Attribute) {
                            if let Some(te) = binder.bind_self(item.tree, term) {
                                outs.push(te);
                            }
                        }
                        outs
                    };
                    for te in term_eids {
                        mark_lhs_root_syms(&arena, te, &candidates, &mut disqualified);
                    }
                    mark_aggregate_sym_uses(&arena, &mut disqualified);
                }
                ElabItemKind::AssertStmt => {
                    let mut arena = ExprArena::new();
                    let mut binder =
                        ExprBinder::new(trees, design, inst_id, &item.scope_prefix, &item.gen_consts, &mut arena);
                    for c in t.children(item.node) {
                        if t.kind(c) == SyntaxKind::ParenExpr {
                            let _ = binder.bind_self(item.tree, c);
                        }
                    }
                    mark_aggregate_sym_uses(&arena, &mut disqualified);
                }
                ElabItemKind::ProceduralBlock => {
                    let kw = own_first_tok(t, item.node).unwrap_or("");
                    let Some(body) = t.children(item.node).find(|&c| t.kind(c) != SyntaxKind::Attribute) else {
                        continue;
                    };
                    let mode = if kw == "initial" {
                        ProcScanMode::Initial
                    } else if kw == "always_ff" || (kw == "always" && is_edge_timed_stmt(t, body)) {
                        ProcScanMode::Clocked((inst_id, item_idx))
                    } else {
                        ProcScanMode::Comb
                    };
                    let mut locals = FxSet::default();
                    let mut visited_subs = FxSet::default();
                    prescan_proc_node(
                        trees,
                        design,
                        inst_id,
                        &item.scope_prefix,
                        item.tree,
                        body,
                        None,
                        mode,
                        &mut locals,
                        &mut visited_subs,
                        &candidates,
                        &mut disqualified,
                        &mut clocked_writers,
                    );
                    // An array written in the reset branch of an async-reset block is
                    // cleared as a whole on reset: registers, not a memory. Scanning that
                    // branch as combinational code disqualifies what it writes by index.
                    if let (ProcScanMode::Clocked(_), Some(reset_branch)) = (mode, async_reset_branch(t, body)) {
                        let mut locals = FxSet::default();
                        let mut visited_subs = FxSet::default();
                        prescan_proc_node(
                            trees,
                            design,
                            inst_id,
                            &item.scope_prefix,
                            item.tree,
                            reset_branch,
                            None,
                            ProcScanMode::Comb,
                            &mut locals,
                            &mut visited_subs,
                            &candidates,
                            &mut disqualified,
                            &mut clocked_writers,
                        );
                    }
                }
                _ => {}
            }
        }
    }

    candidates
        .into_iter()
        .filter(|s| !disqualified.contains(s) && clocked_writers.get(s).map_or(0, |w| w.len()) <= 1)
        .collect()
}

/// The reset branch of `@(posedge clk or negedge rst_n) if (!rst_n) ... else ...`:
/// the `then` statement of the block's one `if`, when the block has two edge events.
fn async_reset_branch(t: &Tree, stmt: NodeId) -> Option<NodeId> {
    if t.kind(stmt) != SyntaxKind::TimedStmt {
        return None;
    }
    let tc = t.child(stmt, SyntaxKind::TimingControl)?;
    let edges = subtree_preorder(t, tc)
        .into_iter()
        .filter(|&n| t.kind(n) == SyntaxKind::EventExpr)
        .filter(|&n| crate::proc::own_toks(t, n).iter().any(|k| matches!(*k, "posedge" | "negedge")))
        .count();
    if edges < 2 {
        return None;
    }
    let body = t
        .children(stmt)
        .find(|&c| !matches!(t.kind(c), SyntaxKind::TimingControl | SyntaxKind::Attribute | SyntaxKind::StmtLabel))?;
    let top_if = crate::proc::unwrap_single_if_stmt(t, body)?;
    // Children of an `if`: the condition, then the `then` statement.
    t.children(top_if).filter(|&c| !matches!(t.kind(c), SyntaxKind::Attribute | SyntaxKind::StmtLabel)).nth(1)
}

fn is_edge_timed_stmt(t: &Tree, stmt: NodeId) -> bool {
    if t.kind(stmt) != SyntaxKind::TimedStmt {
        return false;
    }
    let Some(tc) = t.child(stmt, SyntaxKind::TimingControl) else {
        return false;
    };
    subtree_preorder(t, tc)
        .into_iter()
        .any(|n| own_first_tok(t, n).is_some_and(|tk| matches!(tk, "posedge" | "negedge")))
}

fn resolve_cst_ref_sym(
    trees: &[Tree],
    design: &ElaboratedDesign,
    inst_id: InstanceId,
    scope_prefix: &str,
    locals: &FxSet<String>,
    t: &Tree,
    node: NodeId,
) -> Option<SymbolId> {
    match t.kind(node) {
        SyntaxKind::NameExpr => {
            let raw = t.bare_text(node);
            let name = raw.trim().strip_prefix('\\').unwrap_or(raw.trim());
            if locals.contains(name) {
                return None;
            }
            design.instance(inst_id).resolve_lexical(scope_prefix, name)
        }
        SyntaxKind::MemberExpr => {
            let raw = t.bare_text(node);
            let path: String = raw.chars().filter(|c| !c.is_whitespace()).collect();
            let first = path.split('.').next().unwrap_or("");
            if locals.contains(first) {
                return None;
            }
            if let Some(psid) = design.instance(inst_id).resolve_lexical(scope_prefix, first) {
                if matches!(design.symbol(psid).ty, RtlType::Interface { .. }) {
                    if let Some((iface_id, _)) = resolve_interface_port(trees, design, inst_id, psid) {
                        let rest = path.strip_prefix(first)?.strip_prefix('.')?;
                        return design.resolve_hierarchical(iface_id, "", rest);
                    }
                }
            }
            design.resolve_hierarchical(inst_id, scope_prefix, &path)
        }
        _ => None,
    }
}

#[allow(clippy::too_many_arguments)]
fn record_proc_lhs_write(
    trees: &[Tree],
    design: &ElaboratedDesign,
    inst_id: InstanceId,
    scope_prefix: &str,
    locals: &FxSet<String>,
    t: &Tree,
    lhs: NodeId,
    indexed: bool,
    mode: ProcScanMode,
    candidates: &FxSet<SymbolId>,
    disqualified: &mut FxSet<SymbolId>,
    clocked_writers: &mut FxMap<SymbolId, FxSet<(InstanceId, usize)>>,
) {
    match t.kind(lhs) {
        SyntaxKind::ParenExpr => {
            for c in t.children(lhs).filter(|&k| t.kind(k) != SyntaxKind::Attribute) {
                record_proc_lhs_write(
                    trees,
                    design,
                    inst_id,
                    scope_prefix,
                    locals,
                    t,
                    c,
                    indexed,
                    mode,
                    candidates,
                    disqualified,
                    clocked_writers,
                );
            }
        }
        SyntaxKind::ConcatExpr => {
            if is_streaming_concat_node(t, lhs) {
                let mut braces = 0u32;
                let mut in_with = false;
                for ch in &t.node(lhs).children {
                    match *ch {
                        Child::Token(i) => match &*t.tokens[i as usize].text {
                            "{" => braces += 1,
                            "," if braces >= 2 => in_with = false,
                            "with" if braces >= 2 => in_with = true,
                            _ => {}
                        },
                        Child::Node(c) if braces >= 2 && !in_with && t.kind(c) != SyntaxKind::Attribute => {
                            record_proc_lhs_write(
                                trees,
                                design,
                                inst_id,
                                scope_prefix,
                                locals,
                                t,
                                c,
                                in_with,
                                mode,
                                candidates,
                                disqualified,
                                clocked_writers,
                            );
                        }
                        _ => {}
                    }
                }
                return;
            }
            for c in t.children(lhs).filter(|&k| t.kind(k) != SyntaxKind::Attribute) {
                record_proc_lhs_write(
                    trees,
                    design,
                    inst_id,
                    scope_prefix,
                    locals,
                    t,
                    c,
                    false,
                    mode,
                    candidates,
                    disqualified,
                    clocked_writers,
                );
            }
        }
        SyntaxKind::SelectExpr => {
            if let Some(base) = t.children(lhs).find(|&k| t.kind(k) != SyntaxKind::Attribute) {
                record_proc_lhs_write(
                    trees,
                    design,
                    inst_id,
                    scope_prefix,
                    locals,
                    t,
                    base,
                    true,
                    mode,
                    candidates,
                    disqualified,
                    clocked_writers,
                );
            }
        }
        SyntaxKind::NameExpr | SyntaxKind::MemberExpr => {
            if let Some(sid) = resolve_cst_ref_sym(trees, design, inst_id, scope_prefix, locals, t, lhs) {
                if candidates.contains(&sid) {
                    if !indexed {
                        disqualified.insert(sid);
                    } else {
                        match mode {
                            ProcScanMode::Comb => {
                                disqualified.insert(sid);
                            }
                            ProcScanMode::Clocked(blk) => {
                                clocked_writers.entry(sid).or_default().insert(blk);
                            }
                            ProcScanMode::Initial => {}
                        }
                    }
                } else if t.kind(lhs) == SyntaxKind::MemberExpr {
                    if let Some(base) = t.children(lhs).find(|&k| t.kind(k) != SyntaxKind::Attribute) {
                        record_proc_lhs_write(
                            trees,
                            design,
                            inst_id,
                            scope_prefix,
                            locals,
                            t,
                            base,
                            indexed,
                            mode,
                            candidates,
                            disqualified,
                            clocked_writers,
                        );
                    }
                }
            } else if t.kind(lhs) == SyntaxKind::MemberExpr {
                if let Some(base) = t.children(lhs).find(|&k| t.kind(k) != SyntaxKind::Attribute) {
                    record_proc_lhs_write(
                        trees,
                        design,
                        inst_id,
                        scope_prefix,
                        locals,
                        t,
                        base,
                        indexed,
                        mode,
                        candidates,
                        disqualified,
                        clocked_writers,
                    );
                }
            }
        }
        _ => {}
    }
}

#[allow(clippy::too_many_arguments)]
fn prescan_proc_node(
    trees: &[Tree],
    design: &ElaboratedDesign,
    inst_id: InstanceId,
    scope_prefix: &str,
    tree_idx: usize,
    node: NodeId,
    parent: Option<(NodeId, bool /* is_select_base */, bool /* in_sys_query */)>,
    mode: ProcScanMode,
    locals: &mut FxSet<String>,
    visited_subs: &mut FxSet<(usize, NodeId)>,
    candidates: &FxSet<SymbolId>,
    disqualified: &mut FxSet<SymbolId>,
    clocked_writers: &mut FxMap<SymbolId, FxSet<(InstanceId, usize)>>,
) {
    let t = &trees[tree_idx];
    let kind = t.kind(node);
    let in_sys_query = parent.is_some_and(|(_, _, q)| q);

    match kind {
        SyntaxKind::SeqBlock => {
            let saved = locals.clone();
            for c in t.children(node) {
                prescan_proc_node(
                    trees,
                    design,
                    inst_id,
                    scope_prefix,
                    tree_idx,
                    c,
                    Some((node, false, in_sys_query)),
                    mode,
                    locals,
                    visited_subs,
                    candidates,
                    disqualified,
                    clocked_writers,
                );
            }
            *locals = saved;
            return;
        }
        SyntaxKind::DataDecl | SyntaxKind::ParamDecl => {
            for decl in t.children(node).filter(|&c| t.kind(c) == SyntaxKind::Declarator) {
                for c in t.children(decl) {
                    if t.kind(c) != SyntaxKind::Name && t.kind(c) != SyntaxKind::Dim {
                        prescan_proc_node(
                            trees,
                            design,
                            inst_id,
                            scope_prefix,
                            tree_idx,
                            c,
                            Some((decl, false, in_sys_query)),
                            mode,
                            locals,
                            visited_subs,
                            candidates,
                            disqualified,
                            clocked_writers,
                        );
                    }
                }
                if let Some(nm_node) = t.child(decl, SyntaxKind::Name) {
                    let raw = t.bare_text(nm_node);
                    let nm = raw.trim().strip_prefix('\\').unwrap_or(raw.trim()).to_string();
                    if !nm.is_empty() {
                        locals.insert(nm);
                    }
                }
            }
            return;
        }
        SyntaxKind::LoopStmt => {
            let saved = locals.clone();
            if own_first_tok(t, node) == Some("foreach") {
                let mut inner: Vec<&str> = Vec::new();
                let mut paren_depth = 0usize;
                let mut started = false;
                for ch in &t.node(node).children {
                    if let Child::Token(ti) = *ch {
                        let tk = &t.tokens[ti as usize];
                        if tk.kind.is_trivia() {
                            continue;
                        }
                        let txt = &*tk.text;
                        if !started {
                            if txt == "(" {
                                started = true;
                                paren_depth = 1;
                            }
                            continue;
                        }
                        match txt {
                            "(" => {
                                paren_depth += 1;
                                inner.push(txt);
                            }
                            ")" => {
                                paren_depth -= 1;
                                if paren_depth == 0 {
                                    break;
                                }
                                inner.push(txt);
                            }
                            _ => inner.push(txt),
                        }
                    }
                }
                if let Some(close) = inner.iter().rposition(|&x| x == "]") {
                    if let Some(open) = inner[..close].iter().rposition(|&x| x == "[") {
                        for &txt in &inner[open + 1..close] {
                            if txt != "," {
                                locals.insert(txt.strip_prefix('\\').unwrap_or(txt).to_string());
                            }
                        }
                    }
                }
            }
            for c in t.children(node) {
                prescan_proc_node(
                    trees,
                    design,
                    inst_id,
                    scope_prefix,
                    tree_idx,
                    c,
                    Some((node, false, in_sys_query)),
                    mode,
                    locals,
                    visited_subs,
                    candidates,
                    disqualified,
                    clocked_writers,
                );
            }
            *locals = saved;
            return;
        }
        SyntaxKind::BinaryExpr => {
            let kids: Vec<NodeId> = t.children(node).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
            let op = t
                .node(node)
                .children
                .iter()
                .find_map(|c| match *c {
                    Child::Token(i) if !t.tokens[i as usize].kind.is_trivia() => Some(&*t.tokens[i as usize].text),
                    _ => None,
                })
                .unwrap_or("");
            let is_assign = matches!(
                op,
                "=" | "<=" | "+=" | "-=" | "*=" | "/=" | "%=" | "&=" | "|=" | "^=" | "<<=" | ">>=" | "<<<=" | ">>>="
            );
            if is_assign && kids.len() == 2 {
                record_proc_lhs_write(
                    trees,
                    design,
                    inst_id,
                    scope_prefix,
                    locals,
                    t,
                    kids[0],
                    false,
                    mode,
                    candidates,
                    disqualified,
                    clocked_writers,
                );
            }
        }
        SyntaxKind::PrefixExpr | SyntaxKind::PostfixExpr => {
            let op = own_first_tok(t, node).unwrap_or("");
            if matches!(op, "++" | "--") {
                if let Some(arg) = t.children(node).find(|&c| t.kind(c) != SyntaxKind::Attribute) {
                    record_proc_lhs_write(
                        trees,
                        design,
                        inst_id,
                        scope_prefix,
                        locals,
                        t,
                        arg,
                        false,
                        mode,
                        candidates,
                        disqualified,
                        clocked_writers,
                    );
                }
            }
        }
        SyntaxKind::NameExpr | SyntaxKind::MemberExpr => {
            let is_select_base = parent.is_some_and(|(_, sb, _)| sb);
            let parent_is_member = parent.is_some_and(|(p, _, _)| t.kind(p) == SyntaxKind::MemberExpr);
            if !is_select_base && !parent_is_member && !in_sys_query {
                if let Some(sid) = resolve_cst_ref_sym(trees, design, inst_id, scope_prefix, locals, t, node) {
                    if candidates.contains(&sid) {
                        disqualified.insert(sid);
                    }
                }
            }
            if kind == SyntaxKind::MemberExpr {
                return;
            }
        }
        SyntaxKind::CallExpr => {
            let callee_opt =
                t.children(node).find(|&c| !matches!(t.kind(c), SyntaxKind::ArgList | SyntaxKind::Attribute));
            let callee_txt = callee_opt.map(|c| t.bare_text(c)).unwrap_or_default();
            let callee_trimmed = callee_txt.trim();
            let is_sys_query = matches!(
                callee_trimmed,
                "$bits"
                    | "$size"
                    | "$left"
                    | "$right"
                    | "$low"
                    | "$high"
                    | "$increment"
                    | "$dimensions"
                    | "$unpacked_dimensions"
                    | "$typename"
            );
            if !callee_trimmed.starts_with('$') {
                if let Some(callee_n) = callee_opt {
                    if let Some((sub_kind, sub_tree, sub_decl, sub_inst_opt, sub_prefix)) =
                        resolve_call_target_in_scope(trees, design, inst_id, scope_prefix, t, callee_n)
                    {
                        let sub_inst = sub_inst_opt.unwrap_or(inst_id);
                        let is_task = sub_kind == ElabItemKind::TaskDecl;
                        let formals = sv_semantic::expr::extract_subroutine_formals(&trees[sub_tree], sub_decl);
                        if let Some(al) = t.child(node, SyntaxKind::ArgList) {
                            let args: Vec<NodeId> = t
                                .children(al)
                                .filter(|&c| t.kind(c) != SyntaxKind::Attribute)
                                .filter_map(|c| {
                                    if t.kind(c) == SyntaxKind::Arg {
                                        t.children(c).find(|&k| t.kind(k) != SyntaxKind::Attribute)
                                    } else {
                                        Some(c)
                                    }
                                })
                                .collect();
                            for (idx, &arg_n) in args.iter().enumerate() {
                                if let Some(f) = formals.get(idx) {
                                    if f.dir != PortDir::Input {
                                        record_proc_lhs_write(
                                            trees,
                                            design,
                                            inst_id,
                                            scope_prefix,
                                            locals,
                                            t,
                                            arg_n,
                                            false,
                                            mode,
                                            candidates,
                                            disqualified,
                                            clocked_writers,
                                        );
                                    }
                                }
                            }
                        }
                        if visited_subs.insert((sub_tree, sub_decl)) {
                            let mut sub_locals: FxSet<String> = formals.into_iter().map(|f| f.name).collect();
                            let sub_mode = if is_task { mode } else { ProcScanMode::Comb };
                            for c in trees[sub_tree].children(sub_decl) {
                                if !matches!(
                                    trees[sub_tree].kind(c),
                                    SyntaxKind::PortList | SyntaxKind::Name | SyntaxKind::DataType
                                ) {
                                    prescan_proc_node(
                                        trees,
                                        design,
                                        sub_inst,
                                        &sub_prefix,
                                        sub_tree,
                                        c,
                                        None,
                                        sub_mode,
                                        &mut sub_locals,
                                        visited_subs,
                                        candidates,
                                        disqualified,
                                        clocked_writers,
                                    );
                                }
                            }
                            visited_subs.remove(&(sub_tree, sub_decl));
                        }
                    }
                }
            }
            for c in t.children(node) {
                if Some(c) == callee_opt {
                    continue;
                }
                prescan_proc_node(
                    trees,
                    design,
                    inst_id,
                    scope_prefix,
                    tree_idx,
                    c,
                    Some((node, false, in_sys_query || is_sys_query)),
                    mode,
                    locals,
                    visited_subs,
                    candidates,
                    disqualified,
                    clocked_writers,
                );
            }
            return;
        }
        _ => {}
    }

    let first_non_attr = if kind == SyntaxKind::SelectExpr {
        t.children(node).find(|&c| t.kind(c) != SyntaxKind::Attribute)
    } else {
        None
    };
    for c in t.children(node) {
        let is_sb = Some(c) == first_non_attr;
        prescan_proc_node(
            trees,
            design,
            inst_id,
            scope_prefix,
            tree_idx,
            c,
            Some((node, is_sb, in_sys_query)),
            mode,
            locals,
            visited_subs,
            candidates,
            disqualified,
            clocked_writers,
        );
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

trait SymbolNetInitExt {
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

fn is_net_symbol(design: &ElaboratedDesign, sid: SymbolId) -> bool {
    matches!(design.symbol(sid).kind, SymbolKind::Net { .. } | SymbolKind::Port { is_net: true, .. })
}

fn expr_root_symbol(arena: &ExprArena, mut eid: ExprId) -> Option<SymbolId> {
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

fn lift_always_tri_val(val: ObjVal) -> TriObjVal {
    match val {
        ObjVal::Packed(data) => TriObjVal::Packed { en: TriEnable::Always, data },
        ObjVal::Struct(fields) => {
            TriObjVal::Struct(fields.into_iter().map(|(n, v)| (n, lift_always_tri_val(v))).collect())
        }
        ObjVal::Elems { left, right, elems } => {
            TriObjVal::Elems { left, right, elems: elems.into_iter().map(lift_always_tri_val).collect() }
        }
        ObjVal::Memory(_) => unreachable!("memory cannot appear as packed/aggregate value RHS"),
    }
}

fn cval_has_z(cv: &CVal) -> bool {
    let cu = cv.cast(cv.w.max(1), false);
    !cu.u.and(&cu.v).is_zero()
}

fn expr_may_contain_z(arena: &ExprArena, root: ExprId) -> bool {
    let mut stack = vec![root];
    while let Some(id) = stack.pop() {
        let e = arena.get(id);
        if e.cval.as_ref().is_some_and(cval_has_z) {
            return true;
        }
        match &e.kind {
            ExprKind::Const(cv) if cval_has_z(cv) => return true,
            ExprKind::UnbasedUnsized(sv_semantic::BitState::Z) => return true,
            ExprKind::Cond { then_val, else_val, .. } => {
                stack.push(*then_val);
                stack.push(*else_val);
            }
            ExprKind::Concat(parts) => stack.extend(parts.iter().copied()),
            ExprKind::Replicate { expr: inner, .. }
            | ExprKind::Resize { arg: inner, .. }
            | ExprKind::CastSign { arg: inner, .. } => stack.push(*inner),
            ExprKind::CastFourState { arg: inner, four_state: true } => stack.push(*inner),
            ExprKind::Member { base, .. } | ExprKind::BitSelect { base, .. } | ExprKind::PartSelect { base, .. } => {
                stack.push(*base)
            }
            ExprKind::AssignPattern(entries) => stack.extend(entries.iter().map(|(_, ie)| *ie)),
            _ => {}
        }
    }
    false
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
