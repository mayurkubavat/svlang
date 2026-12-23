//! Direct `svmeta/v1` RTL semantic metadata extraction from [`Netlist`].
//!
//! Extracts canonical hierarchical signal roles, control-bit vs. word-datapath
//! partitions, RTL-native relational comparator predicates, indexed generate/array
//! symmetry slot groups, monotone phase registers, and uninitialized X-source
//! taint cones directly from a word-level [`Netlist`] before bit-blasting.
//!
//! All extracted metadata is strictly advisory until verified by downstream
//! formal engines and certificate checkers.

use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet, VecDeque};
use std::fmt::Write as _;

use sv_semantic::{BitState, CVal};

use crate::ir::{NetOp, Netlist, StateId, ValueId, ValueKind};

/// Canonical schema version identifier for `svmeta/v1` JSON sidecars.
pub const SVMETA_SCHEMA_V1: &str = "svmeta/v1";

/// High-level RTL role of a lowered sequential state or memory.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum SignalRole {
    /// Control flag, FSM state, or handshake register.
    Control,
    /// Queue/buffer pointer (`wr_ptr`, `rd_ptr`, `head`, `tail`).
    Pointer,
    /// Counter or timer register.
    Counter,
    /// Wide arithmetic/datapath register.
    Datapath,
    /// Memory array (`Netlist::memories`).
    Memory,
    /// Clock signal.
    Clock,
    /// Reset signal.
    Reset,
    /// Unclassified state element.
    Other,
}

impl SignalRole {
    /// Returns the canonical `svmeta/v1` snake_case role tag.
    pub const fn as_str(self) -> &'static str {
        match self {
            SignalRole::Control => "control",
            SignalRole::Pointer => "pointer",
            SignalRole::Counter => "counter",
            SignalRole::Datapath => "datapath",
            SignalRole::Memory => "memory",
            SignalRole::Clock => "clock",
            SignalRole::Reset => "reset",
            SignalRole::Other => "other",
        }
    }
}

/// Canonical mapping from a hierarchical SystemVerilog state path to netlist metadata.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SignalMeta {
    /// Canonical hierarchical SystemVerilog path (e.g. `top.u_fifo.wr_ptr`).
    pub path: String,
    /// Dense netlist state index (`StateId::0`) when this entry is a register/latch.
    pub state_id: Option<u32>,
    /// Bit width (`>= 1`).
    pub width: u32,
    /// Classified RTL role.
    pub role: SignalRole,
}

/// Structural symmetry family extracted from replicated indexed scopes.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum SymmetryKind {
    /// Cyclic shift symmetry (e.g. circular buffers).
    Cyclic,
    /// Full permutation symmetry across unordered slots.
    Symmetric,
    /// General replicated generate-for / array slot group.
    GenerateSlots,
}

impl SymmetryKind {
    /// Returns the canonical `svmeta/v1` snake_case symmetry kind tag.
    pub const fn as_str(self) -> &'static str {
        match self {
            SymmetryKind::Cyclic => "cyclic",
            SymmetryKind::Symmetric => "symmetric",
            SymmetryKind::GenerateSlots => "generate_slots",
        }
    }
}

/// Candidate structural automorphism group over replicated RTL slots.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SymmetryGroup {
    /// Symmetry family kind.
    pub kind: SymmetryKind,
    /// Hierarchical scope prefix of the replicated structure.
    pub scope: String,
    /// Number of replicated slots `N`.
    pub count: usize,
    /// Permutation generators over `0..count`.
    pub generators: Vec<Vec<usize>>,
    /// Per-slot netlist state IDs (`StateId::0`).
    pub slot_state_ids: Vec<Vec<u32>>,
}

/// Kind of RTL-native relational comparator bridging datapath and control.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum RelPredKind {
    /// Equality `a == b`.
    Eq,
    /// Inequality `a != b`.
    Neq,
    /// Unsigned less-than `a < b`.
    Ult,
    /// Unsigned less-than-or-equal `a <= b`.
    Ule,
}

