//! Semantic breaking of false combinational loops on 1-bit Boolean cones.
//!
//! Synthesis front ends (notably CIRCT's `always_comb` mutually-exclusive branch
//! expansion) can turn an acyclic priority tree into a syntactic Boolean cover
//! such as `(a & x) | (a & ~x)` or `~(a & x) & ~(a & ~x)` whose apparent
//! dependency on `x` cancels identically. When `x` is driven downstream of the
//! expression, Tarjan's SCC sees a syntactic cycle even though no signal
//! combinationally depends on itself.
//!
//! This pass runs only after bit-level slice forwarding still leaves a
//! combinational SCC. For each 1-bit Boolean node `v` in an SCC, it extracts a
//! bounded acyclic 1-bit Boolean cone `D(v, cuts)` and builds its canonical
//! ROBDD. Any SCC leaf `u` absent from the reduced BDD's support satisfies
//! `f_v(u = 0, y) == f_v(u = 1, y)` for all assignments `y` to the remaining
//! leaves. Substituting `u := 0` in a private constant-folded clone of `v`'s
//! cone preserves exact 2-state semantics while removing the phantom feedback
//! edge. Real combinational loops keep their feedback variable in the BDD
//! support and remain untouched so `report_combinational_loops` rejects them.

use sv_semantic::fx::{FxMap, FxSet};
use sv_semantic::{CVal, Loc};

use crate::builder::{BuildKind, NetBuilder};
use crate::ir::{NetOp, ValueId};

const MAX_CONE_NODES: usize = 512;
const MAX_BDD_VARS: usize = 128;
const MAX_BDD_NODES: usize = 32_768;
const MAX_CUT_ROUNDS: usize = 16;

const BDD_FALSE: u32 = 0;
const BDD_TRUE: u32 = 1;

struct Bdd {
    nodes: Vec<(u16, u32, u32)>,
    unique: FxMap<(u16, u32, u32), u32>,
    ite_cache: FxMap<(u32, u32, u32), u32>,
    not_cache: FxMap<u32, u32>,
}

impl Bdd {
    fn new() -> Self {
        Self {
            // Slots 0 (FALSE) and 1 (TRUE) are terminal sentinels.
            nodes: vec![(u16::MAX, 0, 0), (u16::MAX, 1, 1)],
            unique: FxMap::default(),
            ite_cache: FxMap::default(),
            not_cache: FxMap::default(),
        }
    }

    fn mk(&mut self, var: u16, lo: u32, hi: u32) -> Option<u32> {
        if lo == hi {
            return Some(lo);
        }
        let key = (var, lo, hi);
        if let Some(&id) = self.unique.get(&key) {
            return Some(id);
        }
        if self.nodes.len() >= MAX_BDD_NODES {
            return None;
        }
        let id = self.nodes.len() as u32;
        self.nodes.push(key);
        self.unique.insert(key, id);
        Some(id)
    }

    fn var(&mut self, v: u16) -> Option<u32> {
        self.mk(v, BDD_FALSE, BDD_TRUE)
    }

    fn not(&mut self, f: u32) -> Option<u32> {
        if f == BDD_FALSE {
            return Some(BDD_TRUE);
        }
        if f == BDD_TRUE {
            return Some(BDD_FALSE);
        }
        if let Some(&r) = self.not_cache.get(&f) {
            return Some(r);
        }
        let (v, lo, hi) = self.nodes[f as usize];
        let nlo = self.not(lo)?;
        let nhi = self.not(hi)?;
        let res = self.mk(v, nlo, nhi)?;
        self.not_cache.insert(f, res);
        Some(res)
    }

    fn cofactor(&self, f: u32, var: u16) -> (u32, u32) {
        if f <= BDD_TRUE {
            return (f, f);
        }
        let (v, lo, hi) = self.nodes[f as usize];
        if v == var {
            (lo, hi)
        } else {
            (f, f)
        }
    }

