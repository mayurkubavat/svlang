//! A svlang [`Netlist`] lowered to an and-inverter graph (AIG) in
//! [AIGER](https://fmv.jku.at/aiger/) 1.9 format for bit-level model checking
//! and logic synthesis.
//!
//! # Architecture & Dataflow
//!
//! ```text
//! sv_netlist::Netlist
//!        │  sv_btor2::write (word-level transition system)
//!        ▼
//! Btor2 text ──► parse::parse ──► model::Model
//!                                      │  blast::from_btor2 + words::*
//!                                      ▼
//!                                  Aig (strashed AND/inverter DAG + latches)
//!                                      │  aiger::{write_binary, write_ascii}
//!                                      ▼
//!                                 .aig / .aag
//! ```
//!
//! # Invariants
//!
//! - Literals use AIGER encoding: `2 * var + negated`. Variable `0` is constant
//!   false, so literal [`FALSE`] (`0`) is false and [`TRUE`] (`1`) is true.
//! - Every [`Node::And`] references strictly smaller variable indices, so node
//!   indices are naturally topologically ordered.
//! - [`Aig::and`] performs structural hashing and two-level simplification;
//!   readers that preserve external numbering insert raw AND nodes internally.
//! - Memories must be expanded into registers first
//!   ([`LowerConfig::blast_memories_up_to`](sv_netlist::LowerConfig::blast_memories_up_to));
//!   any construct that cannot be represented exactly returns [`Error`].
//!
//! ```
//! use sv_netlist::{lower_trees, LowerConfig};
//!
//! let tree = sv_syntax::parse_source(
//!     "module cnt (input logic clk, rst, output logic [3:0] q);\n\
//!        always_ff @(posedge clk) if (rst) q <= 4'd0; else if (q != 4'd9) q <= q + 4'd1;\n\
//!        always @(posedge clk) in_range: assert (rst || q <= 4'd9);\n\
//!      endmodule\n",
//!     "cnt.sv",
//!     Default::default(),
//! );
//! let netlist = lower_trees(&[tree], &[], &[], &LowerConfig::default()).unwrap_netlist();
//! let model = sv_aiger::lower(&netlist, &sv_aiger::Options::default()).unwrap();
//! assert_eq!(model.aig.bads.len(), 1);
//! let binary: Vec<u8> = model.aig.to_binary(); // counter.aig
//! let ascii: String = model.aig.to_ascii(); // counter.aag
//! assert!(ascii.starts_with("aag "));
//! # let _ = binary;
//! ```

#![warn(missing_docs)]

pub mod aiger;
mod blast;
mod err;
mod model;
mod parse;
mod words;

pub use aiger::lower_expr_inits;
pub use err::Error;

use sv_netlist::Netlist;

/// How to model the design: the options of the Btor2 writer, which this crate goes
/// through ([`Options::covers`], [`Options::both_edges`], [`Options::clocks`],
/// [`Options::name_prefix`]). The trace section is not used.
pub use sv_btor2::{Clock, Options};

/// The bit-level model, and notes for the log.
#[derive(Debug, Clone)]
pub struct Model {
    /// The and-inverter graph: write it with [`Aig::to_binary`] or [`Aig::to_ascii`].
    pub aig: Aig,
    /// What was left out or is worth telling the user (see `sv_btor2::Model::notes`).
    pub notes: Vec<String>,
}

/// Lowers `nl` to an and-inverter graph.
///
/// # Errors
///
/// [`Error`] when the netlist cannot be modelled exactly: more than one clock, a latch that depends on itself,
/// a concurrent assumption, a memory that was not expanded, or a register whose initial
/// value is not a constant.
pub fn lower(nl: &Netlist, options: &Options) -> Result<Model, Error> {
    let mut o = options.clone();
    o.trace_outputs = false;
    let m = sv_btor2::write(nl, &o).map_err(|e| Error(e.to_string()))?;
    let aig = from_btor2(&m.btor2)?;
    Ok(Model { aig, notes: m.notes })
}