impl RelPredKind {
    /// Returns the canonical `svmeta/v1` snake_case predicate tag.
    pub const fn as_str(self) -> &'static str {
        match self {
            RelPredKind::Eq => "eq",
            RelPredKind::Neq => "neq",
            RelPredKind::Ult => "ult",
            RelPredKind::Ule => "ule",
        }
    }
}

/// One comparator predicate node linking datapath registers to control logic.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RelationalPred {
    /// Comparator operator kind.
    pub kind: RelPredKind,
    /// Left operand netlist [`ValueId`].
    pub lhs_vid: u32,
    /// Right operand netlist [`ValueId`].
    pub rhs_vid: u32,
    /// Comparator output netlist [`ValueId`].
    pub aux_vid: u32,
}

/// Control-bit vs. word-datapath partition metadata.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct PartitionMeta {
    /// Dense [`StateId`] indices classified as control state.
    pub control_sids: Vec<u32>,
    /// Dense [`StateId`] indices classified as datapath/pointer/counter state.
    pub datapath_sids: Vec<u32>,
    /// RTL-native comparator wires touching datapath states.
    pub relational_preds: Vec<RelationalPred>,
}

/// Temporal phase behavior detected on a 1-bit RTL register.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum PhaseKind {
    /// Initializes to `0` and once `1` remains `1` forever (e.g. `init_done`).
    Monotone0To1,
    /// Initializes to `1` and once `0` remains `0` forever (e.g. `in_boot`).
    Monotone1To0,
}

/// Candidate phase register hint for symbolic phase splitting.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PhaseHint {
    /// Canonical hierarchical register path.
    pub path: String,
    /// Dense [`StateId`] index (`StateId::0`).
    pub state_id: u32,
    /// Detected monotone transition direction.
    pub kind: PhaseKind,
}

/// Static uninitialized X-source roots and forward-reachable state cone.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct TaintRoots {
    /// Uninitialized [`StateId`] indices (`State::init.is_none()`).
    pub x_sources: Vec<u32>,
    /// Forward-reachable [`StateId`] indices driven transitively from `x_sources`.
    pub reachable_latch_ids: Vec<u32>,
}

/// Top-level `svmeta/v1` RTL semantic metadata sidecar extracted from a [`Netlist`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SvMeta {
    /// Schema tag (`"svmeta/v1"`).
    pub schema: String,
    /// Top module name (`Netlist::top`).
    pub top: String,
    /// Signal directory across all sequential states and memories.
    pub signals: Vec<SignalMeta>,
    /// Indexed generate/array symmetry slot groups.
    pub symmetries: Vec<SymmetryGroup>,
    /// Control-bit vs. word-datapath partition and interface comparators.
    pub partitions: PartitionMeta,
    /// Detected monotone 1-bit phase registers.
    pub phases: Vec<PhaseHint>,
    /// Static X-source roots and forward-reachable state cone.
    pub taint_roots: TaintRoots,
}

impl SvMeta {
    /// Serializes this metadata sidecar to deterministic `svmeta/v1` JSON in netlist ID space
    /// (`"id_space": "netlist"`), using explicit zero-based netlist fields (`netlist_state_id`,
    /// `slot_state_ids`, `control_state_ids`, `datapath_state_ids`, `lhs_vid`/`rhs_vid`/`aux_vid`)
    /// so zero-based netlist IDs are never emitted as illegal 1-based Btor2 node IDs.
    pub fn to_json(&self) -> String {
        let mut out = String::from("{\n");
        let _ = writeln!(out, "  \"schema\": {},", json_str(&self.schema));
        let _ = writeln!(out, "  \"id_space\": \"netlist\",");
        let _ = writeln!(out, "  \"top\": {},", json_str(&self.top));

        // signals
        out.push_str("  \"signals\": [");
        for (i, s) in self.signals.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            out.push_str("\n    {");
            let _ = write!(out, "\"path\": {}, ", json_str(&s.path));
            if let Some(sid) = s.state_id {
                let _ = write!(out, "\"netlist_state_id\": {sid}, ");
            }
            let _ = write!(out, "\"width\": {}, \"role\": {}", s.width, json_str(s.role.as_str()));
            out.push('}');
        }
        if !self.signals.is_empty() {
            out.push_str("\n  ");
        }
        out.push_str("],\n");