    fn ite(&mut self, f: u32, g: u32, h: u32) -> Option<u32> {
        if f == BDD_TRUE {
            return Some(g);
        }
        if f == BDD_FALSE {
            return Some(h);
        }
        if g == h {
            return Some(g);
        }
        if g == BDD_TRUE && h == BDD_FALSE {
            return Some(f);
        }
        if g == BDD_FALSE && h == BDD_TRUE {
            return self.not(f);
        }
        let key = (f, g, h);
        if let Some(&r) = self.ite_cache.get(&key) {
            return Some(r);
        }
        let mut top = self.nodes[f as usize].0;
        if g > BDD_TRUE {
            top = top.min(self.nodes[g as usize].0);
        }
        if h > BDD_TRUE {
            top = top.min(self.nodes[h as usize].0);
        }
        let (f0, f1) = self.cofactor(f, top);
        let (g0, g1) = self.cofactor(g, top);
        let (h0, h1) = self.cofactor(h, top);
        let lo = self.ite(f0, g0, h0)?;
        let hi = self.ite(f1, g1, h1)?;
        let res = self.mk(top, lo, hi)?;
        self.ite_cache.insert(key, res);
        Some(res)
    }

    fn and(&mut self, a: u32, b: u32) -> Option<u32> {
        self.ite(a, b, BDD_FALSE)
    }

    fn or(&mut self, a: u32, b: u32) -> Option<u32> {
        self.ite(a, BDD_TRUE, b)
    }

    fn xor(&mut self, a: u32, b: u32) -> Option<u32> {
        let nb = self.not(b)?;
        self.ite(a, nb, b)
    }

    fn xnor(&mut self, a: u32, b: u32) -> Option<u32> {
        let nb = self.not(b)?;
        self.ite(a, b, nb)
    }

    fn support(&self, root: u32) -> FxSet<u16> {
        let mut out = FxSet::default();
        if root <= BDD_TRUE {
            return out;
        }
        let mut seen = FxSet::default();
        let mut stack = vec![root];
        while let Some(id) = stack.pop() {
            if id <= BDD_TRUE || !seen.insert(id) {
                continue;
            }
            let (v, lo, hi) = self.nodes[id as usize];
            out.insert(v);
            stack.push(lo);
            stack.push(hi);
        }
        out
    }
}

#[derive(Clone, Copy)]
enum BoolNode {
    Const(bool),
    Ident(usize),
    Not(usize),
    And(usize, usize),
    Or(usize, usize),
    Xor(usize, usize),
    Xnor(usize, usize),
    Mux(usize, usize, usize),
    Leaf,
}

impl BoolNode {
    fn children(self) -> [Option<usize>; 3] {
        match self {
            BoolNode::Const(_) | BoolNode::Leaf => [None, None, None],
            BoolNode::Ident(a) | BoolNode::Not(a) => [Some(a), None, None],
            BoolNode::And(a, b) | BoolNode::Or(a, b) | BoolNode::Xor(a, b) | BoolNode::Xnor(a, b) => {
                [Some(a), Some(b), None]
            }
            BoolNode::Mux(c, t, e) => [Some(c), Some(t), Some(e)],
        }
    }
}

