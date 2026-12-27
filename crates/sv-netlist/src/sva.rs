//! Concurrent properties compiled to checks: [`Netlist::compile_properties`].
//!
//! A property in [`Netlist::properties`] is a tree over boolean leaves. This pass turns the
//! ones it can express exactly into a [`Check`] (with `immediate == false`) over sampled
//! history, so that a back end which already handles immediate checks and `$past` checks
//! concurrent assertions too. What it cannot express is left alone and reported as
//! [`PropertyOutcome::Unsupported`], naming the operator: nothing is approximated.
//!
//! The compiled subset covers both bounded sequences (lowered over `$past` history) and
//! regular unbounded / non-consecutive sequence automata (`sva_nfa`):
//!
//! ```text
//! property := seq | weak(seq) | strong(seq) | not property
//!           | seq |-> property | seq |=> property
//!           | seq #-# property | seq #=# property
//!           | accept_on(b) property | reject_on(b) property
//!           | sync_accept_on(b) property | sync_reject_on(b) property
//!           | [seq |-> | seq |=>] b until c | [seq |-> | seq |=>] b until_with c
//!           | [seq |-> | seq |=>] b s_until c | [seq |-> | seq |=>] b s_until_with c
//!           | [seq |-> | seq |=>] s_eventually [range] seq
//! seq     also: nexttime [N] seq, eventually [M:N] seq, always [M:N] seq (and their s_ forms),
//!           which are ##N seq, ##[M:N] seq and the conjunction of ##M seq ... ##N seq
//! seq      := b
//!           | seq ##N seq | seq ##[M:N] seq | seq ##[M:$] seq
//!           | ##N seq | ##[M:N] seq | ##[M:$] seq
//!           | seq [*N] | seq [*M:N] | seq [*M:$]
//!           | b [->N] | b [->M:N] | b [->M:$]
//!           | b [=N] | b [=M:N] | b [=M:$]
//!           | seq or seq | seq and seq | seq intersect seq | seq within seq
//!           | b throughout seq | first_match(seq)
//! ```
//!
//! `M` and `N` are constants (`M` may be `0`, except `[->0]` which is illegal per IEEE 1800
//! §16.9.2). Not in the subset, and reported by name: `and` / `intersect` / `within` over
//! unbounded operands, `[->]` / `[=]` over multi-cycle sequences, a sequence with its own
//! clock, and property `and`, `or`, `implies`, `iff`, `if`, or positive `always` / weak
//! `eventually` with no upper bound.
//!
//! A bounded sequence has finitely many possible matches, each of a known length. The pass
//! enumerates them as IEEE 1800-2023 annex F defines a match: for the attempt that starts at
//! clock tick `t`, it builds for each sequence and each tick a match can end at the
//! condition that such a match exists, over the booleans at their ticks. `or` joins the
//! matches of its operands; `intersect` keeps those that end together; `and` those where
//! both operands match, ending with the later one; `within` a match of the right operand
//! with a match of the left one inside it; `throughout` those with the boolean true at each
//! of their ticks; `first_match` those with no match ending earlier. A repetition from 0
//! has the empty match, which joins as 16.9.2.1 says: `empty ##0 s` and `s ##0 empty` do
//! not match, `empty ##n s` is `##(n-1) s`, and `s ##n empty` is `s ##(n-1) 1`.
//!
//! The attempt is decided at tick `t + span`, where `span` is the distance to the last tick
//! any of its matches reads: the check is placed there and reads each boolean through
//! `$past` with the distance back to its own tick. A boolean that is unknown is not true.
//!
//! - **assert**: for every match of the antecedent, the consequent has at least one match
//!   that starts at the tick the antecedent's match ends (`|->`) or one tick later (`|=>`).
//!   With no antecedent: the sequence has at least one match from tick `t`. A failure is
//!   reported at tick `t + span`, also when an earlier tick already settled it.
//! - **assume** / **restrict**: the same condition, as a [`CheckKind::Assume`].
//! - **cover**: [`CheckKind::Cover`] of some match of the antecedent whose consequent has a
//!   match (a vacuous match of an implication is not a cover).
//! - **Precondition and witness covers** ([`PropertyOptions::precondition_covers`],
//!   [`PropertyOptions::witness_covers`]): beside a named assertion with an antecedent, a
//!   cover of an attempt that is checked (`<name>:precondition`), and of one whose
//!   consequent holds too (`<name>:witness`), with the assertion's clock, first ticks,
//!   disable window and span. Not made for `until`, `s_eventually` or a property with no
//!   antecedent.
//! - **The empty match at the top**: an empty match of the antecedent starts no consequent
//!   with `|->`, and one at tick `t` with `|=>` (`s |=> p` is `s ##1 1 |-> p`). A sequence
//!   used as a property or a consequent that admits an empty match or has no match at all,
//!   and an antecedent with no match that starts a consequent, are illegal by 16.12.22 and
//!   are reported as unsupported.
//! - **`b until c`** (assert, assume): from the tick it starts (the tick an antecedent match
//!   ends, the next one with `|=>`, or every tick without an antecedent), `b` has to hold at
//!   each tick before the first one where `c` holds; with `until_with`, at that tick too.
//!   If `c` never comes, `b` has to hold for ever. A one-bit monitor state
//!   (`<top>._sva_until`) remembers that an `until` is under way; `disable iff` clears it.
//!   The strong forms (`s_until`, `s_until_with`) also require `c` to come: the same check,
//!   and a [`Liveness`] as for `s_eventually` beside it ([`Netlist::property_checks`] and
//!   [`Netlist::property_liveness`] both name the property).
//! - **`s_eventually c`** (assert, assume): from the tick it starts, `c` has to hold at that
//!   tick or a later one. No finite trace violates this, so it is not a [`Check`] but a
//!   [`Liveness`] in [`Netlist::liveness`]: the same monitor bit, and a signal that is true
//!   infinitely often on exactly the traces where an attempt waits for ever (for an
//!   assumption: that has to be true infinitely often on every trace considered).
//! - **`disable iff (d)`**: the attempt is dropped when `d` was true at any tick from `t` to
//!   `t + span`.
//! - **In procedural code**: a property under a condition (`if (en) assert property (...)`
//!   in a clocked block) starts an attempt only at a tick where the condition holds, as if
//!   the condition led its antecedent ([`Netlist::property_enables`]).
//! - **The first ticks**: an attempt is checked only once everything it reads is a sampled
//!   value, that is from tick `max(skip_cycles + span, history)`, where `history` also counts
//!   `$past`, `$rose`, `$fell`, `$stable` and `$changed` inside the booleans. One saturating
//!   tick counter per clock, initially 0, provides this.
//! - **Size**: a property that reads further than [`MAX_PROPERTY_SPAN`] ticks, or needs more
//!   than [`MAX_PROPERTY_TERMS`] conditions, is reported as unsupported.

use std::borrow::Cow;
use std::collections::{BTreeMap, BTreeSet, HashMap};

use sv_semantic::{
    BoundProperty, CVal, CycleBound, CycleRange, ElaboratedDesign, ExprArena, ExprId, Loc, PropExpr, PropKind,
    RepeatKind, SampledKind, SeqExpr, SvaEdge,
};

use crate::ir::{
    AsyncReset, Check, CheckKind, ClockSpec, Edge, FreeKind, IsUnknownMode, Liveness, NetOp, Netlist, SampledNode,
    State, StateId, UndrivenSlice, ValueId, ValueKind, ValueNode,
};

/// Longest property, in clock ticks from its first boolean to its last, that is compiled.
/// Each tick costs history registers, so a longer one is reported as unsupported.
pub const MAX_PROPERTY_SPAN: u32 = 1024;

/// Most conditions (booleans at a tick and the `and`, `or` and `not` over them) one property
/// may take. Ranges multiply the matches to tell apart, so a property that needs more is
/// reported as unsupported.
pub const MAX_PROPERTY_TERMS: u32 = 1 << 16;

/// How [`Netlist::compile_properties`] compiles.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
#[non_exhaustive]
pub struct PropertyOptions {
    /// Attempts that start in the first `skip_cycles` clock ticks are not checked. A tool that
    /// holds the design in reset for the first ticks of every trace sets this to that length.
    pub skip_cycles: u32,
    /// `skip_cycles` for the properties on one clock and edge, where a design has several
    /// clocks and the first ticks of each cover a different stretch of time. A property on
    /// a clock and edge with no entry here uses [`Self::skip_cycles`].
    pub skip_by_clock: Vec<ClockSkip>,
    /// Beside each named assertion with an antecedent (or a procedural enable), also make a
    /// cover named `<name>:precondition` of an attempt that is checked: the antecedent
    /// matches, the attempt is past the first ticks and `disable iff` was off over it. It
    /// shares the assertion's clock, first ticks, disable window and span, so a tool can
    /// tell a vacuous proof (this cover unreachable) from one that checked something.
    pub precondition_covers: bool,
    /// Likewise `<name>:witness`: an attempt that is checked and where the consequent holds
    /// (the assertion compiled as a cover).
    pub witness_covers: bool,
    /// When `true`, lowers `$isunknown(x)` as constant `0` and treats `x`/`z` control bits in
    /// `$countbits` as matching `0` bits when lowering external properties (mirroring
    /// [`crate::LowerConfig::isunknown_is_false`]).
    pub isunknown_is_false: bool,
    /// Tri-state `$isunknown` policy when lowering external properties
    /// ([`IsUnknownMode::Reject`], [`IsUnknownMode::SvaTwoStateKnown`], or
    /// [`IsUnknownMode::AlwaysFalse`]). Defaults to [`IsUnknownMode::Reject`]; when left at
    /// `Reject` and legacy [`Self::isunknown_is_false`] is `true`, [`Self::effective_isunknown_mode`]
    /// returns [`IsUnknownMode::AlwaysFalse`].
    pub isunknown_mode: IsUnknownMode,
}

impl PropertyOptions {
    /// Effective `$isunknown` lowering policy for external properties, combining
    /// [`Self::isunknown_mode`] with legacy [`Self::isunknown_is_false`].
    #[must_use]
    pub const fn effective_isunknown_mode(&self) -> IsUnknownMode {
        match self.isunknown_mode {
            IsUnknownMode::Reject if self.isunknown_is_false => IsUnknownMode::AlwaysFalse,
            other => other,
        }
    }
}

/// [`PropertyOptions::skip_cycles`] for the properties on one clock and edge.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ClockSkip {
    /// The clock, a top-level input, by its name in [`Netlist::inputs`].
    pub input: String,
    /// The edge: `true` for properties on the rising edge, `false` for the falling edge.
    pub posedge: bool,
    /// Attempts that start in this many first ticks of that clock edge are not checked.
    pub ticks: u32,
}

/// A property that is not part of the design, for [`Netlist::compile_external_properties`].
#[derive(Clone, Debug)]
pub struct ExternalProperty<'a> {
    /// The arena the property's expressions live in.
    pub arena: &'a ExprArena,
    /// The bound property.
    pub property: &'a BoundProperty,
    /// The label of its check (the name of its `bad` line in a Btor2 model).
    pub name: String,
}

/// What [`Netlist::compile_properties`] did with one property of [`Netlist::properties`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum PropertyOutcome {
    /// Compiled: `Netlist::checks[check]` decides the safety part, and when `liveness` is
    /// `Some(idx)` (e.g. `s_until`, `s_eventually [m:n]`, `strong(seq)`), `Netlist::liveness[idx]`
    /// decides the accompanying liveness obligation.
    Compiled {
        /// Index into [`Netlist::checks`].
        check: usize,
        /// Optional accompanying index into [`Netlist::liveness`].
        liveness: Option<usize>,
    },
    /// Compiled to a liveness obligation: `Netlist::liveness[index]`.
    Liveness {
        /// Index into [`Netlist::liveness`].
        index: usize,
    },
    /// Not in the compiled subset; the text names what is not.
    Unsupported(String),
}