        // symmetries
        out.push_str("  \"symmetries\": [");
        for (i, g) in self.symmetries.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            out.push_str("\n    {");
            let _ = write!(
                out,
                "\"kind\": {}, \"scope\": {}, \"count\": {}, \"generators\": ",
                json_str(g.kind.as_str()),
                json_str(&g.scope),
                g.count
            );
            write_nested_usize(&mut out, &g.generators);
            out.push_str(", \"slot_state_ids\": ");
            write_nested_u32(&mut out, &g.slot_state_ids);
            out.push('}');
        }
        if !self.symmetries.is_empty() {
            out.push_str("\n  ");
        }
        out.push_str("],\n");

        // partitions
        out.push_str("  \"partitions\": {\n");
        out.push_str("    \"control_state_ids\": ");
        write_u32_slice(&mut out, &self.partitions.control_sids);
        out.push_str(",\n    \"datapath_state_ids\": ");
        write_u32_slice(&mut out, &self.partitions.datapath_sids);
        out.push_str(",\n    \"relational_preds\": [");
        for (i, p) in self.partitions.relational_preds.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let _ = write!(
                out,
                "{{\"kind\": {}, \"lhs_vid\": {}, \"rhs_vid\": {}, \"aux_vid\": {}}}",
                json_str(p.kind.as_str()),
                p.lhs_vid,
                p.rhs_vid,
                p.aux_vid
            );
        }
        out.push_str("]\n  },\n");

        // phases
        out.push_str("  \"phases\": [");
        for (i, ph) in self.phases.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let kind_tag = match ph.kind {
                PhaseKind::Monotone0To1 => "monotone0_to1",
                PhaseKind::Monotone1To0 => "monotone1_to0",
            };
            let _ = write!(
                out,
                "\n    {{\"path\": {}, \"netlist_state_id\": {}, \"kind\": {{\"type\": {}}}}}",
                json_str(&ph.path),
                ph.state_id,
                json_str(kind_tag)
            );
        }
        if !self.phases.is_empty() {
            out.push_str("\n  ");
        }
        out.push_str("],\n");

        // taint_roots
        out.push_str("  \"taint_roots\": {\n");
        out.push_str("    \"x_source_state_ids\": ");
        write_u32_slice(&mut out, &self.taint_roots.x_sources);
        out.push_str(",\n    \"reachable_state_ids\": ");
        write_u32_slice(&mut out, &self.taint_roots.reachable_latch_ids);
        out.push_str("\n  }\n}\n");
        out
    }

    /// Serializes this metadata sidecar to deterministic `svmeta/v1` JSON in 1-based Btor2 ID
    /// space (`"id_space": "btor2"`), mapping every netlist `StateId` via `state_to_btor` and
    /// every netlist `ValueId` via `val_to_btor`.
    ///
    /// Returns an `Err` if any referenced netlist ID is out of bounds or maps to illegal Btor2
    /// node ID `0`.
    pub fn to_json_with_btor_map(&self, state_to_btor: &[u32], val_to_btor: &[u32]) -> Result<String, String> {
        let map_state = |sid: u32| -> Result<u32, String> {
            match state_to_btor.get(sid as usize).copied() {
                Some(b) if b >= 1 => Ok(b),
                Some(_) => Err(format!("state_to_btor[{sid}] is 0 (Btor2 node IDs must be >= 1)")),
                None => Err(format!("state_to_btor missing entry for netlist StateId({sid})")),
            }
        };
        let map_val = |vid: u32| -> Result<u32, String> {
            match val_to_btor.get(vid as usize).copied() {
                Some(b) if b >= 1 => Ok(b),
                Some(_) => Err(format!("val_to_btor[{vid}] is 0 (Btor2 node IDs must be >= 1)")),
                None => Err(format!("val_to_btor missing entry for netlist ValueId({vid})")),
            }
        };

        let mut out = String::from("{\n");
        let _ = writeln!(out, "  \"schema\": {},", json_str(&self.schema));
        let _ = writeln!(out, "  \"id_space\": \"btor2\",");
        let _ = writeln!(out, "  \"top\": {},", json_str(&self.top));

        // signals
        out.push_str("  \"signals\": [");
        for (i, s) in self.signals.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            out.push_str("\n    {");
            let _ = write!(out, "\"path\": {}, ", json_str(&s.path));
            if let Some(sid) = s.state_id {
                let bsid = map_state(sid)?;
                let _ = write!(out, "\"btor_sid\": {bsid}, ");
            }
            let _ = write!(out, "\"width\": {}, \"role\": {}", s.width, json_str(s.role.as_str()));
            out.push('}');
        }
        if !self.signals.is_empty() {
            out.push_str("\n  ");
        }
        out.push_str("],\n");

        // symmetries
        out.push_str("  \"symmetries\": [");
        for (i, g) in self.symmetries.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let mapped_slots: Vec<Vec<u32>> = g
                .slot_state_ids
                .iter()
                .map(|slot| slot.iter().map(|&sid| map_state(sid)).collect::<Result<Vec<_>, _>>())
                .collect::<Result<Vec<_>, _>>()?;
            out.push_str("\n    {");
            let _ = write!(
                out,
                "\"kind\": {}, \"scope\": {}, \"count\": {}, \"generators\": ",
                json_str(g.kind.as_str()),
                json_str(&g.scope),
                g.count
            );
            write_nested_usize(&mut out, &g.generators);
            out.push_str(", \"slot_btor_sids\": ");
            write_nested_u32(&mut out, &mapped_slots);
            out.push('}');
        }
        if !self.symmetries.is_empty() {
            out.push_str("\n  ");
        }
        out.push_str("],\n");

        // partitions
        let ctrl_btor: Vec<u32> =
            self.partitions.control_sids.iter().map(|&sid| map_state(sid)).collect::<Result<_, _>>()?;
        let dp_btor: Vec<u32> =
            self.partitions.datapath_sids.iter().map(|&sid| map_state(sid)).collect::<Result<_, _>>()?;
        out.push_str("  \"partitions\": {\n");
        out.push_str("    \"control_sids\": ");
        write_u32_slice(&mut out, &ctrl_btor);
        out.push_str(",\n    \"datapath_sids\": ");
        write_u32_slice(&mut out, &dp_btor);
        out.push_str(",\n    \"relational_preds\": [");
        for (i, p) in self.partitions.relational_preds.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let lhs = map_val(p.lhs_vid)?;
            let rhs = map_val(p.rhs_vid)?;
            let aux = map_val(p.aux_vid)?;
            let _ = write!(
                out,
                "{{\"kind\": {}, \"lhs_sid\": {lhs}, \"rhs_sid\": {rhs}, \"aux_sid\": {aux}}}",
                json_str(p.kind.as_str()),
            );
        }
        out.push_str("]\n  },\n");

        // phases
        out.push_str("  \"phases\": [");
        for (i, ph) in self.phases.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let bsid = map_state(ph.state_id)?;
            let kind_tag = match ph.kind {
                PhaseKind::Monotone0To1 => "monotone0_to1",
                PhaseKind::Monotone1To0 => "monotone1_to0",
            };
            let _ = write!(
                out,
                "\n    {{\"path\": {}, \"btor_sid\": {bsid}, \"kind\": {{\"type\": {}}}}}",
                json_str(&ph.path),
                json_str(kind_tag)
            );
        }
        if !self.phases.is_empty() {
            out.push_str("\n  ");
        }
        out.push_str("],\n");

        // taint_roots
        let x_btor: Vec<u32> =
            self.taint_roots.x_sources.iter().map(|&sid| map_state(sid)).collect::<Result<_, _>>()?;
        let reach_btor: Vec<u32> =
            self.taint_roots.reachable_latch_ids.iter().map(|&sid| map_state(sid)).collect::<Result<_, _>>()?;
        out.push_str("  \"taint_roots\": {\n");
        out.push_str("    \"x_sources\": ");
        write_u32_slice(&mut out, &x_btor);
        out.push_str(",\n    \"reachable_latch_ids\": ");
        write_u32_slice(&mut out, &reach_btor);
        out.push_str("\n  }\n}\n");
        Ok(out)
    }
}