fn classify_bool(builder: &NetBuilder, idx: usize) -> BoolNode {
    let node = &builder.nodes[idx];
    if node.width != 1 {
        return BoolNode::Leaf;
    }
    // Under 4-state preservation (`allow_four_state_ops` or `BranchXMode::XMerge`),
    // 2-state Boolean identities (`a ^ a == 0`, `(a & x) | (a & ~x) == a`, `x ? a : a == a`)
    // discard X propagation; treat 4-state nodes and ops over 4-state operands as opaque leaves.
    if builder.preserve_four_state_mux {
        if node.four_state {
            return BoolNode::Leaf;
        }
        match &node.kind {
            BuildKind::Alias(t) if builder.nodes[t.0 as usize].four_state => return BoolNode::Leaf,
            BuildKind::Op { args, .. } if args.iter().any(|a| builder.nodes[a.0 as usize].four_state) => {
                return BoolNode::Leaf;
            }
            _ => {}
        }
    }
    match &node.kind {
        BuildKind::Const(cv) if cv.known() => BoolNode::Const(cv.is_true()),
        BuildKind::Alias(t) if builder.nodes[t.0 as usize].width == 1 => BoolNode::Ident(t.0 as usize),
        BuildKind::Op { op, args } => match (op, args.as_slice()) {
            (NetOp::Not | NetOp::LogNot, &[a]) if builder.nodes[a.0 as usize].width == 1 => BoolNode::Not(a.0 as usize),
            (NetOp::And | NetOp::LogAnd, &[a, b])
                if builder.nodes[a.0 as usize].width == 1 && builder.nodes[b.0 as usize].width == 1 =>
            {
                BoolNode::And(a.0 as usize, b.0 as usize)
            }
            (NetOp::Or | NetOp::LogOr, &[a, b])
                if builder.nodes[a.0 as usize].width == 1 && builder.nodes[b.0 as usize].width == 1 =>
            {
                BoolNode::Or(a.0 as usize, b.0 as usize)
            }
            (NetOp::Xor, &[a, b])
                if builder.nodes[a.0 as usize].width == 1 && builder.nodes[b.0 as usize].width == 1 =>
            {
                BoolNode::Xor(a.0 as usize, b.0 as usize)
            }
            (NetOp::Xnor, &[a, b])
                if builder.nodes[a.0 as usize].width == 1 && builder.nodes[b.0 as usize].width == 1 =>
            {
                BoolNode::Xnor(a.0 as usize, b.0 as usize)
            }
            (NetOp::Mux, &[c, t, e])
                if builder.nodes[c.0 as usize].width == 1
                    && builder.nodes[t.0 as usize].width == 1
                    && builder.nodes[e.0 as usize].width == 1 =>
            {
                BoolNode::Mux(c.0 as usize, t.0 as usize, e.0 as usize)
            }
            (
                NetOp::Slice { hi: 0, lo: 0 }
                | NetOp::ZeroExt { width: 1 }
                | NetOp::SignExt { width: 1 }
                | NetOp::CastFourState { .. }
                | NetOp::RedOr
                | NetOp::RedAnd
                | NetOp::RedXor,
                &[a],
            ) if builder.nodes[a.0 as usize].width == 1 => BoolNode::Ident(a.0 as usize),
            _ => BoolNode::Leaf,
        },
        _ => BoolNode::Leaf,
    }
}

struct CutFinder<'a> {
    builder: &'a NetBuilder,
    root: usize,
    cuts: FxSet<usize>,
    visiting: FxSet<usize>,
    visited: FxSet<usize>,
    cone_count: usize,
    new_cut: bool,
    overflow: bool,
}

impl CutFinder<'_> {
    fn dfs(&mut self, u: usize) {
        if self.overflow || self.cuts.contains(&u) {
            return;
        }
        if u == self.root || self.visiting.contains(&u) {
            if self.cuts.insert(u) {
                self.new_cut = true;
            }
            return;
        }
        if self.visited.contains(&u) {
            return;
        }
        let bn = classify_bool(self.builder, u);
        if matches!(bn, BoolNode::Leaf | BoolNode::Const(_)) {
            self.visited.insert(u);
            return;
        }
        self.cone_count += 1;
        if self.cone_count > MAX_CONE_NODES {
            self.overflow = true;
            return;
        }
        self.visiting.insert(u);
        for child in bn.children().into_iter().flatten() {
            self.dfs(child);
            if self.overflow {
                break;
            }
        }
        self.visiting.remove(&u);
        self.visited.insert(u);
    }
}

/// Finds a cut set `cuts` such that expanding 1-bit Boolean ops from `root`'s children
/// without expanding any node in `cuts` yields a finite acyclic DAG of size `<= MAX_CONE_NODES`.
fn find_acyclic_cuts(builder: &NetBuilder, root: usize) -> Option<FxSet<usize>> {
    let root_op = classify_bool(builder, root);
    if matches!(root_op, BoolNode::Leaf | BoolNode::Const(_)) {
        return None;
    }
    let mut finder = CutFinder {
        builder,
        root,
        cuts: FxSet::default(),
        visiting: FxSet::default(),
        visited: FxSet::default(),
        cone_count: 0,
        new_cut: false,
        overflow: false,
    };
    for _ in 0..MAX_CUT_ROUNDS {
        finder.visiting.clear();
        finder.visiting.insert(root);
        finder.visited.clear();
        finder.cone_count = 0;
        finder.new_cut = false;
        finder.overflow = false;
        for child in root_op.children().into_iter().flatten() {
            finder.dfs(child);
            if finder.overflow {
                return None;
            }
        }
        if !finder.new_cut {
            return Some(finder.cuts);
        }
    }
    None
}