/// A condition over the booleans of one attempt: a constant or a node of [`Terms`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub(crate) enum Cond {
    False,
    True,
    Node(u32),
}

/// One node of [`Terms`]. Operands have smaller indices than the node.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub(crate) enum Term {
    /// The value at clock tick `at`, counted from the start of the attempt.
    Leaf {
        at: u32,
        value: ValueId,
    },
    Not(u32),
    And(Cond, Cond),
    Or(Cond, Cond),
}

/// The conditions of one property, each built once.
#[derive(Default)]
pub(crate) struct Terms {
    pub(crate) nodes: Vec<Term>,
    index: HashMap<Term, u32>,
    /// Steps taken so far, to stop a property that is too large to enumerate.
    work: u32,
    /// Whether a negation was built: the booleans then have to be two-state.
    pub(crate) negated: bool,
}

impl Terms {
    /// Counts one step of the enumeration.
    fn step(&mut self) -> Result<(), String> {
        self.work += 1;
        if self.work > MAX_PROPERTY_TERMS.saturating_mul(64) {
            return Err(too_large());
        }
        Ok(())
    }

    fn node(&mut self, t: Term) -> Result<Cond, String> {
        self.step()?;
        if let Some(&i) = self.index.get(&t) {
            return Ok(Cond::Node(i));
        }
        if self.nodes.len() >= MAX_PROPERTY_TERMS as usize {
            return Err(too_large());
        }
        let i = self.nodes.len() as u32;
        self.nodes.push(t);
        self.index.insert(t, i);
        Ok(Cond::Node(i))
    }

    pub(crate) fn leaf(&mut self, at: u32, value: ValueId) -> Result<Cond, String> {
        self.node(Term::Leaf { at, value })
    }

    pub(crate) fn and(&mut self, a: Cond, b: Cond) -> Result<Cond, String> {
        match (a, b) {
            (Cond::False, _) | (_, Cond::False) => Ok(Cond::False),
            (Cond::True, x) | (x, Cond::True) => Ok(x),
            _ if a == b => Ok(a),
            _ => self.node(Term::And(a, b)),
        }
    }

    fn or(&mut self, a: Cond, b: Cond) -> Result<Cond, String> {
        match (a, b) {
            (Cond::True, _) | (_, Cond::True) => Ok(Cond::True),
            (Cond::False, x) | (x, Cond::False) => Ok(x),
            _ if a == b => Ok(a),
            _ => self.node(Term::Or(a, b)),
        }
    }

    fn not(&mut self, a: Cond) -> Result<Cond, String> {
        match a {
            Cond::True => Ok(Cond::False),
            Cond::False => Ok(Cond::True),
            Cond::Node(i) => {
                self.negated = true;
                self.node(Term::Not(i))
            }
        }
    }
}

/// The matches of a sequence from one start tick: for each tick just after a match ends, when
/// that match exists. A key equal to the start tick is the empty match. No condition is
/// [`Cond::False`].
type Ends = BTreeMap<u32, Cond>;

/// A constant finite range, as `(min, max)`.
fn bounds(range: &CycleRange, what: &str) -> Result<(u32, u32), String> {
    match range.max {
        CycleBound::Const(n) if n >= range.min => Ok((range.min, n)),
        CycleBound::Const(n) => Err(format!("{what} range [{}:{n}] with its bounds reversed", range.min)),
        CycleBound::Unbounded => Err(format!("{what} range [{}:$]", range.min)),
    }
}

/// Checks that `range` does not have reversed constant bounds (`max < min`).
pub(crate) fn bounds_checked(range: &CycleRange, what: &str) -> Result<(), String> {
    if let CycleBound::Const(n) = range.max {
        if n < range.min {
            return Err(format!("{what} range [{}:{n}] with its bounds reversed", range.min));
        }
    }
    Ok(())
}

pub(crate) fn too_long() -> String {
    format!("a property longer than {MAX_PROPERTY_SPAN} clock ticks")
}

pub(crate) fn too_large() -> String {
    format!("a property of more than {MAX_PROPERTY_TERMS} terms")
}

/// Enumerates the matches of bounded sequences, following the tight satisfaction relation of
/// IEEE 1800-2023 annex F with a match as the ticks `start .. end` (`end` not included).
pub(crate) struct Matcher<'a> {
    /// The netlist value of each boolean, clock and reset expression of the property, by
    /// [`ExprId`].
    leaves: &'a [Option<ValueId>],
    pub(crate) terms: Terms,
}

impl<'a> Matcher<'a> {
    pub(crate) fn new(leaves: &'a [Option<ValueId>]) -> Self {
        Self { leaves, terms: Terms::default() }
    }

    pub(crate) fn add(&mut self, ends: &mut Ends, end: u32, cond: Cond) -> Result<(), String> {
        if cond == Cond::False {
            return Ok(());
        }
        let had = ends.get(&end).copied().unwrap_or(Cond::False);
        let both = self.terms.or(had, cond)?;
        ends.insert(end, both);
        Ok(())
    }

    fn leaf(&mut self, at: u32, e: ExprId) -> Result<Cond, String> {
        if at > MAX_PROPERTY_SPAN {
            return Err(too_long());
        }
        let value = self.leaves.get(e.0 as usize).copied().flatten().ok_or("an expression that was not lowered")?;
        self.terms.leaf(at, value)
    }

    /// `lhs ##[min:max] rhs` from tick `start`, given the matches of `lhs` (`None`: no left
    /// operand).
    fn delay(&mut self, lhs: Option<Ends>, start: u32, min: u32, max: u32, rhs: &SeqExpr) -> Result<Ends, String> {
        // Where `rhs` starts, with the condition to get there: whatever `rhs` matches there,
        // and only when its match is not empty (`##0` joins the two on one shared tick).
        let mut starts: BTreeMap<u32, (Cond, Cond)> = BTreeMap::new();
        let Some(lhs) = lhs else {
            // `##n rhs` is `1[*n] ##1 rhs`.
            for n in min..=max {
                self.terms.step()?;
                let at = start.saturating_add(n);
                if at > MAX_PROPERTY_SPAN + 1 {
                    return Err(too_long());
                }
                starts.insert(at, (Cond::True, Cond::False));
            }
            return self.after(starts, rhs);
        };
        for (&end, &cond) in &lhs {
            for n in min..=max {
                self.terms.step()?;
                let (at, fused) = match n {
                    // An empty left match has no tick to share.
                    0 if end == start => continue,
                    0 => (end - 1, true),
                    _ => (end.saturating_add(n - 1), false),
                };
                if at > MAX_PROPERTY_SPAN + 1 {
                    return Err(too_long());
                }
                let slot = starts.entry(at).or_insert((Cond::False, Cond::False));
                if fused {
                    slot.1 = self.terms.or(slot.1, cond)?;
                } else {
                    slot.0 = self.terms.or(slot.0, cond)?;
                }
            }
        }
        self.after(starts, rhs)
    }

    /// The matches of `rhs` from each tick of `starts`, under that tick's conditions.
    fn after(&mut self, starts: BTreeMap<u32, (Cond, Cond)>, rhs: &SeqExpr) -> Result<Ends, String> {
        let mut out = Ends::new();
        for (at, (any, fused)) in starts {
            let either = self.terms.or(any, fused)?;
            for (end, cond) in self.matches(rhs, at)? {
                let reach = if end > at { either } else { any };
                let both = self.terms.and(reach, cond)?;
                self.add(&mut out, end, both)?;
            }
        }
        Ok(out)
    }

    /// The matches of `s` that start at tick `start`.
    pub(crate) fn matches(&mut self, s: &SeqExpr, start: u32) -> Result<Ends, String> {
        self.terms.step()?;
        let mut out = Ends::new();
        match s {
            SeqExpr::Bool(e) => {
                let cond = self.leaf(start, *e)?;
                out.insert(start + 1, cond);
            }
            SeqExpr::Delay { range, lhs, rhs } => {
                let (min, max) = bounds(range, "the delay")?;
                return match lhs {
                    Some(l) => {
                        let l = self.matches(l, start)?;
                        self.delay(Some(l), start, min, max, rhs)
                    }
                    None => self.delay(None, start, min, max, rhs),
                };
            }
            SeqExpr::Fusion(a, b) => {
                let a = self.matches(a, start)?;
                return self.delay(Some(a), start, 0, 0, b);
            }
            SeqExpr::Repeat { kind: RepeatKind::Consecutive, range, seq } => {
                let (min, max) = bounds(range, "the repetition")?;
                // The matches of `count` repetitions, starting with none: the empty match.
                let mut reps = Ends::from([(start, Cond::True)]);
                for count in 0..=max {
                    self.terms.step()?;
                    if count >= min {
                        for (&end, &cond) in &reps {
                            self.add(&mut out, end, cond)?;
                        }
                    }
                    if count == max {
                        break;
                    }
                    let mut next = Ends::new();
                    for (&at, &so_far) in &reps {
                        for (end, cond) in self.matches(seq, at)? {
                            let both = self.terms.and(so_far, cond)?;
                            self.add(&mut next, end, both)?;
                        }
                    }
                    // More repetitions add nothing once a count has no match, or the same
                    // matches as the count before it (when the operand's match is empty).
                    if next.is_empty() || (next == reps && count >= min) {
                        break;
                    }
                    reps = next;
                }
            }
            SeqExpr::Repeat { kind: RepeatKind::Goto, .. } => return Err("the goto repetition [->]".into()),
            SeqExpr::Repeat { kind: RepeatKind::NonConsecutive, .. } => {
                return Err("the non-consecutive repetition [=]".into())
            }
            SeqExpr::Or(a, b) => {
                out = self.matches(a, start)?;
                for (end, cond) in self.matches(b, start)? {
                    self.add(&mut out, end, cond)?;
                }
            }
            SeqExpr::Intersect(a, b) => {
                let a = self.matches(a, start)?;
                for (end, cond) in self.matches(b, start)? {
                    if let Some(&other) = a.get(&end) {
                        let both = self.terms.and(other, cond)?;
                        self.add(&mut out, end, both)?;
                    }
                }
            }
            SeqExpr::And(a, b) => {
                // Both match from `start`; the match ends where the later of the two ends.
                let a = self.matches(a, start)?;
                let b = self.matches(b, start)?;
                let ends: BTreeSet<u32> = a.keys().chain(b.keys()).copied().collect();
                let (mut a_by, mut b_by) = (Cond::False, Cond::False);
                for end in ends {
                    let a_here = a.get(&end).copied().unwrap_or(Cond::False);
                    let b_here = b.get(&end).copied().unwrap_or(Cond::False);
                    a_by = self.terms.or(a_by, a_here)?;
                    b_by = self.terms.or(b_by, b_here)?;
                    let a_last = self.terms.and(a_here, b_by)?;
                    let b_last = self.terms.and(b_here, a_by)?;
                    let cond = self.terms.or(a_last, b_last)?;
                    self.add(&mut out, end, cond)?;
                }
            }
            SeqExpr::Within(a, b) => {
                // A match of `b` with a match of `a` somewhere inside it.
                let b = self.matches(b, start)?;
                let Some(&last) = b.keys().next_back() else { return Ok(out) };
                let mut inner = Vec::new();
                for at in start..=last {
                    inner.push(self.matches(a, at)?);
                }
                for (end, cond) in b {
                    let mut inside = Cond::False;
                    for from in inner.iter().take((end - start) as usize + 1) {
                        for (_, &c) in from.range(..=end) {
                            inside = self.terms.or(inside, c)?;
                        }
                    }
                    let both = self.terms.and(cond, inside)?;
                    self.add(&mut out, end, both)?;
                }
            }
            SeqExpr::Throughout { cond, seq } => {
                // The condition holds at every tick of the match.
                let (mut held, mut upto) = (Cond::True, start);
                for (end, matched) in self.matches(seq, start)? {
                    while upto < end {
                        let here = self.leaf(upto, *cond)?;
                        held = self.terms.and(held, here)?;
                        upto += 1;
                    }
                    let both = self.terms.and(held, matched)?;
                    self.add(&mut out, end, both)?;
                }
            }
            SeqExpr::FirstMatch(s) => {
                // A match with no match that ends before it.
                let mut earlier = Cond::False;
                for (end, cond) in self.matches(s, start)? {
                    let none = self.terms.not(earlier)?;
                    let first = self.terms.and(cond, none)?;
                    self.add(&mut out, end, first)?;
                    earlier = self.terms.or(earlier, cond)?;
                }
            }
            SeqExpr::MatchItems { .. } => {
                return Err("unbounded local-variable reassignment or assumption".into());
            }
            SeqExpr::Clocked { .. } => return Err("a sequence with its own clock".into()),
        }
        Ok(out)
    }