/// Bit-blasts Btor2 text (bit-vectors only, no arrays) into an AIG.
///
/// # Errors
///
/// [`Error`] when the text is not well-formed Btor2, uses arrays, or has a state whose
/// initial value is not a constant (AIGER cannot express it).
pub fn from_btor2(text: &str) -> Result<Aig, Error> {
    let parsed = parse::parse(text).map_err(|e| Error(e.to_string()))?;
    let aig = blast::from_btor2(&parsed)?;
    if let Some(l) = aig.latches.iter().find(|l| matches!(l.init, Init::Expr(_))) {
        let name = aig.names.get(&var(l.lit)).cloned().unwrap_or_else(|| format!("latch {}", l.lit));
        return Err(Error(format!("the initial value of {name} is not a constant, which AIGER cannot express")));
    }
    Ok(aig)
}

use std::collections::HashMap;
use std::hash::BuildHasherDefault;

/// An AIGER literal encoded as `2 * var + negated`.
pub type Lit = u32;
/// The constant-false literal (`var = 0`, unnegated).
pub const FALSE: Lit = 0;
/// The constant-true literal (`var = 0`, negated).
pub const TRUE: Lit = 1;

/// Returns the variable index (`l >> 1`) of an AIGER literal.
#[inline]
pub fn var(l: Lit) -> u32 {
    l >> 1
}

/// Returns the logical complement (`l ^ 1`) of an AIGER literal.
#[inline]
pub fn neg(l: Lit) -> Lit {
    l ^ 1
}

/// Returns `true` if the literal is complemented (odd).
#[inline]
pub fn is_neg(l: Lit) -> bool {
    l & 1 == 1
}

/// A node in an [`Aig`], indexed by its variable number (`lit >> 1`).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Node {
    /// Constant false (always variable `0`).
    Const,
    /// A primary input bit.
    Input,
    /// A state-holding latch bit.
    Latch,
    /// A two-input AND gate over two smaller-variable literals.
    And(Lit, Lit),
}

/// A latch's value in the first frame.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Init {
    /// Initialized to `0` (`false`).
    Zero,
    /// Initialized to `1` (`true`).
    One,
    /// Any value (AIGER 1.9 uninitialized latch).
    Free,
    /// The value of a combinational literal in frame 0 (Btor2 `init` with a
    /// non-constant value); not expressible in AIGER.
    Expr(Lit),
}

/// Sequential state element in an [`Aig`].
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Latch {
    /// The latch's own (positive) literal.
    pub lit: Lit,
    /// Literal driving the latch's value in the next frame.
    pub next: Lit,
    /// Initial value of the latch in frame 0.
    pub init: Init,
}

/// One rewrite step of [`Aig::and`]'s two-level rules.
enum Step {
    Done(Lit),
    Again(Lit, Lit),
}

/// Deterministic hashing (fixed keys), so runs are reproducible.
type Fixed = BuildHasherDefault<std::collections::hash_map::DefaultHasher>;

/// A structurally hashed and-inverter graph with sequential latches and
/// safety/liveness properties.
#[derive(Debug, Clone, Default)]
pub struct Aig {
    /// All nodes indexed by variable number; `nodes[0]` is always [`Node::Const`].
    pub nodes: Vec<Node>,
    /// Positive literals of all primary inputs in declaration order.
    pub inputs: Vec<Lit>,
    /// All sequential latches with their next-state and initial values.
    pub latches: Vec<Latch>,
    /// Bad-state (safety violation) literals.
    pub bads: Vec<Lit>,
    /// The label of each entry of `bads` (empty when it has none), written as `b<k>` symbols.
    pub bad_names: Vec<String>,
    /// Invariant constraint literals that must hold at every frame.
    pub constraints: Vec<Lit>,
    /// Liveness obligations (AIGER justice properties): each is a set of literals, and a
    /// trace on which every literal of one set is true infinitely often is a counterexample.
    pub justice: Vec<Vec<Lit>>,
    /// The name of each entry of `justice` (empty when it has none), written as `j<k>` symbols.
    pub justice_names: Vec<String>,
    /// Fairness constraints: only traces on which each is true infinitely often count.
    pub fairness: Vec<Lit>,
    /// Names for inputs and latches, by variable (when known).
    pub names: HashMap<u32, String, Fixed>,
    /// Named Btor2 `output` lines (bits LSB first), kept only so a trace
    /// replay can show combinational nets; engines and preprocessing
    /// ignore them.
    pub outputs: Vec<(String, Vec<Lit>)>,
    strash: HashMap<(Lit, Lit), Lit, Fixed>,
}