struct BddEval<'a> {
    builder: &'a NetBuilder,
    cuts: &'a FxSet<usize>,
    bdd: Bdd,
    leaf_to_var: FxMap<usize, u16>,
    var_to_leaf: Vec<usize>,
    memo: FxMap<usize, u32>,
}

impl BddEval<'_> {
    fn eval(&mut self, u: usize, is_root: bool) -> Option<u32> {
        if !is_root {
            if let Some(&id) = self.memo.get(&u) {
                return Some(id);
            }
        }
        let bn = if !is_root && self.cuts.contains(&u) { BoolNode::Leaf } else { classify_bool(self.builder, u) };
        let res = match bn {
            BoolNode::Const(b) => {
                if b {
                    BDD_TRUE
                } else {
                    BDD_FALSE
                }
            }
            BoolNode::Leaf => {
                let v = if let Some(&v) = self.leaf_to_var.get(&u) {
                    v
                } else {
                    if self.var_to_leaf.len() >= MAX_BDD_VARS {
                        return None;
                    }
                    let v = self.var_to_leaf.len() as u16;
                    self.var_to_leaf.push(u);
                    self.leaf_to_var.insert(u, v);
                    v
                };
                self.bdd.var(v)?
            }
            BoolNode::Ident(a) => self.eval(a, false)?,
            BoolNode::Not(a) => {
                let ba = self.eval(a, false)?;
                self.bdd.not(ba)?
            }
            BoolNode::And(a, b) => {
                let ba = self.eval(a, false)?;
                let bb = self.eval(b, false)?;
                self.bdd.and(ba, bb)?
            }
            BoolNode::Or(a, b) => {
                let ba = self.eval(a, false)?;
                let bb = self.eval(b, false)?;
                self.bdd.or(ba, bb)?
            }
            BoolNode::Xor(a, b) => {
                let ba = self.eval(a, false)?;
                let bb = self.eval(b, false)?;
                self.bdd.xor(ba, bb)?
            }
            BoolNode::Xnor(a, b) => {
                let ba = self.eval(a, false)?;
                let bb = self.eval(b, false)?;
                self.bdd.xnor(ba, bb)?
            }
            BoolNode::Mux(c, t, e) => {
                let bc = self.eval(c, false)?;
                let bt = self.eval(t, false)?;
                let be = self.eval(e, false)?;
                self.bdd.ite(bc, bt, be)?
            }
        };
        if !is_root {
            self.memo.insert(u, res);
        }
        Some(res)
    }
}

fn known_bool(builder: &NetBuilder, v: ValueId) -> Option<bool> {
    builder.const_cval(v).filter(|c| c.known()).map(|c| c.is_true())
}

fn fold_bool_op(builder: &mut NetBuilder, op: NetOp, args: Vec<ValueId>, four: bool, loc: Loc) -> ValueId {
    if builder.preserve_four_state_mux && (four || args.iter().any(|a| builder.nodes[a.0 as usize].four_state)) {
        return builder.alloc_raw(1, false, four, BuildKind::Op { op, args }, None, loc);
    }
    let mk_const = |b: &mut NetBuilder, val: bool| b.alloc_const(CVal::new(1, false, i128::from(val)), false, loc);
    match (&op, args.as_slice()) {
        (NetOp::Not | NetOp::LogNot, &[a]) => {
            if let Some(ba) = known_bool(builder, a) {
                return mk_const(builder, !ba);
            }
        }
        (NetOp::And | NetOp::LogAnd, &[a, b]) => {
            if a == b {
                return a;
            }
            if let Some(ba) = known_bool(builder, a) {
                return if ba { b } else { mk_const(builder, false) };
            }
            if let Some(bb) = known_bool(builder, b) {
                return if bb { a } else { mk_const(builder, false) };
            }
        }
        (NetOp::Or | NetOp::LogOr, &[a, b]) => {
            if a == b {
                return a;
            }
            if let Some(ba) = known_bool(builder, a) {
                return if ba { mk_const(builder, true) } else { b };
            }
            if let Some(bb) = known_bool(builder, b) {
                return if bb { mk_const(builder, true) } else { a };
            }
        }
        (NetOp::Xor, &[a, b]) => {
            if a == b {
                return mk_const(builder, false);
            }
            if let Some(ba) = known_bool(builder, a) {
                return if ba {
                    builder.alloc_raw(1, false, four, BuildKind::Op { op: NetOp::Not, args: vec![b] }, None, loc)
                } else {
                    b
                };
            }
            if let Some(bb) = known_bool(builder, b) {
                return if bb {
                    builder.alloc_raw(1, false, four, BuildKind::Op { op: NetOp::Not, args: vec![a] }, None, loc)
                } else {
                    a
                };
            }
        }
        (NetOp::Xnor, &[a, b]) => {
            if a == b {
                return mk_const(builder, true);
            }
            if let Some(ba) = known_bool(builder, a) {
                return if ba {
                    b
                } else {
                    builder.alloc_raw(1, false, four, BuildKind::Op { op: NetOp::Not, args: vec![b] }, None, loc)
                };
            }
            if let Some(bb) = known_bool(builder, b) {
                return if bb {
                    a
                } else {
                    builder.alloc_raw(1, false, four, BuildKind::Op { op: NetOp::Not, args: vec![a] }, None, loc)
                };
            }
        }
        (NetOp::Mux, &[c, t, e]) => {
            if t == e {
                return t;
            }
            if let Some(bc) = known_bool(builder, c) {
                return if bc { t } else { e };
            }
        }
        _ => {}
    }
    builder.alloc_raw(1, false, four, BuildKind::Op { op, args }, None, loc)
}