    /// When the sequence property `s` holds from tick `start`: some match of it exists.
    /// Also returns the tick of the last boolean any match reads.
    fn holds(&mut self, s: &SeqExpr, start: u32) -> Result<(Cond, u32), String> {
        let ends = self.matches(s, start)?;
        // IEEE 1800-2023 16.12.22: a sequence used as a property admits no empty match and
        // has to have a match.
        if ends.contains_key(&start) {
            return Err("a sequence that admits an empty match, used as a property".into());
        }
        let Some(&last) = ends.keys().next_back() else {
            return Err("a sequence that has no match, used as a property".into());
        };
        let mut any = Cond::False;
        for cond in ends.into_values() {
            any = self.terms.or(any, cond)?;
        }
        Ok((any, last - 1))
    }
}

/// The sequence a property that is only a sequence stands for. Besides a sequence itself,
/// the property operators with a bound are sequences in other words, on an infinite trace:
/// `nexttime [N] p` is `##N p`, `eventually [M:N] p` is `##[M:N] p`, and `always [M:N] p` is
/// `##M p and ##(M+1) p and ... and ##N p`. Weak and strong forms agree, since the bound is
/// always reached.
pub(crate) fn as_seq(p: &PropExpr) -> Result<Cow<'_, SeqExpr>, String> {
    let delayed = |range: CycleRange, s: SeqExpr| SeqExpr::Delay { range, lhs: None, rhs: Box::new(s) };
    match p {
        // On an infinite trace a bounded sequence always ends, so weak and strong agree.
        PropExpr::Seq(s) | PropExpr::Weak(s) | PropExpr::Strong(s) => Ok(Cow::Borrowed(s)),
        PropExpr::Nexttime { cycles, prop, .. } => {
            Ok(Cow::Owned(delayed(CycleRange::exact(*cycles), as_seq(prop)?.into_owned())))
        }
        PropExpr::Eventually { range, prop, .. } if range.max != CycleBound::Unbounded => {
            Ok(Cow::Owned(delayed(*range, as_seq(prop)?.into_owned())))
        }
        PropExpr::Always { range, prop, .. } => {
            let CycleBound::Const(last) = range.max else {
                return Err("`always` with no upper bound".into());
            };
            if last > MAX_PROPERTY_SPAN || last < range.min {
                return Err(too_long());
            }
            let inner = as_seq(prop)?.into_owned();
            let mut all = delayed(CycleRange::exact(range.min), inner.clone());
            for at in range.min + 1..=last {
                all = SeqExpr::And(Box::new(all), Box::new(delayed(CycleRange::exact(at), inner.clone())));
            }
            Ok(Cow::Owned(all))
        }
        other => Err(prop_name(other).into()),
    }
}

pub(crate) fn prop_name(p: &PropExpr) -> &'static str {
    match p {
        PropExpr::Seq(_) | PropExpr::Weak(_) | PropExpr::Strong(_) => "a sequence",
        PropExpr::Not(_) => "property `not`",
        PropExpr::And(..) => "property `and`",
        PropExpr::Or(..) => "property `or`",
        PropExpr::Implies(..) => "`implies`",
        PropExpr::Iff(..) => "property `iff`",
        PropExpr::OverlappedImplication { .. } | PropExpr::NonOverlappedImplication { .. } => {
            "an implication inside another property operator"
        }
        PropExpr::FollowedBy { .. } => "followed-by (#-#, #=#)",
        PropExpr::Nexttime { .. } => "`nexttime` of a property that is not a bounded sequence",
        PropExpr::Always { .. } => "`always` with no upper bound",
        PropExpr::Eventually { strong: true, .. } => "`s_eventually` with a range, or inside another operator",
        PropExpr::Eventually { .. } => "`eventually`",
        PropExpr::Until { .. } => "`until`",
        PropExpr::IfElse { .. } => "property `if`",
        PropExpr::AcceptOn { .. } => "`accept_on` / `reject_on`",
        PropExpr::Clocked { .. } => "a property with its own clock inside",
    }
}

/// What a property requires of one attempt, as conditions of a [`Matcher`].
struct Shape {
    /// For each tick at which the consequent has to start: when the antecedent ends there,
    /// and when the consequent then has a match.
    obligations: Vec<(Cond, Cond)>,
    /// Tick of the last boolean, counted from the start of the attempt.
    span: u32,
}

impl Matcher<'_> {
    /// Evaluates bounded property `p` starting at tick `start`, returning `(holds_cond, last_tick)`.
    /// `allow_imp` permits an implication directly under `not (...)` while rejecting nested
    /// `a |-> (b |-> c)`.
    fn eval_prop(&mut self, p: &PropExpr, start: u32, allow_imp: bool) -> Result<(Cond, u32), String> {
        self.terms.step()?;
        if start > MAX_PROPERTY_SPAN {
            return Err(too_long());
        }
        match p {
            PropExpr::Not(inner) => {
                let (c, last) = self.eval_prop(inner, start, true)?;
                Ok((self.terms.not(c)?, last))
            }
            PropExpr::And(a, b) => {
                let (ca, la) = self.eval_prop(a, start, true)?;
                let (cb, lb) = self.eval_prop(b, start, true)?;
                Ok((self.terms.and(ca, cb)?, la.max(lb)))
            }
            PropExpr::Or(a, b) => {
                let (ca, la) = self.eval_prop(a, start, true)?;
                let (cb, lb) = self.eval_prop(b, start, true)?;
                Ok((self.terms.or(ca, cb)?, la.max(lb)))
            }
            PropExpr::Implies(a, b) => {
                let (ca, la) = self.eval_prop(a, start, true)?;
                let (cb, lb) = self.eval_prop(b, start, true)?;
                let na = self.terms.not(ca)?;
                Ok((self.terms.or(na, cb)?, la.max(lb)))
            }
            PropExpr::Iff(a, b) => {
                let (ca, la) = self.eval_prop(a, start, true)?;
                let (cb, lb) = self.eval_prop(b, start, true)?;
                let both = self.terms.and(ca, cb)?;
                let na = self.terms.not(ca)?;
                let nb = self.terms.not(cb)?;
                let neither = self.terms.and(na, nb)?;
                Ok((self.terms.or(both, neither)?, la.max(lb)))
            }
            PropExpr::IfElse { cond, then_prop, else_prop } => {
                let cond_val = self
                    .leaves
                    .get(cond.0 as usize)
                    .copied()
                    .flatten()
                    .ok_or_else(|| "an expression that was not lowered".to_string())?;
                let c_cond = self.terms.leaf(start, cond_val)?;
                let (ct, lt) = self.eval_prop(then_prop, start, true)?;
                let not_c = self.terms.not(c_cond)?;
                let then_ok = self.terms.or(not_c, ct)?;
                if let Some(ep) = else_prop {
                    let (ce, le) = self.eval_prop(ep, start, true)?;
                    let else_ok = self.terms.or(c_cond, ce)?;
                    Ok((self.terms.and(then_ok, else_ok)?, start.max(lt).max(le)))
                } else {
                    Ok((then_ok, start.max(lt)))
                }
            }
            PropExpr::FollowedBy { overlapped, lhs, rhs } => {
                let mut fb_starts: BTreeMap<u32, Cond> = BTreeMap::new();
                for (end, cond) in self.matches(lhs, start)? {
                    let at = match (*overlapped, end == start) {
                        (true, true) => continue,
                        (true, false) => end - 1,
                        (false, _) => end,
                    };
                    self.add(&mut fb_starts, at, cond)?;
                }
                if fb_starts.is_empty() {
                    return Err("an antecedent that has no match".into());
                }
                let mut any = Cond::False;
                let mut last_max = start;
                for (at, ant_cond) in fb_starts {
                    let (cons_cond, cons_last) = self.eval_prop(rhs, at, true)?;
                    let both = self.terms.and(ant_cond, cons_cond)?;
                    any = self.terms.or(any, both)?;
                    last_max = last_max.max(at).max(cons_last);
                }
                Ok((any, last_max))
            }
            PropExpr::OverlappedImplication { lhs, rhs } | PropExpr::NonOverlappedImplication { lhs, rhs }
                if allow_imp =>
            {
                let overlapped = matches!(p, PropExpr::OverlappedImplication { .. });
                let mut imp_starts: BTreeMap<u32, Cond> = BTreeMap::new();
                for (end, cond) in self.matches(lhs, start)? {
                    let at = match (overlapped, end == start) {
                        (true, true) => continue,
                        (true, false) => end - 1,
                        (false, _) => end,
                    };
                    self.add(&mut imp_starts, at, cond)?;
                }
                if imp_starts.is_empty() {
                    return Err("an antecedent that has no match".into());
                }
                let mut all = Cond::True;
                let mut last_max = start;
                for (at, ant_cond) in imp_starts {
                    let (cons_cond, cons_last) = self.eval_prop(rhs, at, false)?;
                    let not_ant = self.terms.not(ant_cond)?;
                    let met = self.terms.or(not_ant, cons_cond)?;
                    all = self.terms.and(all, met)?;
                    last_max = last_max.max(at).max(cons_last);
                }
                Ok((all, last_max))
            }
            PropExpr::Nexttime { cycles, prop, .. } if as_seq(p).is_err() => {
                let target = start.saturating_add(*cycles);
                if target > MAX_PROPERTY_SPAN {
                    return Err(too_long());
                }
                self.eval_prop(prop, target, true)
            }
            PropExpr::Eventually { range, prop, .. } if range.max != CycleBound::Unbounded && as_seq(p).is_err() => {
                let (min, max) = bounds(range, "eventually")?;
                let mut any = Cond::False;
                let mut last_max = start;
                for d in min..=max {
                    let target = start.saturating_add(d);
                    if target > MAX_PROPERTY_SPAN {
                        return Err(too_long());
                    }
                    let (c, l) = self.eval_prop(prop, target, true)?;
                    any = self.terms.or(any, c)?;
                    last_max = last_max.max(l);
                }
                Ok((any, last_max))
            }
            PropExpr::Always { range, prop, .. } if as_seq(p).is_err() => {
                let CycleBound::Const(last) = range.max else {
                    return Err("`always` with no upper bound".into());
                };
                if last > MAX_PROPERTY_SPAN || last < range.min {
                    return Err(too_long());
                }
                let mut all = Cond::True;
                let mut last_max = start;
                for d in range.min..=last {
                    let target = start.saturating_add(d);
                    if target > MAX_PROPERTY_SPAN {
                        return Err(too_long());
                    }
                    let (c, l) = self.eval_prop(prop, target, true)?;
                    all = self.terms.and(all, c)?;
                    last_max = last_max.max(l);
                }
                Ok((all, last_max))
            }
            other => {
                let seq = as_seq(other)?;
                self.holds(&seq, start)
            }
        }
    }

    /// `reached` is the condition under which an attempt starts at all.
    fn shape(&mut self, p: &PropExpr, reached: Cond) -> Result<Shape, String> {
        // Where the consequent starts, and when.
        let mut starts: BTreeMap<u32, Cond> = BTreeMap::new();
        let rhs_prop = match p {
            PropExpr::OverlappedImplication { lhs, rhs } | PropExpr::NonOverlappedImplication { lhs, rhs } => {
                let overlapped = matches!(p, PropExpr::OverlappedImplication { .. });
                for (end, cond) in self.matches(lhs, 0)? {
                    // `|->` starts the consequent at the last tick of a match, so an empty
                    // match starts none. `s |=> p` is `s ##1 1 |-> p`.
                    let at = match (overlapped, end) {
                        (true, 0) => continue,
                        (true, _) => end - 1,
                        (false, _) => end,
                    };
                    let cond = self.terms.and(reached, cond)?;
                    self.add(&mut starts, at, cond)?;
                }
                if starts.is_empty() {
                    return Err("an antecedent that has no match".into());
                }
                rhs.as_ref()
            }
            other => {
                starts.insert(0, reached);
                other
            }
        };
        let mut obligations = Vec::new();
        let mut span = 0;
        for (at, when) in starts {
            let (holds, last) = self.eval_prop(rhs_prop, at, false)?;
            span = span.max(at).max(last);
            obligations.push((when, holds));
        }
        if span > MAX_PROPERTY_SPAN {
            return Err(too_long());
        }
        Ok(Shape { obligations, span })
    }
}

