//! Internal AST for a parsed Btor2 transition system.
//!
//! Stores sorts and operator lines in source order with a `BTreeMap` index by
//! strictly increasing positive Btor2 line ID so [`crate::blast`] can resolve
//! sort widths and node references in `O(log N)` time.

use std::collections::BTreeMap;

/// A Btor2 sort: a bit-vector of width `w > 0` or an array between two sorts.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Sort {
    BitVec(u32),
    Array {
        #[allow(dead_code)]
        index: u32,
        #[allow(dead_code)]
        element: u32,
    },
}

macro_rules! ops {
    ($($v:ident => $s:literal),* $(,)?) => {
        /// Every Btor2 operator except `sort`.
        #[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, PartialOrd, Ord)]
        pub(crate) enum Op { $($v),* }
        impl Op {
            pub(crate) fn name(self) -> &'static str { match self { $(Op::$v => $s),* } }
            pub(crate) fn from_name(s: &str) -> Option<Op> { match s { $($s => Some(Op::$v),)* _ => None } }
        }
    };
}

ops! {
    Input => "input", State => "state", Init => "init", Next => "next",
    Bad => "bad", Constraint => "constraint", Fair => "fair", Justice => "justice", Output => "output",
    Const => "const", Constd => "constd", Consth => "consth", Zero => "zero", One => "one", Ones => "ones",
    Sext => "sext", Uext => "uext", Slice => "slice",
    Not => "not", Inc => "inc", Dec => "dec", Neg => "neg", Redand => "redand", Redor => "redor", Redxor => "redxor",
    Iff => "iff", Implies => "implies", Eq => "eq", Neq => "neq",
    Sgt => "sgt", Ugt => "ugt", Sgte => "sgte", Ugte => "ugte", Slt => "slt", Ult => "ult", Slte => "slte", Ulte => "ulte",
    And => "and", Nand => "nand", Nor => "nor", Or => "or", Xnor => "xnor", Xor => "xor",
    Rol => "rol", Ror => "ror", Sll => "sll", Sra => "sra", Srl => "srl",
    Add => "add", Mul => "mul", Sdiv => "sdiv", Udiv => "udiv", Smod => "smod", Srem => "srem", Urem => "urem", Sub => "sub",
    Saddo => "saddo", Uaddo => "uaddo", Sdivo => "sdivo", Udivo => "udivo", Smulo => "smulo", Umulo => "umulo", Ssubo => "ssubo", Usubo => "usubo",
    Concat => "concat", Read => "read", Ite => "ite", Write => "write",
}

/// How many fields of each kind a Btor2 operator takes.
#[derive(Debug, Clone, Copy)]
pub(crate) struct OpShape {
    pub(crate) has_sort: bool,
    pub(crate) args: usize,
    pub(crate) nums: usize,
    pub(crate) variadic: bool,
}

/// One non-sort Btor2 line. Arguments are signed: `-n` negates node `n`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct Line {
    pub(crate) id: u32,
    pub(crate) op: Op,
    pub(crate) sort: Option<u32>,
    pub(crate) args: Vec<i64>,
    /// Literal parameters: constant digits, slice bounds, extension width.
    pub(crate) nums: Vec<String>,
    pub(crate) symbol: Option<String>,
}

/// A model entry in file order.
#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum Entry {
    Sort {
        #[allow(dead_code)]
        id: u32,
        sort: Sort,
        #[allow(dead_code)]
        symbol: Option<String>,
    },
    Line(Line),
}

/// A word-level transition system in Btor2 form.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub(crate) struct Model {
    entries: Vec<Entry>,
    index: BTreeMap<u32, usize>,
}

impl Model {
    pub(crate) fn last_id(&self) -> Option<u32> {
        self.index.keys().next_back().copied()
    }

    pub(crate) fn sort(&self, id: u32) -> Option<Sort> {
        match self.entries.get(*self.index.get(&id)?)? {
            Entry::Sort { sort, .. } => Some(*sort),
            Entry::Line(_) => None,
        }
    }

    pub(crate) fn line(&self, id: u32) -> Option<&Line> {
        match self.entries.get(*self.index.get(&id)?)? {
            Entry::Line(l) => Some(l),
            Entry::Sort { .. } => None,
        }
    }

    pub(crate) fn lines(&self) -> impl Iterator<Item = &Line> {
        self.entries.iter().filter_map(|e| match e {
            Entry::Line(l) => Some(l),
            _ => None,
        })
    }

    /// Lines with the given operator, in file order.
    pub(crate) fn with_op(&self, op: Op) -> impl Iterator<Item = &Line> {
        self.lines().filter(move |l| l.op == op)
    }

    pub(crate) fn push_sort(&mut self, id: u32, sort: Sort, symbol: Option<String>) {
        self.index.insert(id, self.entries.len());
        self.entries.push(Entry::Sort { id, sort, symbol });
    }

    pub(crate) fn push_line(&mut self, line: Line) {
        self.index.insert(line.id, self.entries.len());
        self.entries.push(Entry::Line(line));
    }

    /// Width in bits of a bit-vector sort, or `None` for arrays.
    pub(crate) fn width(&self, sort: u32) -> Option<u32> {
        match self.sort(sort)? {
            Sort::BitVec(w) => Some(w),
            Sort::Array { .. } => None,
        }
    }
}