/// Extracts a `svmeta/v1` RTL semantic metadata sidecar directly from a word-level [`Netlist`].
pub fn extract_svmeta(nl: &Netlist) -> SvMeta {
    // 1. Build forward fanout map over ValueIds and collect arithmetic-fed state outputs.
    let mut fanout: HashMap<u32, Vec<u32>> = HashMap::new();
    let mut state_out_vid_to_sid: HashMap<u32, u32> = HashMap::new();
    for st in &nl.states {
        state_out_vid_to_sid.insert(st.out.0, st.id.0);
    }

    let mut arith_state_ids: HashSet<u32> = HashSet::new();
    for v in &nl.values {
        match &v.kind {
            ValueKind::Op { op, args } => {
                let is_arith = matches!(
                    op,
                    NetOp::Add | NetOp::Sub | NetOp::Mul | NetOp::UDiv | NetOp::SDiv | NetOp::UMod | NetOp::SMod
                );
                for &a in args {
                    fanout.entry(a.0).or_default().push(v.id.0);
                    if is_arith {
                        if let Some(&sid) = state_out_vid_to_sid.get(&a.0) {
                            arith_state_ids.insert(sid);
                        }
                    }
                }
            }
            ValueKind::MemRead { addr, .. } => {
                fanout.entry(addr.0).or_default().push(v.id.0);
            }
            ValueKind::Sampled(si) => {
                if let Some(smp) = nl.sampled.get(*si) {
                    fanout.entry(smp.expr.0).or_default().push(v.id.0);
                    if let Some(g) = smp.gate {
                        fanout.entry(g.0).or_default().push(v.id.0);
                    }
                    if let Some(clk) = smp.clock {
                        fanout.entry(clk.signal.0).or_default().push(v.id.0);
                    }
                }
            }
            ValueKind::ClockEdge(clk) => {
                fanout.entry(clk.signal.0).or_default().push(v.id.0);
                if let Some(iff) = clk.iff {
                    fanout.entry(iff.0).or_default().push(v.id.0);
                }
            }
            ValueKind::Input(_) | ValueKind::Const(_) | ValueKind::StateOut(_) | ValueKind::Undriven(_) => {}
        }
    }

    // 2. Classify signals and build control/datapath partitions.
    let mut signals = Vec::with_capacity(nl.states.len() + nl.memories.len());
    let mut control_sids = Vec::new();
    let mut datapath_sids = Vec::new();
    let mut state_names: BTreeMap<u32, String> = BTreeMap::new();

    for st in &nl.states {
        let role = classify_role(&st.name, st.width, false, arith_state_ids.contains(&st.id.0));
        state_names.insert(st.id.0, st.name.clone());
        signals.push(SignalMeta { path: st.name.clone(), state_id: Some(st.id.0), width: st.width, role });
        if st.width >= 8
            || matches!(role, SignalRole::Datapath | SignalRole::Pointer | SignalRole::Counter | SignalRole::Memory)
        {
            datapath_sids.push(st.id.0);
        } else {
            control_sids.push(st.id.0);
        }
    }

    for mem in &nl.memories {
        signals.push(SignalMeta { path: mem.name.clone(), state_id: None, width: mem.width, role: SignalRole::Memory });
    }

    // 3. Extract RTL-native relational comparator predicates touching datapath state outputs.
    let dp_vids: HashSet<u32> =
        datapath_sids.iter().filter_map(|&sid| nl.states.get(sid as usize).map(|st| st.out.0)).collect();
    let mut relational_preds = Vec::new();
    for v in &nl.values {
        let ValueKind::Op { op, args } = &v.kind else {
            continue;
        };
        let kind = match op {
            NetOp::Eq => RelPredKind::Eq,
            NetOp::Neq => RelPredKind::Neq,
            NetOp::ULt => RelPredKind::Ult,
            NetOp::ULe => RelPredKind::Ule,
            _ => continue,
        };
        if args.len() == 2 && (dp_vids.contains(&args[0].0) || dp_vids.contains(&args[1].0)) {
            relational_preds.push(RelationalPred { kind, lhs_vid: args[0].0, rhs_vid: args[1].0, aux_vid: v.id.0 });
        }
    }

    // 4. Indexed generate/array symmetry slot groups.
    let symmetries = extract_indexed_symmetries(nl, &state_names);

    // 5. Monotone 1-bit sticky phase registers.
    let phases = extract_monotone_phases(nl);

    // 6. Static X-source taint roots and forward-reachable state cone.
    let x_sources: Vec<u32> = nl.x_sources.uninit_states.iter().map(|u| u.state.0).collect();
    let reachable_latch_ids = forward_reachable_states(nl, &x_sources, &fanout);

    SvMeta {
        schema: SVMETA_SCHEMA_V1.to_string(),
        top: nl.top.clone(),
        signals,
        symmetries,
        partitions: PartitionMeta { control_sids, datapath_sids, relational_preds },
        phases,
        taint_roots: TaintRoots { x_sources, reachable_latch_ids },
    }
}