/// What [`Netlist::sva_until`] made: a check's enable and expression, or the signal of a
/// [`Liveness`].
pub(crate) enum Monitor {
    Check(ValueId, ValueId),
    Liveness(ValueId),
    /// `s_until`: the check of `until`, and the signal for its end having to come.
    Both(ValueId, ValueId, ValueId),
}

/// What compiling one property made.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Compiled {
    /// `Netlist::checks[i]` decides it.
    Check(usize),
    /// `Netlist::liveness[i]` does.
    Liveness(usize),
    /// Both do (`s_until`): the check for what has to hold meanwhile, the liveness
    /// obligation for the end having to come.
    CheckAndLiveness(usize, usize),
}

/// The plan of `[seq |-> | seq |=>] b until c` (or `until_with`): a one-bit monitor that is
/// set where the antecedent lets the `until` start and stays set up to the tick `c` holds.
pub(crate) struct Until {
    /// Where the `until` can start, as a tick of the attempt, with the condition for it
    /// and the first tick counter value at which that condition reads only sampled values.
    starts: Vec<(u32, Cond, u32)>,
    /// Sticky `always`: once started, re-triggers on every subsequent tick until `disable iff`.
    sticky: bool,
    /// `b`: has to hold while the monitor is set. `None` for `s_eventually c`, where only
    /// the end has to come: that is made into a [`Liveness`], not a check.
    hold: Option<ValueId>,
    /// `c`: ends it (`None` for unbounded `always b`, i.e. `b until 0`).
    release: Option<ValueId>,
    /// `until_with`: `b` has to hold at the tick `c` holds too.
    with: bool,
    /// `s_until` / `s_until_with`: `c` has to come, too. A [`Liveness`] beside the check.
    strong: bool,
}

/// True for `s_eventually` with no range (or the whole range `[0:$]`).
fn is_eventually(p: &PropExpr) -> bool {
    matches!(p, PropExpr::Eventually { strong: true, range, .. }
        if range.min == 0 && range.max == CycleBound::Unbounded)
}

fn is_unbounded_always(p: &PropExpr) -> bool {
    matches!(p, PropExpr::Always { range, .. } if range.max == CycleBound::Unbounded)
}

fn is_until_like(p: &PropExpr) -> bool {
    matches!(p, PropExpr::Until { .. }) || is_eventually(p) || is_unbounded_always(p)
}

/// The `until` of a property that is one, alone or as the consequent of an implication:
/// its antecedent (with whether the implication is `|->`), and the `until` itself.
type UntilParts<'a> = (Option<(&'a SeqExpr, bool)>, &'a PropExpr);

fn until_parts(p: &PropExpr) -> Option<UntilParts<'_>> {
    match p {
        _ if is_until_like(p) => Some((None, p)),
        PropExpr::OverlappedImplication { lhs, rhs } if is_until_like(rhs) => Some((Some((lhs, true)), rhs)),
        PropExpr::NonOverlappedImplication { lhs, rhs } if is_until_like(rhs) => Some((Some((lhs, false)), rhs)),
        _ => None,
    }
}

/// The terms `root` is made of.
pub(crate) fn live_terms(nodes: &[Term], root: Cond) -> Vec<bool> {
    let mut live = vec![false; nodes.len()];
    if let Cond::Node(i) = root {
        live[i as usize] = true;
    }
    for i in (0..nodes.len()).rev() {
        if !live[i] {
            continue;
        }
        let (a, b) = match nodes[i] {
            Term::Leaf { .. } => continue,
            Term::Not(a) => (Cond::Node(a), Cond::True),
            Term::And(a, b) | Term::Or(a, b) => (a, b),
        };
        for operand in [a, b] {
            if let Cond::Node(j) = operand {
                live[j as usize] = true;
            }
        }
    }
    live
}

/// A property as conditions over its leaves, ready to be made into a check.
pub(crate) struct Plan {
    pub(crate) kind: PropKind,
    pub(crate) loc: Loc,
    pub(crate) clock: ClockSpec,
    pub(crate) terms: Vec<Term>,
    /// The terms the check reads.
    pub(crate) live: Vec<bool>,
    /// Whether the booleans have to be made two-state (a condition is negated).
    pub(crate) two_state: bool,
    /// The check's enable (before the warm-up and `disable iff`) and its expression.
    pub(crate) enable: Cond,
    pub(crate) expr: Cond,
    pub(crate) disable: Option<ValueId>,
    pub(crate) span: u32,
    /// First tick at which the check may fire.
    pub(crate) warm: u32,
    /// For `until`: the monitor to make instead of `enable` and `expr`.
    pub(crate) until: Option<Until>,
    /// For unbounded / `[->]` / `[=]` sequences: the finite-state automaton monitor.
    pub(crate) automaton: Option<crate::sva_nfa::AutomatonPlan>,
}

/// A tick counter to make: its clock, the highest tick it must count to, and once made its
/// value and width.
type TickCounter = (ClockSpec, u32, Option<(ValueId, u32)>);

/// Working state of [`Netlist::lookback`], kept across calls.
pub(crate) struct Lookback {
    /// The answer for each value already visited.
    pub(crate) memo: Vec<Option<u32>>,
    /// Values whose operands are on the stack.
    pub(crate) open: Vec<bool>,
}

/// The cover of an attempt of assertion `p` that is checked (`witness == false`), or of one
/// that is checked and holds (`witness`), with `p`'s clock, first ticks, disable window and
/// span. `None` when `p` is not an assertion with a condition that starts its attempts
/// (no antecedent, no procedural enable) or is an `until`.
fn related_cover(p: &Plan, witness: bool) -> Option<Plan> {
    if p.automaton.is_some() {
        return crate::sva_nfa::related_automaton_cover(p, witness);
    }
    if p.kind != PropKind::Assert || p.until.is_some() || p.enable == Cond::True {
        return None;
    }
    let mut terms = p.terms.clone();
    let expr = match (witness, p.enable, p.expr) {
        (false, enable, _) => enable,
        (true, Cond::False, _) | (true, _, Cond::False) => Cond::False,
        (true, enable, Cond::True) => enable,
        (true, enable, expr) => {
            terms.push(Term::And(enable, expr));
            Cond::Node(terms.len() as u32 - 1)
        }
    };
    let live = live_terms(&terms, expr);
    Some(Plan {
        kind: PropKind::Cover,
        loc: p.loc,
        clock: p.clock,
        terms,
        live,
        two_state: p.two_state,
        enable: Cond::True,
        expr,
        disable: p.disable,
        span: p.span,
        warm: p.warm,
        until: None,
        automaton: None,
    })
}

/// The precondition and witness covers `opts` asks for, for the named plans in `plans`,
/// to emit after them.
fn related_covers(plans: &[(Plan, Option<String>)], opts: &PropertyOptions) -> Vec<(Plan, Option<String>)> {
    let mut out = Vec::new();
    for (p, name) in plans {
        let Some(name) = name else { continue };
        for (wanted, witness, suffix) in
            [(opts.precondition_covers, false, "precondition"), (opts.witness_covers, true, "witness")]
        {
            if let Some(c) = related_cover(p, witness).filter(|_| wanted) {
                out.push((c, Some(format!("{name}:{suffix}"))));
            }
        }
    }
    out
}

impl Netlist {
    /// How many clock ticks back `v` reads through sampled-value functions.
    pub(crate) fn lookback(&self, v: ValueId, memo: &mut Lookback) -> u32 {
        // Iterative: a property can read through a deep cone of logic.
        let Lookback { memo, open } = memo;
        let mut stack = vec![v.0 as usize];
        let mut deps: Vec<usize> = Vec::new();
        while let Some(&i) = stack.last() {
            if memo[i].is_some() {
                stack.pop();
                continue;
            }
            deps.clear();
            let mut own = 0;
            match &self.values[i].kind {
                ValueKind::Op { args, .. } => deps.extend(args.iter().map(|a| a.0 as usize)),
                ValueKind::MemRead { addr, .. } => deps.push(addr.0 as usize),
                ValueKind::Sampled(si) => {
                    let s = &self.sampled[*si];
                    own = match s.kind {
                        SampledKind::Sampled => 0,
                        SampledKind::Past => s.depth,
                        _ => 1,
                    };
                    deps.push(s.expr.0 as usize);
                    deps.extend(s.gate.map(|g| g.0 as usize));
                }
                ValueKind::ClockEdge(clk) => {
                    deps.push(clk.signal.0 as usize);
                    deps.extend(clk.iff.map(|i| i.0 as usize));
                }
                ValueKind::Input(_) | ValueKind::Const(_) | ValueKind::StateOut(_) | ValueKind::Undriven(_) => {}
            }
            if !open[i] {
                open[i] = true;
                let before = stack.len();
                stack.extend(deps.iter().copied().filter(|&d| memo[d].is_none() && !open[d]));
                if stack.len() > before {
                    continue;
                }
            }
            let deepest = deps.iter().filter_map(|&d| memo[d]).max().unwrap_or(0);
            memo[i] = Some(own.saturating_add(deepest));
            stack.pop();
        }
        memo[v.0 as usize].unwrap_or(0)
    }