impl Aig {
    /// Creates an empty AIG containing only constant-false variable `0`.
    pub fn new() -> Self {
        Aig { nodes: vec![Node::Const], ..Default::default() }
    }

    /// Returns the total number of variables (including constant `0`).
    pub fn num_vars(&self) -> u32 {
        self.nodes.len() as u32
    }

    /// Returns the count of [`Node::And`] gates in the graph.
    pub fn num_ands(&self) -> usize {
        self.nodes.iter().filter(|n| matches!(n, Node::And(..))).count()
    }

    /// Allocates a new primary input and returns its positive literal.
    pub fn input(&mut self) -> Lit {
        let l = 2 * self.num_vars();
        self.nodes.push(Node::Input);
        self.inputs.push(l);
        l
    }

    /// Allocates a new latch with initial value `init`; set its next state with [`Aig::set_next`].
    pub fn latch(&mut self, init: Init) -> Lit {
        let l = 2 * self.num_vars();
        self.nodes.push(Node::Latch);
        self.latches.push(Latch { lit: l, next: FALSE, init });
        l
    }

    /// Sets the next-state literal for an existing latch.
    ///
    /// # Panics
    ///
    /// Panics if `latch` is not a latch literal allocated by [`Aig::latch`].
    pub fn set_next(&mut self, latch: Lit, next: Lit) {
        let l = self.latches.iter_mut().find(|x| x.lit == latch).expect("not a latch");
        l.next = next;
    }

    /// Builds `a & b` with constant folding, two-level simplification, and structural hashing.
    pub fn and(&mut self, mut a: Lit, mut b: Lit) -> Lit {
        loop {
            if a == FALSE || b == FALSE || a == neg(b) {
                return FALSE;
            }
            if a == TRUE || a == b {
                return b;
            }
            if b == TRUE {
                return a;
            }
            // Two-level simplification rules, with `o` one fanin and
            // `i = (x & y)` or `!(x & y)` the other:
            //   o & (o & y) = (o & y)      o & !(o & y) = o & !y
            //   o & (!o & y) = 0           o & !(!o & y) = o
            match self.two_level(a, b).or_else(|| self.two_level(b, a)) {
                Some(Step::Done(l)) => return l,
                Some(Step::Again(x, y)) => (a, b) = (x, y),
                None => break,
            }
        }
        let key = if a < b { (a, b) } else { (b, a) };
        if let Some(&l) = self.strash.get(&key) {
            return l;
        }
        let l = 2 * self.num_vars();
        self.nodes.push(Node::And(key.0, key.1));
        self.strash.insert(key, l);
        l
    }

    fn two_level(&self, o: Lit, i: Lit) -> Option<Step> {
        let Node::And(x, y) = self.nodes[var(i) as usize] else {
            return None;
        };
        let positive = !is_neg(i);
        if x == o || y == o {
            let other = if x == o { y } else { x };
            return Some(if positive { Step::Done(i) } else { Step::Again(o, neg(other)) });
        }
        if x == neg(o) || y == neg(o) {
            return Some(Step::Done(if positive { FALSE } else { o }));
        }
        None
    }

    /// Add an AND node exactly as given (readers that must keep variable
    /// numbering); still recorded for structural hashing.
    pub(crate) fn raw_and(&mut self, a: Lit, b: Lit) -> Lit {
        let l = 2 * self.num_vars();
        self.nodes.push(Node::And(a, b));
        self.strash.entry(if a < b { (a, b) } else { (b, a) }).or_insert(l);
        l
    }