fn classify_role(name: &str, width: u32, is_mem: bool, feeds_arith: bool) -> SignalRole {
    if is_mem {
        return SignalRole::Memory;
    }
    let leaf_raw = name.rsplit('.').next().unwrap_or(name);
    let leaf = leaf_raw.split('[').next().unwrap_or(leaf_raw);
    let lower = leaf.to_ascii_lowercase();
    if width == 1 && (lower == "clk" || lower.ends_with("_clk") || lower.ends_with("clk")) {
        return SignalRole::Clock;
    }
    if width == 1 && (lower.contains("rst") || lower.contains("reset")) {
        return SignalRole::Reset;
    }
    if lower.contains("ptr") || lower.contains("head") || lower.contains("tail") {
        return SignalRole::Pointer;
    }
    if lower.contains("cnt") || lower.contains("count") || lower.contains("timer") {
        return SignalRole::Counter;
    }
    if width >= 8 && feeds_arith {
        return SignalRole::Datapath;
    }
    if width <= 4 {
        return SignalRole::Control;
    }
    if feeds_arith {
        SignalRole::Datapath
    } else {
        SignalRole::Other
    }
}

fn split_bracket_index(name: &str) -> Option<(String, usize, String)> {
    let open = name.find('[')?;
    let rest = &name[open + 1..];
    let close = rest.find(']')?;
    let idx_str = &rest[..close];
    if idx_str.is_empty() || !idx_str.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    let idx: usize = idx_str.parse().ok()?;
    Some((name[..open].to_string(), idx, rest[close + 1..].to_string()))
}