    /// Plans the check for `prop`, whose expressions have the netlist values `leaves` (by
    /// [`ExprId`]) and which is reached under `reached` when it stands in procedural code.
    fn plan(
        &self,
        prop: &BoundProperty,
        leaves: &[Option<ValueId>],
        reached: Option<ValueId>,
        opts: &PropertyOptions,
        memo: &mut Lookback,
    ) -> Result<Plan, String> {
        let clock =
            prop.clock.as_ref().ok_or("a property with no clock (no clocking event and no default clocking)")?;
        if clock.iff.is_some() {
            return Err("a clocking event with `iff`".into());
        }
        let edge = match clock.edge {
            SvaEdge::Posedge => Edge::Posedge,
            SvaEdge::Negedge => Edge::Negedge,
            SvaEdge::AnyEdge => return Err("a clocking event on both edges".into()),
        };
        let not_lowered = || "an expression that was not lowered".to_string();
        let leaf = |e: ExprId| leaves.get(e.0 as usize).copied().flatten();
        let signal = leaf(clock.signal).ok_or_else(not_lowered)?;
        let clock_spec = ClockSpec::simple(signal, edge);
        let disable = match prop.disable_iff {
            Some(d) => Some(leaf(d).ok_or_else(not_lowered)?),
            None => None,
        };
        if crate::sva_nfa::prop_needs_automaton(&prop.expr) {
            return crate::sva_nfa::plan_automaton(self, prop, leaves, reached, clock_spec, disable, opts, memo);
        }
        let mut m = Matcher { leaves, terms: Terms::default() };
        // In procedural code under a condition: the attempt starts only when it is reached.
        let reached = match reached {
            Some(v) => m.terms.leaf(0, v)?,
            None => Cond::True,
        };
        if let Some((antecedent, until)) = until_parts(&prop.expr) {
            return self.plan_until(prop, antecedent, until, m, reached, clock_spec, opts, memo);
        }
        let Shape { obligations, span } = m.shape(&prop.expr, reached)?;
        let mut terms = m.terms;
        let (enable, expr) = match (prop.kind, &obligations[..]) {
            (PropKind::Cover, _) => {
                let mut any = Cond::False;
                for &(when, holds) in &obligations {
                    let both = terms.and(when, holds)?;
                    any = terms.or(any, both)?;
                }
                (Cond::True, any)
            }
            (_, &[(when, holds)]) => (when, holds),
            _ => {
                // Checked when any obligation is due; each one that is due has to hold.
                let (mut any, mut all) = (Cond::False, Cond::True);
                for &(when, holds) in &obligations {
                    any = terms.or(any, when)?;
                    let idle = terms.not(when)?;
                    let met = terms.or(idle, holds)?;
                    all = terms.and(all, met)?;
                }
                (any, all)
            }
        };
        // The terms the check reads: operands come before the terms that use them.
        let mut live = vec![false; terms.nodes.len()];
        for root in [enable, expr] {
            if let Cond::Node(i) = root {
                live[i as usize] = true;
            }
        }
        for i in (0..terms.nodes.len()).rev() {
            if !live[i] {
                continue;
            }
            let (a, b) = match terms.nodes[i] {
                Term::Leaf { .. } => continue,
                Term::Not(a) => (Cond::Node(a), Cond::True),
                Term::And(a, b) | Term::Or(a, b) => (a, b),
            };
            for operand in [a, b] {
                if let Cond::Node(j) = operand {
                    live[j as usize] = true;
                }
            }
        }
        let mut history = 0u32;
        for (i, t) in terms.nodes.iter().enumerate() {
            if let (true, &Term::Leaf { at, value }) = (live[i], t) {
                history = history.max((span - at).saturating_add(self.lookback(value, memo)));
            }
        }
        if let Some(d) = disable {
            history = history.max(span.saturating_add(self.lookback(d, memo)));
        }
        let skip = self.skip_for(ClockSpec::simple(signal, edge), opts);
        let warm = skip.saturating_add(span).max(history);
        Ok(Plan {
            kind: prop.kind,
            loc: prop.loc,
            clock: ClockSpec::simple(signal, edge),
            terms: terms.nodes,
            live,
            two_state: terms.negated,
            enable,
            expr,
            disable,
            span,
            warm,
            until: None,
            automaton: None,
        })
    }

    /// The first tick counter value at which properties on `clock` may be checked
    /// ([`PropertyOptions::skip_cycles`], or the entry for this clock and edge).
    pub(crate) fn skip_for(&self, clock: ClockSpec, opts: &PropertyOptions) -> u32 {
        match self.value(clock.signal).kind {
            ValueKind::Input(i) => opts
                .skip_by_clock
                .iter()
                .find(|k| k.input == self.inputs[i].name && k.posedge == (clock.edge == Edge::Posedge))
                .map(|k| k.ticks),
            _ => None,
        }
        .unwrap_or(opts.skip_cycles)
    }

    /// Plans `[antecedent |-> | antecedent |=>] b until c`.
    #[allow(clippy::too_many_arguments)]
    fn plan_until(
        &self,
        prop: &BoundProperty,
        antecedent: Option<(&SeqExpr, bool)>,
        until: &PropExpr,
        mut m: Matcher<'_>,
        reached: Cond,
        clock: ClockSpec,
        opts: &PropertyOptions,
        memo: &mut Lookback,
    ) -> Result<Plan, String> {
        let not_lowered = || "an expression that was not lowered".to_string();
        let leaf = |e: ExprId| m.leaves.get(e.0 as usize).copied().flatten();
        let mut ends = false;
        let mut sticky = false;
        let mut shift = 0u32;
        let mut cur_until = until;
        while let PropExpr::Always { range, prop: inner, .. } = cur_until {
            if range.max != CycleBound::Unbounded {
                break;
            }
            if prop.kind == PropKind::Cover {
                return Err("a cover of `always` with no upper bound".into());
            }
            shift = shift.saturating_add(range.min);
            if shift > MAX_PROPERTY_SPAN {
                return Err(too_long());
            }
            sticky = true;
            cur_until = inner;
        }
        let (hold, release, with) = match cur_until {
            PropExpr::Until { strong, overlapping, lhs, rhs } => {
                if prop.kind == PropKind::Cover {
                    return Err("a cover of `until`".into());
                }
                let boolean = |p: &PropExpr| match as_seq(p).as_deref() {
                    Ok(SeqExpr::Bool(e)) => Ok(*e),
                    _ => Err("`until` between properties that are not single booleans".to_string()),
                };
                let hold = leaf(boolean(lhs)?).ok_or_else(not_lowered)?;
                let release = leaf(boolean(rhs)?).ok_or_else(not_lowered)?;
                ends = *strong;
                (Some(hold), Some(release), *overlapping)
            }
            PropExpr::Eventually { strong: true, range, prop: awaited } if range.max == CycleBound::Unbounded => {
                if prop.kind == PropKind::Cover {
                    return Err("a cover of `s_eventually`".into());
                }
                shift = shift.saturating_add(range.min);
                if shift > MAX_PROPERTY_SPAN {
                    return Err(too_long());
                }
                let Ok(SeqExpr::Bool(e)) = as_seq(awaited).as_deref().cloned() else {
                    return Err("`s_eventually` of a property that is not a single boolean".into());
                };
                (None, Some(leaf(e).ok_or_else(not_lowered)?), false)
            }
            other if sticky => match as_seq(other).as_deref() {
                Ok(SeqExpr::Bool(e)) => {
                    // `_sva_until` with `release = None` already stays active forever until `disable iff`.
                    sticky = false;
                    (Some(leaf(*e).ok_or_else(not_lowered)?), None, false)
                }
                _ => return Err("`always` with no upper bound".into()),
            },
            _ => unreachable!("until_parts returns an until, s_eventually, or unbounded always"),
        };
        let disable = match prop.disable_iff {
            Some(d) => Some(leaf(d).ok_or_else(not_lowered)?),
            None => None,
        };
        // Where the `until` starts, and when.
        let mut starts: BTreeMap<u32, Cond> = BTreeMap::new();
        match antecedent {
            Some((seq, overlapped)) => {
                for (end, cond) in m.matches(seq, 0)? {
                    let at = match (overlapped, end) {
                        (true, 0) => continue,
                        (true, _) => end - 1,
                        (false, _) => end,
                    };
                    let at = at.saturating_add(shift);
                    let cond = m.terms.and(reached, cond)?;
                    m.add(&mut starts, at, cond)?;
                }
                if starts.is_empty() {
                    return Err("an antecedent that has no match".into());
                }
            }
            None => {
                starts.insert(shift, reached);
            }
        }
        let terms = m.terms;
        let skip = self.skip_for(clock, opts);
        let now = hold.map_or(0, |h| self.lookback(h, memo)).max(release.map_or(0, |r| self.lookback(r, memo)));
        let gone = disable.map_or(0, |d| self.lookback(d, memo));
        let mut live = vec![false; terms.nodes.len()];
        let mut planned = Vec::new();
        let (mut span, mut warm) = (0u32, 0u32);
        for (at, when) in starts {
            if at > MAX_PROPERTY_SPAN {
                return Err(too_long());
            }
            // Everything the start reads, the booleans of the `until` and the disable
            // condition over the antecedent's ticks have to be sampled values.
            let mut history = now.max(if disable.is_some() { at.saturating_add(gone) } else { 0 });
            for (i, used) in live_terms(&terms.nodes, when).into_iter().enumerate() {
                if let (true, &Term::Leaf { at: tick, value }) = (used, &terms.nodes[i]) {
                    live[i] = true;
                    history = history.max((at - tick).saturating_add(self.lookback(value, memo)));
                }
                live[i] |= used;
            }
            let first = skip.saturating_add(at).max(history);
            span = span.max(at);
            warm = warm.max(first);
            planned.push((at, when, first));
        }
        Ok(Plan {
            kind: prop.kind,
            loc: prop.loc,
            clock,
            terms: terms.nodes,
            live,
            two_state: terms.negated,
            enable: Cond::True,
            expr: Cond::True,
            disable,
            span,
            warm,
            until: Some(Until { starts: planned, sticky, hold, release, with, strong: ends }),
            automaton: None,
        })
    }

    pub(crate) fn sva_value(&mut self, width: u32, four_state: bool, kind: ValueKind, loc: Loc) -> ValueId {
        let id = ValueId(self.values.len() as u32);
        self.values.push(ValueNode { id, width, signed: false, four_state, kind, name: None, loc });
        id
    }

    pub(crate) fn sva_op(&mut self, op: NetOp, args: Vec<ValueId>, width: u32, loc: Loc) -> ValueId {
        let four = args.iter().any(|a| self.value(*a).four_state);
        self.sva_value(width, four, ValueKind::Op { op, args }, loc)
    }

    pub(crate) fn sva_const(&mut self, width: u32, v: u32, loc: Loc) -> ValueId {
        self.sva_value(width, false, ValueKind::Const(CVal::new(width, false, i64::from(v))), loc)
    }

    /// `v` as one bit: true when any bit is set.
    pub(crate) fn sva_bool(&mut self, v: ValueId, loc: Loc) -> ValueId {
        if self.value(v).width == 1 {
            v
        } else {
            self.sva_op(NetOp::RedOr, vec![v], 1, loc)
        }
    }

    /// `v` as it was `depth` ticks of `clock` ago.
    pub(crate) fn sva_past(&mut self, v: ValueId, depth: u32, clock: ClockSpec, loc: Loc) -> ValueId {
        if depth == 0 {
            return v;
        }
        let (width, four) = (self.value(v).width, self.value(v).four_state);
        let out = self.sva_value(width, four, ValueKind::Sampled(self.sampled.len()), loc);
        self.sampled.push(SampledNode {
            kind: SampledKind::Past,
            expr: v,
            depth,
            clock: Some(clock),
            gate: None,
            out,
            loc,
        });
        out
    }

    /// The conjunction of `acc` and `v` (`None` is true).
    pub(crate) fn sva_and(&mut self, acc: Option<ValueId>, v: ValueId, loc: Loc) -> Option<ValueId> {
        Some(match acc {
            None => v,
            Some(a) => self.sva_op(NetOp::LogAnd, vec![a, v], 1, loc),
        })
    }