    /// Builds `a | b` via De Morgan's law.
    pub fn or(&mut self, a: Lit, b: Lit) -> Lit {
        neg(self.and(neg(a), neg(b)))
    }

    /// Builds `a ^ b` with constant and identity folding.
    pub fn xor(&mut self, a: Lit, b: Lit) -> Lit {
        if a == FALSE {
            return b;
        }
        if b == FALSE {
            return a;
        }
        if a == TRUE {
            return neg(b);
        }
        if b == TRUE {
            return neg(a);
        }
        if a == b {
            return FALSE;
        }
        if a == neg(b) {
            return TRUE;
        }
        let x = self.and(a, neg(b));
        let y = self.and(neg(a), b);
        self.or(x, y)
    }

    /// Builds if-then-else `c ? a : b` with constant and equal-branch folding.
    pub fn ite(&mut self, c: Lit, a: Lit, b: Lit) -> Lit {
        if c == TRUE || a == b {
            return a;
        }
        if c == FALSE {
            return b;
        }
        let x = self.and(c, a);
        let y = self.and(neg(c), b);
        self.or(x, y)
    }

    /// Returns the conjunction of all literals in `ls` (`TRUE` when empty).
    pub fn and_all(&mut self, ls: &[Lit]) -> Lit {
        ls.iter().fold(TRUE, |acc, &l| self.and(acc, l))
    }

    /// Returns the disjunction of all literals in `ls` (`FALSE` when empty).
    pub fn or_all(&mut self, ls: &[Lit]) -> Lit {
        ls.iter().fold(FALSE, |acc, &l| self.or(acc, l))
    }

    /// Returns `true` if `l`'s variable is a [`Node::Latch`].
    pub fn is_latch(&self, l: Lit) -> bool {
        matches!(self.nodes.get(var(l) as usize), Some(Node::Latch))
    }

    /// Serializes this AIG in binary AIGER 1.9 format (`.aig`).
    pub fn to_binary(&self) -> Vec<u8> {
        aiger::write_binary(self)
    }

    /// Serializes this AIG in ASCII AIGER 1.9 format (`.aag`).
    pub fn to_ascii(&self) -> String {
        aiger::write_ascii(self)
    }

    /// Returns a compact single-line summary of node and property counts.
    pub fn summary(&self) -> String {
        format!(
            "inputs {} latches {} ands {} bads {} constraints {} justice {} fairness {}",
            self.inputs.len(),
            self.latches.len(),
            self.num_ands(),
            self.bads.len(),
            self.constraints.len(),
            self.justice.len(),
            self.fairness.len()
        )
    }

    /// Evaluates every node for one frame, given input and latch values via `leaf`.
    pub fn eval(&self, mut leaf: impl FnMut(Lit) -> bool) -> Vec<bool> {
        let mut v = vec![false; self.nodes.len()];
        for (i, n) in self.nodes.iter().enumerate() {
            v[i] = match *n {
                Node::Const => false,
                Node::Input | Node::Latch => leaf(2 * i as u32),
                Node::And(a, b) => lit_val(&v, a) && lit_val(&v, b),
            };
        }
        v
    }
}

/// Reads the boolean value of literal `l` from a node-value table returned by [`Aig::eval`].
#[inline]
pub fn lit_val(vals: &[bool], l: Lit) -> bool {
    vals[var(l) as usize] ^ is_neg(l)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn folding_and_hashing() {
        let mut g = Aig::new();
        let (a, b) = (g.input(), g.input());
        let x = g.and(a, b);
        assert_eq!(g.and(b, a), x);
        assert_eq!(g.and(a, neg(a)), FALSE);
        assert_eq!(g.and(a, TRUE), a);
        let y = g.xor(a, b);
        let vals = g.eval(|l| l == a);
        assert!(lit_val(&vals, y) && !lit_val(&vals, x));
    }
}