fn extract_indexed_symmetries(nl: &Netlist, state_names: &BTreeMap<u32, String>) -> Vec<SymmetryGroup> {
    let mut grouped: BTreeMap<String, BTreeMap<usize, BTreeMap<String, u32>>> = BTreeMap::new();
    for (&sid, name) in state_names {
        if let Some((prefix, idx, suffix)) = split_bracket_index(name) {
            grouped.entry(prefix).or_default().entry(idx).or_default().insert(suffix, sid);
        }
    }

    fn slot_sig<'a>(nl: &'a Netlist, slot: &'a BTreeMap<String, u32>) -> Option<Vec<(&'a str, u32, Option<&'a CVal>)>> {
        slot.iter()
            .map(|(suffix, &sid)| {
                let st = nl.states.get(sid as usize)?;
                Some((suffix.as_str(), st.width, st.init.as_ref()))
            })
            .collect()
    }

    let mut out = Vec::new();
    for (scope, slots) in grouped {
        let count = slots.len();
        if count < 2 || !(0..count).all(|i| slots.contains_key(&i)) {
            continue;
        }
        let Some(template_sig) = slot_sig(nl, &slots[&0]) else {
            continue;
        };
        if !(1..count).all(|i| slot_sig(nl, &slots[&i]).as_deref() == Some(template_sig.as_slice())) {
            continue;
        }
        let slot_state_ids: Vec<Vec<u32>> = (0..count).map(|i| slots[&i].values().copied().collect()).collect();
        let mut rot: Vec<usize> = (1..count).collect();
        rot.push(0);
        let mut generators = vec![rot];
        if count > 2 {
            let mut swap: Vec<usize> = (0..count).collect();
            swap.swap(0, 1);
            generators.push(swap);
        }
        out.push(SymmetryGroup { kind: SymmetryKind::GenerateSlots, scope, count, generators, slot_state_ids });
    }
    out
}