    /// The conditions `p.enable` and `p.expr` as values at tick `p.span` of an attempt, each
    /// boolean read back to its own tick (`None` is true).
    fn sva_conds(&mut self, p: &Plan, loc: Loc) -> (Option<ValueId>, Option<ValueId>) {
        let mut made: Vec<Option<ValueId>> = vec![None; p.terms.len()];
        for (i, term) in p.terms.iter().enumerate() {
            if !p.live[i] {
                continue;
            }
            // Operands are never constants: `Terms` folds those away.
            let of = |made: &[Option<ValueId>], c: Cond| match c {
                Cond::Node(j) => made[j as usize].expect("an operand is made before its use"),
                Cond::False | Cond::True => unreachable!("constant operand"),
            };
            made[i] = Some(match *term {
                Term::Leaf { at, value } => {
                    let mut b = self.sva_bool(value, loc);
                    // Under a negation an unknown boolean has to count as false, as it does
                    // everywhere else by not being true.
                    if p.two_state && self.value(b).four_state {
                        let cast = ValueKind::Op { op: NetOp::CastFourState { four_state: false }, args: vec![b] };
                        b = self.sva_value(1, false, cast, loc);
                    }
                    self.sva_past(b, p.span - at, p.clock, loc)
                }
                Term::Not(a) => self.sva_op(NetOp::LogNot, vec![of(&made, Cond::Node(a))], 1, loc),
                Term::And(a, b) => self.sva_op(NetOp::LogAnd, vec![of(&made, a), of(&made, b)], 1, loc),
                Term::Or(a, b) => self.sva_op(NetOp::LogOr, vec![of(&made, a), of(&made, b)], 1, loc),
            });
        }
        let mut root = |c: Cond| match c {
            Cond::True => None,
            Cond::Node(i) => made[i as usize],
            Cond::False => Some(self.sva_const(1, 0, loc)),
        };
        let enable = root(p.enable);
        let expr = root(p.expr);
        (enable, expr)
    }

    /// The condition `root` of plan `p` as a value at tick `at` of an attempt, each boolean
    /// read back to its own tick (`None` is true).
    pub(crate) fn sva_cond_at(&mut self, p: &Plan, root: Cond, at: u32, loc: Loc) -> Option<ValueId> {
        let live = live_terms(&p.terms, root);
        let mut made: Vec<Option<ValueId>> = vec![None; p.terms.len()];
        for (i, term) in p.terms.iter().enumerate() {
            if !live[i] {
                continue;
            }
            let of = |made: &[Option<ValueId>], c: Cond| match c {
                Cond::Node(j) => made[j as usize].expect("an operand is made before its use"),
                Cond::False | Cond::True => unreachable!("constant operand"),
            };
            made[i] = Some(match *term {
                Term::Leaf { at: tick, value } => {
                    let b = self.sva_bool(value, loc);
                    let b = if p.two_state { self.sva_two_state(b, loc) } else { b };
                    self.sva_past(b, at - tick, p.clock, loc)
                }
                Term::Not(a) => self.sva_op(NetOp::LogNot, vec![of(&made, Cond::Node(a))], 1, loc),
                Term::And(a, b) => self.sva_op(NetOp::LogAnd, vec![of(&made, a), of(&made, b)], 1, loc),
                Term::Or(a, b) => self.sva_op(NetOp::LogOr, vec![of(&made, a), of(&made, b)], 1, loc),
            });
        }
        match root {
            Cond::True => None,
            Cond::Node(i) => made[i as usize],
            Cond::False => Some(self.sva_const(1, 0, loc)),
        }
    }

    /// `b` with an unknown value counting as false.
    pub(crate) fn sva_two_state(&mut self, b: ValueId, loc: Loc) -> ValueId {
        if !self.value(b).four_state {
            return b;
        }
        let cast = ValueKind::Op { op: NetOp::CastFourState { four_state: false }, args: vec![b] };
        self.sva_value(1, false, cast, loc)
    }

    /// The check of an `until` plan: a monitor bit that is set where the `until` starts and
    /// stays set up to the tick its end holds; while it is set, the held boolean has to hold.
    /// Returns the check's enable and expression. For `s_eventually` there is no check: the
    /// monitor is set until the awaited boolean holds, and the value returned is the
    /// [`Liveness::signal`] (see [`Self::sva_liveness`]).
    fn sva_until(&mut self, p: &Plan, u: &Until, ticks: Option<(ValueId, u32)>, nth: usize) -> Monitor {
        let loc = p.loc;
        let off_now = p.disable.map(|d| {
            let db = self.sva_bool(d, loc);
            let d2 = self.sva_two_state(db, loc);
            (d2, self.sva_op(NetOp::LogNot, vec![d2], 1, loc))
        });
        let dis_rst = off_now.map(|(d2, _)| {
            let zero = self.sva_const(1, 0, loc);
            AsyncReset { signal: d2, active_high: true, value: zero }
        });
        // Where it starts now: an antecedent that ends here, checked like any attempt.
        let mut start = None;
        for &(at, when, first) in &u.starts {
            let mut here = self.sva_cond_at(p, when, at, loc);
            if first > 0 {
                let (counter, width) = ticks.expect("a tick counter is planned for a start that waits");
                let from = self.sva_const(width, first, loc);
                let warm = self.sva_op(NetOp::ULe, vec![from, counter], 1, loc);
                here = self.sva_and(here, warm, loc);
            }
            if let Some((d, _)) = off_now {
                // Dropped when disabled at any tick of the antecedent (this tick is below).
                for back in 1..=at {
                    let was = self.sva_past(d, back, p.clock, loc);
                    let off = self.sva_op(NetOp::LogNot, vec![was], 1, loc);
                    here = self.sva_and(here, off, loc);
                }
            }
            let here = here.unwrap_or_else(|| self.sva_const(1, 1, loc));
            start = Some(match start {
                None => here,
                Some(s) => self.sva_op(NetOp::LogOr, vec![s, here], 1, loc),
            });
        }
        let start = start.expect("an until has a start");
        let start = if u.sticky && !(u.starts.len() == 1 && u.starts[0].0 == 0 && u.starts[0].1 == Cond::True) {
            let aid = StateId(self.states.len() as u32);
            let aprev = self.sva_value(1, false, ValueKind::StateOut(aid), loc);
            let mut aactive = self.sva_op(NetOp::LogOr, vec![start, aprev], 1, loc);
            if let Some((_, off)) = off_now {
                aactive = self.sva_op(NetOp::LogAnd, vec![aactive, off], 1, loc);
            }
            let aname =
                if nth == 0 { format!("{}._sva_always", self.top) } else { format!("{}._sva_always_{nth}", self.top) };
            self.states.push(State {
                id: aid,
                name: aname,
                width: 1,
                signed: false,
                four_state: false,
                clock: Some(p.clock),
                async_reset: dis_rst,
                latch_enable: None,
                model_step: false,
                init: Some(CVal::new(1, false, 0)),
                next: aactive,
                out: aprev,
                loc,
            });
            aactive
        } else {
            start
        };
        let id = StateId(self.states.len() as u32);
        let pending = self.sva_value(1, false, ValueKind::StateOut(id), loc);
        let mut active = self.sva_op(NetOp::LogOr, vec![start, pending], 1, loc);
        if let Some((_, off)) = off_now {
            active = self.sva_op(NetOp::LogAnd, vec![active, off], 1, loc);
        }
        let rel_ended = u.release.map(|rel| {
            let r = self.sva_bool(rel, loc);
            let r = self.sva_two_state(r, loc);
            let ended = self.sva_op(NetOp::LogNot, vec![r], 1, loc);
            (r, ended)
        });
        let next = match rel_ended {
            Some((_, ended)) => self.sva_op(NetOp::LogAnd, vec![active, ended], 1, loc),
            None => active,
        };
        let name = if nth == 0 { format!("{}._sva_until", self.top) } else { format!("{}._sva_until_{nth}", self.top) };
        self.states.push(State {
            id,
            name,
            width: 1,
            signed: false,
            four_state: false,
            clock: Some(p.clock),
            async_reset: dis_rst,
            latch_enable: None,
            model_step: false,
            init: Some(CVal::new(1, false, 0)),
            next,
            out: pending,
            loc,
        });
        let Some(hold) = u.hold else {
            let (_, ended) = rel_ended.expect("s_eventually has a release boolean");
            let off = off_now.map(|(_, off)| off);
            return Monitor::Liveness(self.sva_liveness(p, pending, active, ended, off, nth));
        };
        let hold = self.sva_bool(hold, loc);
        let expr = match (u.with, rel_ended) {
            (true, _) | (_, None) => hold,
            (false, Some((release, _))) => self.sva_op(NetOp::LogOr, vec![hold, release], 1, loc),
        };
        if u.strong {
            let (_, ended) = rel_ended.expect("strong until has a release boolean");
            let off = off_now.map(|(_, off)| off);
            let signal = self.sva_liveness(p, pending, active, ended, off, nth);
            return Monitor::Both(active, expr, signal);
        }
        Monitor::Check(active, expr)
    }

    /// The [`Liveness::signal`] of `s_eventually c`, given its monitor: `pending` (an attempt
    /// is waiting from an earlier tick), `active` (one is waiting or starts at this tick, and
    /// the property is not disabled) and `ended` (`c` does not hold at this tick).
    ///
    /// For an assumption the signal is "nothing is waiting", which has to hold again and
    /// again. For an assertion a counterexample needs one attempt that waits for ever, so the
    /// signal is a watch bit that a free input may set once, at a tick an attempt waits, and
    /// that `c` (or `disable iff`) clears for good: it is true infinitely often exactly when
    /// it is never cleared.
    pub(crate) fn sva_liveness(
        &mut self,
        p: &Plan,
        pending: ValueId,
        active: ValueId,
        ended: ValueId,
        off: Option<ValueId>,
        nth: usize,
    ) -> ValueId {
        let loc = p.loc;
        if p.kind != PropKind::Assert {
            return self.sva_op(NetOp::LogNot, vec![pending], 1, loc);
        }
        let suffix = if nth == 0 { String::new() } else { format!("_{nth}") };
        // The free input that picks the attempt to watch.
        let pick = self.sva_value(1, false, ValueKind::Undriven(self.undriven.len()), loc);
        self.undriven.push(UndrivenSlice {
            signal: format!("{}._sva_pick{suffix}", self.top),
            hi: 0,
            lo: 0,
            value: pick,
            loc,
            free: FreeKind::AnySeq,
        });
        let dis_rst = p.disable.map(|d| {
            let db = self.sva_bool(d, loc);
            let d2 = self.sva_two_state(db, loc);
            let zero = self.sva_const(1, 0, loc);
            AsyncReset { signal: d2, active_high: true, value: zero }
        });
        let state = |nl: &mut Netlist, name: String, async_reset: Option<AsyncReset>| {
            let id = StateId(nl.states.len() as u32);
            let out = nl.sva_value(1, false, ValueKind::StateOut(id), loc);
            nl.states.push(State {
                id,
                name,
                width: 1,
                signed: false,
                four_state: false,
                clock: Some(p.clock),
                async_reset,
                latch_enable: None,
                model_step: false,
                init: Some(CVal::new(1, false, 0)),
                next: out,
                out,
                loc,
            });
            (id, out)
        };
        // `_sva_picked` stays sticky across `disable iff` (`async_reset: None`).
        let (used_id, used) = state(self, format!("{}._sva_picked{suffix}", self.top), None);
        let (watch_id, watch) = state(self, format!("{}._sva_watch{suffix}", self.top), dis_rst);
        // Taken now: picked, an attempt waits, it is not met at this tick, and none was taken.
        let waiting = self.sva_op(NetOp::LogAnd, vec![active, ended], 1, loc);
        let fresh = self.sva_op(NetOp::LogNot, vec![used], 1, loc);
        let take = self.sva_op(NetOp::LogAnd, vec![pick, waiting], 1, loc);
        let take = self.sva_op(NetOp::LogAnd, vec![take, fresh], 1, loc);
        let used_next = self.sva_op(NetOp::LogOr, vec![used, take], 1, loc);
        let on = self.sva_op(NetOp::LogOr, vec![watch, take], 1, loc);
        let mut watch_next = self.sva_op(NetOp::LogAnd, vec![on, ended], 1, loc);
        if let Some(off) = off {
            watch_next = self.sva_op(NetOp::LogAnd, vec![watch_next, off], 1, loc);
        }
        self.states[used_id.0 as usize].next = used_next;
        self.states[watch_id.0 as usize].next = watch_next;
        watch
    }