fn clone_substituting_zero(
    builder: &mut NetBuilder,
    cuts: &FxSet<usize>,
    eliminated: &FxSet<usize>,
    const_zero: ValueId,
    u: usize,
    is_root: bool,
    memo: &mut FxMap<usize, ValueId>,
) -> ValueId {
    if !is_root {
        if let Some(&v) = memo.get(&u) {
            return v;
        }
        if eliminated.contains(&u) {
            memo.insert(u, const_zero);
            return const_zero;
        }
        if cuts.contains(&u) {
            let id = ValueId(u as u32);
            memo.insert(u, id);
            return id;
        }
    }
    let bn = classify_bool(builder, u);
    let (four, loc) = (builder.nodes[u].four_state, builder.nodes[u].loc);
    let result = match bn {
        BoolNode::Const(_) | BoolNode::Leaf => ValueId(u as u32),
        BoolNode::Ident(a) => {
            let ra = clone_substituting_zero(builder, cuts, eliminated, const_zero, a, false, memo);
            if !is_root && ra.0 as usize == a {
                ValueId(u as u32)
            } else {
                ra
            }
        }
        BoolNode::Not(a) => {
            let ra = clone_substituting_zero(builder, cuts, eliminated, const_zero, a, false, memo);
            if !is_root && ra.0 as usize == a {
                ValueId(u as u32)
            } else {
                fold_bool_op(builder, NetOp::Not, vec![ra], four, loc)
            }
        }
        BoolNode::And(a, b) => {
            let ra = clone_substituting_zero(builder, cuts, eliminated, const_zero, a, false, memo);
            let rb = clone_substituting_zero(builder, cuts, eliminated, const_zero, b, false, memo);
            if !is_root && ra.0 as usize == a && rb.0 as usize == b {
                ValueId(u as u32)
            } else {
                fold_bool_op(builder, NetOp::And, vec![ra, rb], four, loc)
            }
        }
        BoolNode::Or(a, b) => {
            let ra = clone_substituting_zero(builder, cuts, eliminated, const_zero, a, false, memo);
            let rb = clone_substituting_zero(builder, cuts, eliminated, const_zero, b, false, memo);
            if !is_root && ra.0 as usize == a && rb.0 as usize == b {
                ValueId(u as u32)
            } else {
                fold_bool_op(builder, NetOp::Or, vec![ra, rb], four, loc)
            }
        }
        BoolNode::Xor(a, b) => {
            let ra = clone_substituting_zero(builder, cuts, eliminated, const_zero, a, false, memo);
            let rb = clone_substituting_zero(builder, cuts, eliminated, const_zero, b, false, memo);
            if !is_root && ra.0 as usize == a && rb.0 as usize == b {
                ValueId(u as u32)
            } else {
                fold_bool_op(builder, NetOp::Xor, vec![ra, rb], four, loc)
            }
        }
        BoolNode::Xnor(a, b) => {
            let ra = clone_substituting_zero(builder, cuts, eliminated, const_zero, a, false, memo);
            let rb = clone_substituting_zero(builder, cuts, eliminated, const_zero, b, false, memo);
            if !is_root && ra.0 as usize == a && rb.0 as usize == b {
                ValueId(u as u32)
            } else {
                fold_bool_op(builder, NetOp::Xnor, vec![ra, rb], four, loc)
            }
        }
        BoolNode::Mux(c, t, e) => {
            let rc = clone_substituting_zero(builder, cuts, eliminated, const_zero, c, false, memo);
            let rt = clone_substituting_zero(builder, cuts, eliminated, const_zero, t, false, memo);
            let re = clone_substituting_zero(builder, cuts, eliminated, const_zero, e, false, memo);
            if !is_root && rc.0 as usize == c && rt.0 as usize == t && re.0 as usize == e {
                ValueId(u as u32)
            } else {
                fold_bool_op(builder, NetOp::Mux, vec![rc, rt, re], four, loc)
            }
        }
    };
    if !is_root {
        memo.insert(u, result);
    }
    result
}