fn cval_bit0(cv: &sv_semantic::CVal) -> Option<u64> {
    if cv.w == 0 {
        return None;
    }
    match cv.bit_state(0) {
        BitState::Zero => Some(0),
        BitState::One => Some(1),
        BitState::X | BitState::Z => None,
    }
}

fn is_const_bit(nl: &Netlist, vid: ValueId, expected: u64) -> bool {
    let Some(v) = nl.values.get(vid.0 as usize) else {
        return false;
    };
    let ValueKind::Const(cv) = &v.kind else {
        return false;
    };
    cval_bit0(cv) == Some(expected)
}

fn extract_monotone_phases(nl: &Netlist) -> Vec<PhaseHint> {
    let mut out = Vec::new();
    for st in &nl.states {
        if st.width != 1 {
            continue;
        }
        let Some(init_bit) = st.init.as_ref().and_then(cval_bit0) else {
            continue;
        };
        let Some(next_node) = nl.values.get(st.next.0 as usize) else {
            continue;
        };
        let ValueKind::Op { op, args } = &next_node.kind else {
            continue;
        };
        if init_bit == 0 {
            // An asynchronous reset that can drive the state back to 0 breaks 0 -> 1 monotonicity.
            if let Some(ar) = st.async_reset {
                if !is_const_bit(nl, ar.value, 1) {
                    continue;
                }
            }
            let sticky_or = matches!(op, NetOp::Or | NetOp::LogOr) && args.contains(&st.out);
            let sticky_mux = *op == NetOp::Mux && args.len() == 3 && args[0] == st.out && is_const_bit(nl, args[1], 1);
            if sticky_or || sticky_mux {
                out.push(PhaseHint { path: st.name.clone(), state_id: st.id.0, kind: PhaseKind::Monotone0To1 });
            }
        } else if init_bit == 1 {
            // An asynchronous reset that can drive the state back to 1 breaks 1 -> 0 monotonicity.
            if let Some(ar) = st.async_reset {
                if !is_const_bit(nl, ar.value, 0) {
                    continue;
                }
            }
            let sticky_and = matches!(op, NetOp::And | NetOp::LogAnd) && args.contains(&st.out);
            let sticky_mux = *op == NetOp::Mux && args.len() == 3 && args[0] == st.out && is_const_bit(nl, args[2], 0);
            if sticky_and || sticky_mux {
                out.push(PhaseHint { path: st.name.clone(), state_id: st.id.0, kind: PhaseKind::Monotone1To0 });
            }
        }
    }
    out
}