    /// A tick counter on `clock` that starts at 0 and stops at `max`.
    fn sva_tick_counter(&mut self, clock: ClockSpec, max: u32, nth: usize, loc: Loc) -> (ValueId, u32) {
        let width = (32 - max.leading_zeros()).max(1);
        let id = StateId(self.states.len() as u32);
        let out = self.sva_value(width, false, ValueKind::StateOut(id), loc);
        let top = self.sva_const(width, max, loc);
        let below = self.sva_op(NetOp::ULt, vec![out, top], 1, loc);
        let step = if width == 1 { below } else { self.sva_op(NetOp::ZeroExt { width }, vec![below], width, loc) };
        let next = self.sva_op(NetOp::Add, vec![out, step], width, loc);
        let name = if nth == 0 { format!("{}._sva_tick", self.top) } else { format!("{}._sva_tick_{nth}", self.top) };
        self.states.push(State {
            id,
            name,
            width,
            signed: false,
            four_state: false,
            clock: Some(clock),
            async_reset: None,
            latch_enable: None,
            model_step: false,
            init: Some(CVal::new(width, false, 0)),
            next,
            out,
            loc,
        });
        (out, width)
    }

    /// Compiles every property of [`Self::properties`] that is in the bounded subset into
    /// a [`Check`] (see the [module documentation](crate::sva) for the subset and the exact
    /// meaning), and returns what happened to each, in the order of [`Self::properties`].
    /// [`Self::property_checks`] records the same result.
    ///
    /// A property that is already compiled keeps its check. Properties stay in
    /// [`Self::properties`] either way. Calling this may re-index [`Self::values`].
    pub fn compile_properties(&mut self, opts: &PropertyOptions) -> Vec<PropertyOutcome> {
        if self.property_checks.len() != self.properties.len() {
            self.property_checks.resize(self.properties.len(), None);
        }
        if self.property_liveness.len() != self.properties.len() {
            self.property_liveness.resize(self.properties.len(), None);
        }
        let mut outcomes: Vec<Option<PropertyOutcome>> = vec![None; self.properties.len()];
        let mut plans = Vec::new();
        let mut planned = Vec::new();
        let mut multiclock_compiled = false;
        let mut memo = Lookback { memo: vec![None; self.values.len()], open: vec![false; self.values.len()] };
        for (i, outcome_slot) in outcomes.iter_mut().enumerate() {
            if let Some(check) = self.property_checks[i] {
                *outcome_slot = Some(PropertyOutcome::Compiled { check, liveness: self.property_liveness[i] });
                continue;
            }
            if let Some(index) = self.property_liveness[i] {
                *outcome_slot = Some(PropertyOutcome::Liveness { index });
                continue;
            }
            let reached = self.property_enables.get(i).copied().flatten();
            if crate::sva_multiclk::prop_is_multiclock(&self.properties[i]) {
                let prop = self.properties[i].clone();
                let name = self.property_names.get(i).cloned().or_else(|| prop.label.clone());
                let leaves = self.prop_expr_values.clone();
                let clocked_leaves = self.prop_expr_values_clocked.clone();
                let req = crate::sva_multiclk::MulticlkCompileReq {
                    prop: &prop,
                    name,
                    reached,
                    leaves: &leaves,
                    clocked_leaves: &clocked_leaves,
                    opts,
                };
                match crate::sva_multiclk::compile_multiclock_property(self, &req, &mut memo) {
                    Ok(made) => {
                        multiclock_compiled = true;
                        memo.memo.resize(self.values.len(), None);
                        memo.open.resize(self.values.len(), false);
                        *outcome_slot = Some(match made {
                            Compiled::Check(check) => {
                                self.property_checks[i] = Some(check);
                                PropertyOutcome::Compiled { check, liveness: None }
                            }
                            Compiled::Liveness(index) => {
                                self.property_liveness[i] = Some(index);
                                PropertyOutcome::Liveness { index }
                            }
                            Compiled::CheckAndLiveness(check, index) => {
                                self.property_checks[i] = Some(check);
                                self.property_liveness[i] = Some(index);
                                PropertyOutcome::Compiled { check, liveness: Some(index) }
                            }
                        });
                    }
                    Err(why) => *outcome_slot = Some(PropertyOutcome::Unsupported(why)),
                }
                continue;
            }
            let planned_res = match self.plan(&self.properties[i], &self.prop_expr_values, reached, opts, &mut memo) {
                Ok(p) => Ok(p),
                Err(why) if why == "`always` with no upper bound" => {
                    let prop = self.properties[i].clone();
                    let leaves = self.prop_expr_values.clone();
                    self.plan_compound_always(&prop, &leaves, reached, opts, &mut memo)
                }
                Err(why) => Err(why),
            };
            match planned_res {
                Ok(p) => {
                    let name = self.property_names.get(i).cloned().or_else(|| self.properties[i].label.clone());
                    plans.push((p, name));
                    planned.push(i);
                }
                Err(why) => *outcome_slot = Some(PropertyOutcome::Unsupported(why)),
            }
        }
        // The related covers ride after the properties' own plans: `zip` below stops at the
        // properties, and their checks are found by name.
        let related = related_covers(&plans, opts);
        plans.extend(related);
        let plans_empty = plans.is_empty();
        for (i, made) in planned.into_iter().zip(self.emit(&plans)) {
            outcomes[i] = Some(match made {
                Compiled::Check(check) => {
                    self.property_checks[i] = Some(check);
                    PropertyOutcome::Compiled { check, liveness: None }
                }
                Compiled::Liveness(index) => {
                    self.property_liveness[i] = Some(index);
                    PropertyOutcome::Liveness { index }
                }
                Compiled::CheckAndLiveness(check, index) => {
                    self.property_checks[i] = Some(check);
                    self.property_liveness[i] = Some(index);
                    PropertyOutcome::Compiled { check, liveness: Some(index) }
                }
            });
        }
        if multiclock_compiled && plans_empty {
            self.toposort();
        }
        self.emit_immediate_related_covers(opts);
        outcomes.into_iter().map(|o| o.expect("every property has an outcome")).collect()
    }

    fn emit_immediate_related_covers(&mut self, opts: &PropertyOptions) {
        if !opts.precondition_covers && !opts.witness_covers {
            return;
        }
        let existing: sv_semantic::fx::FxSet<String> = self.checks.iter().filter_map(|c| c.label.clone()).collect();
        let candidates: Vec<(String, ValueId, ValueId, Option<ClockSpec>, Loc)> = self
            .checks
            .iter()
            .filter_map(|c| {
                if !c.immediate || c.kind != CheckKind::Assert {
                    return None;
                }
                let name = c.label.as_ref()?;
                if name.contains(':') {
                    return None;
                }
                let en_is_const_one = matches!(
                    &self.values[c.enable.0 as usize].kind,
                    ValueKind::Const(cv) if cv.known() && cv.is_true()
                );
                let expr_is_const_zero = matches!(
                    &self.values[c.expr.0 as usize].kind,
                    ValueKind::Const(cv) if cv.known() && !cv.is_true()
                );
                if en_is_const_one || expr_is_const_zero {
                    return None;
                }
                Some((name.clone(), c.enable, c.expr, c.clock, c.loc))
            })
            .collect();
        if candidates.is_empty() {
            return;
        }
        let mut added = false;
        for (name, enable, expr, clock, loc) in candidates {
            if opts.precondition_covers {
                let pre = format!("{name}:precondition");
                if !existing.contains(&pre) {
                    let one = self.sva_const(1, 1, loc);
                    let en_bool = self.sva_bool(enable, loc);
                    added = true;
                    self.checks.push(Check {
                        kind: CheckKind::Cover,
                        label: Some(pre),
                        immediate: true,
                        enable: one,
                        expr: en_bool,
                        clock,
                        loc,
                    });
                }
            }
            if opts.witness_covers {
                let wit = format!("{name}:witness");
                if !existing.contains(&wit) {
                    let one = self.sva_const(1, 1, loc);
                    let en_bool = self.sva_bool(enable, loc);
                    let ex_bool = self.sva_bool(expr, loc);
                    let hit = self.sva_op(NetOp::LogAnd, vec![en_bool, ex_bool], 1, loc);
                    added = true;
                    self.checks.push(Check {
                        kind: CheckKind::Cover,
                        label: Some(wit),
                        immediate: true,
                        enable: one,
                        expr: hit,
                        clock,
                        loc,
                    });
                }
            }
        }
        if added {
            self.toposort();
        }
    }