impl NetBuilder {
    /// Attempts to eliminate proven-redundant 1-bit Boolean dependencies inside
    /// combinational SCCs. Returns `true` if at least one node was rewritten.
    pub(crate) fn break_false_boolean_loops(&mut self, cycles: &[Vec<usize>]) -> bool {
        let mut changed = false;
        for scc in cycles {
            let in_scc: FxSet<usize> = scc.iter().copied().collect();
            let mut candidates: Vec<usize> = scc
                .iter()
                .copied()
                .filter(|&i| {
                    self.nodes[i].width == 1
                        && matches!(self.nodes[i].kind, BuildKind::Op { .. })
                        && !(self.preserve_four_state_mux && self.nodes[i].four_state)
                })
                .collect();
            candidates.sort_unstable();

            for root in candidates {
                let Some(cuts) = find_acyclic_cuts(self, root) else { continue };
                let mut ev = BddEval {
                    builder: self,
                    cuts: &cuts,
                    bdd: Bdd::new(),
                    leaf_to_var: FxMap::default(),
                    var_to_leaf: Vec::new(),
                    memo: FxMap::default(),
                };
                let Some(root_bdd) = ev.eval(root, true) else {
                    continue;
                };
                let sup = ev.bdd.support(root_bdd);
                let eliminated: FxSet<usize> = ev
                    .leaf_to_var
                    .iter()
                    .filter(|&(&leaf, &var)| in_scc.contains(&leaf) && !sup.contains(&var))
                    .map(|(&leaf, _)| leaf)
                    .collect();
                if eliminated.is_empty() {
                    continue;
                }
                let (top_v, lo, hi) = ev.bdd.nodes[root_bdd as usize];
                let top_leaf = (root_bdd > BDD_TRUE).then(|| ev.var_to_leaf[top_v as usize]);
                drop(ev);

                let signed = self.nodes[root].signed;
                let loc = self.nodes[root].loc;
                if root_bdd == BDD_FALSE {
                    self.nodes[root].kind = BuildKind::Const(CVal::new(1, signed, 0));
                    changed = true;
                    continue;
                }
                if root_bdd == BDD_TRUE {
                    self.nodes[root].kind = BuildKind::Const(CVal::new(1, signed, 1));
                    changed = true;
                    continue;
                }
                if let Some(leaf) = top_leaf {
                    if lo == BDD_FALSE && hi == BDD_TRUE && leaf != root {
                        self.nodes[root].kind = BuildKind::Alias(ValueId(leaf as u32));
                        changed = true;
                        continue;
                    } else if lo == BDD_TRUE && hi == BDD_FALSE && leaf != root {
                        self.nodes[root].kind = BuildKind::Op { op: NetOp::Not, args: vec![ValueId(leaf as u32)] };
                        changed = true;
                        continue;
                    }
                }

                let const_zero = self.alloc_const(CVal::new(1, false, 0), false, loc);
                let mut clone_memo = FxMap::default();
                let replacement =
                    clone_substituting_zero(self, &cuts, &eliminated, const_zero, root, true, &mut clone_memo);
                if replacement.0 as usize != root {
                    self.nodes[root].kind = BuildKind::Alias(replacement);
                    changed = true;
                }
            }
        }
        changed
    }
}