fn forward_reachable_states(nl: &Netlist, x_sources: &[u32], fanout: &HashMap<u32, Vec<u32>>) -> Vec<u32> {
    let mut vid_to_states: HashMap<u32, Vec<StateId>> = HashMap::new();
    for st in &nl.states {
        vid_to_states.entry(st.next.0).or_default().push(st.id);
        if let Some(clk) = st.clock {
            vid_to_states.entry(clk.signal.0).or_default().push(st.id);
        }
        if let Some(ar) = st.async_reset {
            vid_to_states.entry(ar.signal.0).or_default().push(st.id);
            vid_to_states.entry(ar.value.0).or_default().push(st.id);
        }
        if let Some(le) = st.latch_enable {
            vid_to_states.entry(le.0).or_default().push(st.id);
        }
    }
    // Propagate reachability across memory write ports into all `MemRead` outputs of that memory.
    let mut mem_reads: HashMap<u32, Vec<u32>> = HashMap::new();
    for vn in &nl.values {
        if let ValueKind::MemRead { mem, .. } = vn.kind {
            mem_reads.entry(mem.0).or_default().push(vn.id.0);
        }
    }
    let mut mem_write_to_reads: HashMap<u32, Vec<u32>> = HashMap::new();
    for mem in &nl.memories {
        let Some(reads) = mem_reads.get(&mem.id.0) else { continue };
        for wp in &mem.writes {
            for src in [wp.addr.0, wp.data.0, wp.enable.0] {
                mem_write_to_reads.entry(src).or_default().extend(reads.iter().copied());
            }
            if let Some(clk) = wp.clock {
                mem_write_to_reads.entry(clk.signal.0).or_default().extend(reads.iter().copied());
            }
        }
    }

    let mut visited_vids: HashSet<u32> = HashSet::new();
    let mut queue: VecDeque<u32> = VecDeque::new();
    let mut reached_states: BTreeSet<u32> = BTreeSet::new();

    // Seed from uninitialized states.
    for &sid in x_sources {
        if let Some(st) = nl.states.get(sid as usize) {
            reached_states.insert(sid);
            if visited_vids.insert(st.out.0) {
                queue.push_back(st.out.0);
            }
        }
    }
    // Seed from X/Z constants and plain undriven inputs recorded in `XSourceManifest`.
    for xc in &nl.x_sources.x_const_inputs {
        if visited_vids.insert(xc.value.0) {
            queue.push_back(xc.value.0);
        }
    }
    for und in &nl.x_sources.undriven_inputs {
        if visited_vids.insert(und.value.0) {
            queue.push_back(und.value.0);
        }
    }
    // Seed from reads of uninitialized 4-state memories (missing or unknown initial words).
    for mem in &nl.memories {
        if !mem.four_state {
            continue;
        }
        let mut known_words: HashSet<u32> = HashSet::new();
        let mut all_known = true;
        for &(idx, ref cv) in &mem.init {
            if !cv.known() {
                all_known = false;
                break;
            }
            if idx < mem.depth {
                known_words.insert(idx);
            }
        }
        let fully_known_init = all_known && known_words.len() >= mem.depth as usize;
        if !fully_known_init {
            if let Some(reads) = mem_reads.get(&mem.id.0) {
                for &rv in reads {
                    if visited_vids.insert(rv) {
                        queue.push_back(rv);
                    }
                }
            }
        }
    }

    while let Some(u) = queue.pop_front() {
        if let Some(outs) = fanout.get(&u) {
            for &v in outs {
                if visited_vids.insert(v) {
                    queue.push_back(v);
                }
            }
        }
        if let Some(rids) = mem_write_to_reads.get(&u) {
            for &rv in rids {
                if visited_vids.insert(rv) {
                    queue.push_back(rv);
                }
            }
        }
        if let Some(sids) = vid_to_states.get(&u) {
            for &sid in sids {
                if let Some(st) = nl.states.get(sid.0 as usize) {
                    reached_states.insert(sid.0);
                    if visited_vids.insert(st.out.0) {
                        queue.push_back(st.out.0);
                    }
                }
            }
        }
    }

    reached_states.into_iter().collect()
}

fn json_str(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 2);
    out.push('"');
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => {
                let _ = write!(out, "\\u{:04x}", c as u32);
            }
            c => out.push(c),
        }
    }
    out.push('"');
    out
}

fn write_u32_slice(out: &mut String, xs: &[u32]) {
    out.push('[');
    for (i, x) in xs.iter().enumerate() {
        if i > 0 {
            out.push_str(", ");
        }
        let _ = write!(out, "{x}");
    }
    out.push(']');
}

fn write_nested_usize(out: &mut String, rows: &[Vec<usize>]) {
    out.push('[');
    for (i, row) in rows.iter().enumerate() {
        if i > 0 {
            out.push_str(", ");
        }
        out.push('[');
        for (j, x) in row.iter().enumerate() {
            if j > 0 {
                out.push_str(", ");
            }
            let _ = write!(out, "{x}");
        }
        out.push(']');
    }
    out.push(']');
}

fn write_nested_u32(out: &mut String, rows: &[Vec<u32>]) {
    out.push('[');
    for (i, row) in rows.iter().enumerate() {
        if i > 0 {
            out.push_str(", ");
        }
        write_u32_slice(out, row);
    }
    out.push(']');
}