    /// Compiles properties that are not part of the design: each bound from text in a scope
    /// of `design` (as `Compilation::bind_property_in_scope` of the `svlang` crate does),
    /// with the arena its expressions live in and the name its check gets. The meaning is
    /// that of [`Self::compile_properties`], and each property's own kind decides whether
    /// its check is an assertion, an assumption or a cover.
    ///
    /// Returns, in order, the check or liveness obligation made for each property, or why
    /// there is none: an expression that does not lower, or an operator outside the bounded
    /// subset. Calling this may re-index [`Self::values`].
    pub fn compile_external_properties(
        &mut self,
        design: &ElaboratedDesign,
        properties: &[ExternalProperty<'_>],
        opts: &PropertyOptions,
    ) -> Vec<Result<Compiled, String>> {
        self.compile_external_properties_with_trees(&[], design, properties, opts)
    }

    /// Like [`Self::compile_external_properties`], additionally passing the parsed CST `trees`
    /// so external properties can inline pure RTL package and module functions.
    pub fn compile_external_properties_with_trees(
        &mut self,
        trees: &[sv_syntax::Tree],
        design: &ElaboratedDesign,
        properties: &[ExternalProperty<'_>],
        opts: &PropertyOptions,
    ) -> Vec<Result<Compiled, String>> {
        // Lowering one property's expressions may re-index the values, so the expressions
        // already lowered ride at the end of `prop_expr_values`, which is kept in step.
        let base = self.prop_expr_values.len();
        let base_clocked = self.prop_expr_values_clocked.len();
        let mut owned_ext: Vec<
            Option<(ExprArena, sv_semantic::BoundProperty, Option<crate::sva_locals::StatefulLocalPlan>)>,
        > = vec![None; properties.len()];
        for (i, x) in properties.iter().enumerate() {
            if !x.property.sva_locals.is_empty() {
                let mut a = x.arena.clone();
                let mut p = x.property.clone();
                let stateful = match crate::sva_locals::desugar_property_locals(&mut a, &mut p) {
                    crate::sva_locals::LocalDesugar::Desugared | crate::sva_locals::LocalDesugar::Unsupported => None,
                    crate::sva_locals::LocalDesugar::Prophecy(prophecy) => {
                        // Re-attach prophecy vars to `sva_locals` so `lower_external_property_with_plan`
                        // allocates their constant state registers on `self`!
                        p.sva_locals = prophecy.into_iter().map(|(id, ty)| (id, ty, None)).collect();
                        None
                    }
                    crate::sva_locals::LocalDesugar::Stateful(plan) => Some(plan),
                };
                owned_ext[i] = Some((a, p, stateful));
            }
        }
        struct LoweredExt {
            at: usize,
            exprs: Vec<ExprId>,
            clk_at: usize,
            clk_len: usize,
        }
        let mut lowered: Vec<Result<LoweredExt, String>> = Vec::new();
        for (i, x) in properties.iter().enumerate() {
            let (ar, pr, plan) = match &owned_ext[i] {
                Some((a, p, pl)) => (a, p, pl.as_ref()),
                None => (x.arena, x.property, None),
            };
            lowered.push(
                match crate::lower::lower_external_property_with_plan(
                    self,
                    trees,
                    design,
                    ar,
                    pr,
                    plan,
                    false,
                    opts.effective_isunknown_mode(),
                ) {
                    Ok((pairs, clocked_pairs)) => {
                        let at = self.prop_expr_values.len();
                        self.prop_expr_values.extend(pairs.iter().map(|&(_, v)| Some(v)));
                        let clk_at = self.prop_expr_values_clocked.len();
                        let clk_len = clocked_pairs.len();
                        self.prop_expr_values_clocked.extend(clocked_pairs);
                        Ok(LoweredExt { at, exprs: pairs.into_iter().map(|(e, _)| e).collect(), clk_at, clk_len })
                    }
                    Err(diags) => Err(diags.iter().map(|d| d.message.clone()).collect::<Vec<_>>().join("; ")),
                },
            );
        }
        let mut memo = Lookback { memo: vec![None; self.values.len()], open: vec![false; self.values.len()] };
        let mut results: Vec<Option<Result<Compiled, String>>> = vec![None; properties.len()];
        let mut plans = Vec::new();
        let mut planned = Vec::new();
        let mut multiclock_compiled = false;
        for (i, (x, low)) in properties.iter().zip(&lowered).enumerate() {
            let LoweredExt { at, exprs, clk_at, clk_len } = match low {
                Ok(l) => l,
                Err(why) => {
                    results[i] = Some(Err(why.clone()));
                    continue;
                }
            };
            let (ar, pr) = match &owned_ext[i] {
                Some((a, p, _)) => (a, p),
                None => (x.arena, x.property),
            };
            let mut leaves = vec![None; ar.exprs.len()];
            for (k, e) in exprs.iter().enumerate() {
                leaves[e.0 as usize] = self.prop_expr_values[at + k];
            }
            if crate::sva_multiclk::prop_is_multiclock(pr) {
                let clocked_leaves = self.prop_expr_values_clocked[*clk_at..(*clk_at + *clk_len)].to_vec();
                let req = crate::sva_multiclk::MulticlkCompileReq {
                    prop: pr,
                    name: Some(x.name.clone()),
                    reached: None,
                    leaves: &leaves,
                    clocked_leaves: &clocked_leaves,
                    opts,
                };
                let res = crate::sva_multiclk::compile_multiclock_property(self, &req, &mut memo);
                if res.is_ok() {
                    multiclock_compiled = true;
                    memo.memo.resize(self.values.len(), None);
                    memo.open.resize(self.values.len(), false);
                }
                results[i] = Some(res);
                continue;
            }
            let planned_res = match self.plan(pr, &leaves, None, opts, &mut memo) {
                Ok(p) => Ok(p),
                Err(why) if why == "`always` with no upper bound" => {
                    self.plan_compound_always(pr, &leaves, None, opts, &mut memo)
                }
                Err(why) => Err(why),
            };
            match planned_res {
                Ok(p) => {
                    plans.push((p, Some(x.name.clone())));
                    planned.push(i);
                }
                Err(why) => results[i] = Some(Err(why)),
            }
        }
        self.prop_expr_values.truncate(base);
        self.prop_expr_values_clocked.truncate(base_clocked);
        let related = related_covers(&plans, opts);
        plans.extend(related);
        let plans_empty = plans.is_empty();
        for (i, made) in planned.into_iter().zip(self.emit(&plans)) {
            results[i] = Some(Ok(made));
        }
        if multiclock_compiled && plans_empty {
            self.toposort();
        }
        results.into_iter().map(|r| r.expect("every property has a result")).collect()
    }

    /// Decomposes `[ant |-> | ant |=>] always [m:$] <compound_prop>` into a sticky 1-bit
    /// trigger monitor feeding `reached` on `<compound_prop>`.
    fn plan_compound_always(
        &mut self,
        prop: &BoundProperty,
        leaves: &[Option<ValueId>],
        reached: Option<ValueId>,
        opts: &PropertyOptions,
        memo: &mut Lookback,
    ) -> Result<Plan, String> {
        if prop.kind == PropKind::Cover {
            return Err("a cover of `always` with no upper bound".into());
        }
        let (ant, mut cur): (Option<(&SeqExpr, bool)>, &PropExpr) = match &prop.expr {
            PropExpr::OverlappedImplication { lhs, rhs } if is_unbounded_always(rhs) => {
                (Some((lhs, true)), rhs.as_ref())
            }
            PropExpr::NonOverlappedImplication { lhs, rhs } if is_unbounded_always(rhs) => {
                (Some((lhs, false)), rhs.as_ref())
            }
            p if is_unbounded_always(p) => (None, p),
            _ => return Err("`always` with no upper bound".into()),
        };
        let mut shift = 0u32;
        while let PropExpr::Always { range, prop: inner, .. } = cur {
            if range.max != CycleBound::Unbounded {
                break;
            }
            shift = shift.saturating_add(range.min);
            if shift > MAX_PROPERTY_SPAN {
                return Err(too_long());
            }
            cur = inner.as_ref();
        }
        let mut inner_prop = prop.clone();
        inner_prop.expr = cur.clone();
        if ant.is_none() && shift == 0 && reached.is_none() {
            return match self.plan(&inner_prop, leaves, None, opts, memo) {
                Ok(p) => Ok(p),
                Err(why) if why == "`always` with no upper bound" => {
                    self.plan_compound_always(&inner_prop, leaves, None, opts, memo)
                }
                Err(why) => Err(why),
            };
        }
        let active_val =
            crate::sva_nfa::emit_sticky_always_trigger(self, prop, ant, shift, leaves, reached, opts, memo)?;
        memo.memo.resize(self.values.len(), None);
        memo.open.resize(self.values.len(), false);
        match self.plan(&inner_prop, leaves, Some(active_val), opts, memo) {
            Ok(p) => Ok(p),
            Err(why) if why == "`always` with no upper bound" => {
                self.plan_compound_always(&inner_prop, leaves, Some(active_val), opts, memo)
            }
            Err(why) => Err(why),
        }
    }

    /// Writes the check of each plan, under the name beside it, and returns their indices
    /// in [`Self::checks`].
    fn emit(&mut self, plans: &[(Plan, Option<String>)]) -> Vec<Compiled> {
        // One tick counter per clock, as wide as its latest first check needs.
        let mut counters: Vec<TickCounter> = Vec::new();
        for (p, _) in plans.iter().filter(|(p, _)| p.warm > 0) {
            match counters.iter_mut().find(|c| c.0 == p.clock) {
                Some(c) => c.1 = c.1.max(p.warm),
                None => counters.push((p.clock, p.warm, None)),
            }
        }
        let mut made = Vec::with_capacity(plans.len());
        let mut untils = self.states.iter().filter(|s| s.name.contains("._sva_until")).count();
        let mut nfas = self
            .states
            .iter()
            .filter_map(|s| s.name.split_once("._sva_nfa"))
            .map(|(_, rest)| {
                rest.strip_prefix('_')
                    .and_then(|r| r.split('_').next())
                    .and_then(|d| d.parse::<usize>().ok())
                    .map_or(1, |idx| idx + 1)
            })
            .max()
            .unwrap_or(0);
        for (p, name) in plans {
            let (kind, loc) = (p.kind, p.loc);
            if let Some(auto) = &p.automaton {
                let mut ticks = None;
                if p.warm > 0 {
                    let nth = counters.iter().position(|c| c.0 == p.clock).expect("counter planned above");
                    ticks = Some(match counters[nth].2 {
                        Some(made) => made,
                        None => {
                            let made = self.sva_tick_counter(p.clock, counters[nth].1, nth, loc);
                            counters[nth].2 = Some(made);
                            made
                        }
                    });
                }
                let (monitor, check_kind) = crate::sva_nfa::emit_automaton(self, p, auto, ticks, nfas);
                nfas += 1;
                let live = |nl: &mut Netlist, signal: ValueId| {
                    nl.liveness.push(Liveness {
                        label: name.clone(),
                        assume: kind != PropKind::Assert,
                        signal,
                        clock: p.clock,
                        raw_step: false,
                        loc,
                    });
                    nl.liveness.len() - 1
                };
                let (enable, expr) = match monitor {
                    Monitor::Check(enable, expr) => {
                        made.push(Compiled::Check(self.checks.len()));
                        (enable, expr)
                    }
                    Monitor::Liveness(signal) => {
                        let index = live(self, signal);
                        made.push(Compiled::Liveness(index));
                        continue;
                    }
                    Monitor::Both(enable, expr, signal) => {
                        let index = live(self, signal);
                        made.push(Compiled::CheckAndLiveness(self.checks.len(), index));
                        (enable, expr)
                    }
                };
                self.checks.push(Check {
                    kind: check_kind,
                    label: name.clone(),
                    immediate: false,
                    enable,
                    expr,
                    clock: Some(p.clock),
                    loc,
                });
                continue;
            }
            if let Some(u) = &p.until {
                let mut ticks = None;
                if p.warm > 0 {
                    let nth = counters.iter().position(|c| c.0 == p.clock).expect("counter planned above");
                    ticks = Some(match counters[nth].2 {
                        Some(made) => made,
                        None => {
                            let made = self.sva_tick_counter(p.clock, counters[nth].1, nth, loc);
                            counters[nth].2 = Some(made);
                            made
                        }
                    });
                }
                let monitor = self.sva_until(p, u, ticks, untils);
                untils += 1;
                let live = |nl: &mut Netlist, signal: ValueId| {
                    nl.liveness.push(Liveness {
                        label: name.clone(),
                        assume: kind != PropKind::Assert,
                        signal,
                        clock: p.clock,
                        raw_step: false,
                        loc,
                    });
                    nl.liveness.len() - 1
                };
                let (enable, expr) = match monitor {
                    Monitor::Check(enable, expr) => {
                        made.push(Compiled::Check(self.checks.len()));
                        (enable, expr)
                    }
                    Monitor::Liveness(signal) => {
                        let index = live(self, signal);
                        made.push(Compiled::Liveness(index));
                        continue;
                    }
                    Monitor::Both(enable, expr, signal) => {
                        let index = live(self, signal);
                        made.push(Compiled::CheckAndLiveness(self.checks.len(), index));
                        (enable, expr)
                    }
                };
                self.checks.push(Check {
                    kind: if kind == PropKind::Assert { CheckKind::Assert } else { CheckKind::Assume },
                    label: name.clone(),
                    immediate: false,
                    enable,
                    expr,
                    clock: Some(p.clock),
                    loc,
                });
                continue;
            }
            let mut guard = None;
            if p.warm > 0 {
                let nth = counters.iter().position(|c| c.0 == p.clock).expect("counter planned above");
                let (ticks, width) = match counters[nth].2 {
                    Some(made) => made,
                    None => {
                        let made = self.sva_tick_counter(p.clock, counters[nth].1, nth, loc);
                        counters[nth].2 = Some(made);
                        made
                    }
                };
                let first = self.sva_const(width, p.warm, loc);
                guard = Some(self.sva_op(NetOp::ULe, vec![first, ticks], 1, loc));
            }
            if let Some(d) = p.disable {
                let db = self.sva_bool(d, loc);
                let d2 = self.sva_two_state(db, loc);
                for back in 0..=p.span {
                    let was = self.sva_past(d2, back, p.clock, loc);
                    let off = self.sva_op(NetOp::LogNot, vec![was], 1, loc);
                    guard = self.sva_and(guard, off, loc);
                }
            }
            let (enable, expr) = self.sva_conds(p, loc);
            let enable = match (guard, enable) {
                (Some(g), Some(e)) => self.sva_and(Some(g), e, loc),
                (g, e) => g.or(e),
            };
            let kind = match kind {
                PropKind::Cover => CheckKind::Cover,
                PropKind::Assert => CheckKind::Assert,
                PropKind::Assume | PropKind::Restrict => CheckKind::Assume,
            };
            let one = |nl: &mut Netlist, v: Option<ValueId>| v.unwrap_or_else(|| nl.sva_const(1, 1, loc));
            let enable = one(self, enable);
            let expr = one(self, expr);
            made.push(Compiled::Check(self.checks.len()));
            self.checks.push(Check {
                kind,
                label: name.clone(),
                immediate: false,
                enable,
                expr,
                clock: Some(p.clock),
                loc,
            });
        }
        if !plans.is_empty() {
            self.toposort();
        }
        made
    }
}
