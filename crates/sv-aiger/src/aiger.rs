//! AIGER 1.9 reader and writer supporting both binary (`.aig`) and ASCII
//! (`.aag`) encodings.
//!
//! # Supported Sections
//!
//! - Primary inputs, sequential latches (with `0`, `1`, or uninitialized reset),
//!   and AND gates (delta-encoded varints in binary mode, explicit triples in
//!   ASCII mode).
//! - Bad-state (`B`), invariant constraint (`C`), justice liveness (`J`), and
//!   fairness (`F`) sections. When a file has no `B` section, outputs (`O`) are
//!   treated as bad states (AIGER 1.0 compatibility).
//! - Symbol tables (`i<k>`, `l<k>`, `b<k>`, `j<k>`) up to an optional comment
//!   section (`c`).
//!
//! # Invariants
//!
//! - [`read`] validates header arithmetic (`M == I + L + A`, literal bounds),
//!   varint width (`< 32` bits), latch line arity, and literal ranges without
//!   panicking on malformed inputs.
//! - [`write_ascii`] and [`write_binary`] share a canonical variable
//!   renumbering (`1..=I` inputs, then `L` latches, then `A` AND gates).

use crate::err::{anyhow, bail, Context, Result};
use crate::{Aig, Init, Lit, Node};

/// Parses a binary (`.aig`) or ASCII (`.aag`) AIGER 1.9 byte stream into an [`Aig`].
///
/// # Errors
///
/// Returns an [`Error`](crate::Error) if the header, latch/AND sections, varints,
/// or literal indices are malformed or out of range.
pub fn read(bytes: &[u8]) -> Result<Aig> {
    let mut r = Reader { b: bytes, pos: 0 };
    let header = r.line()?;
    let h: Vec<&str> = header.split_whitespace().collect();
    let binary = match h.first() {
        Some(&"aig") => true,
        Some(&"aag") => false,
        _ => bail!("not an AIGER file"),
    };
    let num = |i: usize| -> Result<u32> { h.get(i).map_or(Ok(0), |s| s.parse().context("bad AIGER header")) };
    let (m, ni, nl, no, na, nb, nc, nj, nf) =
        (num(1)?, num(2)?, num(3)?, num(4)?, num(5)?, num(6)?, num(7)?, num(8)?, num(9)?);
    let expected_m = ni
        .checked_add(nl)
        .and_then(|s| s.checked_add(na))
        .ok_or_else(|| anyhow!("AIGER header: I + L + A overflows u32"))?;
    if m != expected_m {
        bail!("AIGER header: M must equal I + L + A");
    }
    if m.checked_mul(2).and_then(|v| v.checked_add(1)).is_none() {
        bail!("AIGER header: M={m} overflows AIGER literal range");
    }
    let mut g = Aig::new();
    // Inputs and latches keep their AIGER variable numbers.
    if binary {
        for _ in 0..ni {
            g.input();
        }
    } else {
        for k in 0..ni {
            let l: u32 = r.line()?.trim().parse()?;
            let expected = (k + 1).checked_mul(2).ok_or_else(|| anyhow!("AIGER input literal overflow"))?;
            if l != expected {
                bail!("ASCII AIGER inputs must be numbered 2, 4, ... in order");
            }
            g.input();
        }
    }
    let mut latch_lines = Vec::new();
    for _ in 0..nl {
        latch_lines.push(r.line()?);
    }
    let mut outs = Vec::new();
    for _ in 0..no {
        outs.push(r.lit_line()?);
    }
    let mut bads = Vec::new();
    for _ in 0..nb {
        bads.push(r.lit_line()?);
    }
    let mut cons = Vec::new();
    for _ in 0..nc {
        cons.push(r.lit_line()?);
    }
    // Justice: the size of each property, then their literals; then the fairness literals.
    let mut justice_sizes = Vec::new();
    for _ in 0..nj {
        justice_sizes.push(r.lit_line()?);
    }
    let mut justice = Vec::new();
    for size in justice_sizes {
        let mut set = Vec::new();
        for _ in 0..size {
            set.push(r.lit_line()?);
        }
        justice.push(set);
    }
    let mut fairness = Vec::new();
    for _ in 0..nf {
        fairness.push(r.lit_line()?);
    }
    let first_latch = ni + 1;
    for (k, line) in latch_lines.iter().enumerate() {
        let w: Vec<Lit> = line
            .split_whitespace()
            .map(|s| s.parse::<Lit>())
            .collect::<std::result::Result<_, std::num::ParseIntError>>()?;
        let own = 2 * (first_latch + k as u32);
        let (next, reset) = if binary {
            if w.is_empty() || w.len() > 2 {
                bail!("binary AIGER latch line must have 1 or 2 literals");
            }
            (w[0], w.get(1).copied())
        } else {
            if w.len() < 2 || w.len() > 3 {
                bail!("ASCII AIGER latch line must have 2 or 3 literals");
            }
            if w[0] != own {
                bail!("ASCII AIGER latches must be numbered in order");
            }
            (w[1], w.get(2).copied())
        };
        let init = match reset {
            None | Some(0) => Init::Zero,
            Some(1) => Init::One,
            Some(x) if x == own => Init::Free,
            Some(x) => bail!("latch reset {x} must be 0, 1 or the latch itself"),
        };
        let l = g.latch(init);
        debug_assert_eq!(l, own);
        g.latches.last_mut().unwrap().next = next;
    }
    if binary {
        for k in 0..na {
            let lhs = 2 * (ni + nl + 1 + k);
            let d0 = r.varint()?;
            let d1 = r.varint()?;
            let a = lhs.checked_sub(d0).ok_or_else(|| anyhow!("bad AND delta"))?;
            let b = a.checked_sub(d1).ok_or_else(|| anyhow!("bad AND delta"))?;
            g.raw_and(a, b);
        }
    } else {
        for k in 0..na {
            let w: Vec<Lit> = r
                .line()?
                .split_whitespace()
                .map(|s| s.parse::<Lit>())
                .collect::<std::result::Result<_, std::num::ParseIntError>>()?;
            let lhs = 2 * (ni + nl + 1 + k);
            if w.len() != 3 || w[0] != lhs || w[1] >= lhs || w[2] >= lhs {
                bail!("ASCII AIGER ANDs must be numbered in order with smaller inputs");
            }
            g.raw_and(w[1], w[2]);
        }
    }
    // Symbols: i<k> name, l<k> name, b<k> name, j<k> name.
    let mut bad_names: Vec<(usize, String)> = Vec::new();
    let mut justice_names: Vec<(usize, String)> = Vec::new();
    while let Ok(line) = r.line() {
        if line.starts_with('c') {
            break;
        }
        if let Some((tag, name)) = line.split_once(' ') {
            let mut chars = tag.chars();
            if let Some(kind) = chars.next() {
                let idx = chars.as_str();
                if let Ok(i) = idx.parse::<u32>() {
                    let v = match kind {
                        'i' => 1u32.checked_add(i),
                        'l' => first_latch.checked_add(i),
                        'b' => {
                            bad_names.push((i as usize, name.to_string()));
                            None
                        }
                        'j' => {
                            justice_names.push((i as usize, name.to_string()));
                            None
                        }
                        _ => None,
                    };
                    if let Some(v) = v {
                        g.names.insert(v, name.to_string());
                    }
                }
            }
        }
    }
    g.bads = if bads.is_empty() { outs } else { bads };
    g.bad_names = vec![String::new(); g.bads.len()];
    for (k, n) in bad_names {
        if let Some(slot) = g.bad_names.get_mut(k) {
            *slot = n;
        }
    }
    g.constraints = cons;
    g.justice_names = vec![String::new(); justice.len()];
    for (k, n) in justice_names {
        if let Some(slot) = g.justice_names.get_mut(k) {
            *slot = n;
        }
    }
    g.justice = justice;
    g.fairness = fairness;
    let maxv = g.num_vars();
    for l in g
        .bads
        .iter()
        .chain(&g.constraints)
        .chain(g.justice.iter().flatten())
        .chain(&g.fairness)
        .chain(g.latches.iter().map(|l| &l.next))
    {
        if l >> 1 >= maxv {
            bail!("literal {l} out of range");
        }
    }
    Ok(g)
}

struct Reader<'a> {
    b: &'a [u8],
    pos: usize,
}

impl Reader<'_> {
    fn line(&mut self) -> Result<String> {
        if self.pos >= self.b.len() {
            bail!("unexpected end of AIGER file");
        }
        let end = self.b[self.pos..].iter().position(|&c| c == b'\n').map_or(self.b.len(), |e| self.pos + e);
        let s = String::from_utf8_lossy(&self.b[self.pos..end]).into_owned();
        self.pos = end + 1;
        Ok(s)
    }
    fn lit_line(&mut self) -> Result<Lit> {
        Ok(self.line()?.trim().parse()?)
    }
    fn varint(&mut self) -> Result<u32> {
        let mut x: u32 = 0;
        let mut shift = 0u32;
        loop {
            let c = *self.b.get(self.pos).ok_or_else(|| anyhow!("truncated AND section"))?;
            self.pos += 1;
            if shift >= 32 || (shift == 28 && (c & 0x70) != 0) {
                bail!("varint overflow in AND section");
            }
            x |= ((c & 0x7f) as u32) << shift;
            if c & 0x80 == 0 {
                return Ok(x);
            }
            shift += 7;
        }
    }
}

/// Renumbers AIG variables into canonical AIGER order: inputs first, then latches, then AND gates.
/// Returns `(var_map, max_var)`.
fn renumber(g: &Aig) -> (Vec<u32>, u32) {
    let mut map = vec![0u32; g.nodes.len()];
    let mut next = 1;
    for &i in &g.inputs {
        map[(i >> 1) as usize] = next;
        next += 1;
    }
    for l in &g.latches {
        map[(l.lit >> 1) as usize] = next;
        next += 1;
    }
    for (v, n) in g.nodes.iter().enumerate() {
        if matches!(n, Node::And(..)) {
            map[v] = next;
            next += 1;
        }
    }
    (map, next - 1)
}

/// The J and F counts of the header, left off when both are zero (as AIGER 1.9 allows, and
/// as tools that predate liveness expect).
fn liveness_counts(g: &Aig) -> String {
    if g.justice.is_empty() && g.fairness.is_empty() {
        String::new()
    } else {
        format!(" {} {}", g.justice.len(), g.fairness.len())
    }
}

/// Formats the AIGER 1.9 header line (`aag` or `aig`).
fn format_header(tag: &str, max_var: u32, g: &Aig) -> String {
    format!(
        "{tag} {max_var} {} {} 0 {} {} {}{}\n",
        g.inputs.len(),
        g.latches.len(),
        g.num_ands(),
        g.bads.len(),
        g.constraints.len(),
        liveness_counts(g)
    )
}

/// The justice section (the size of each property, then every literal) and the fairness
/// literals, one number a line.
fn liveness_lines(g: &Aig, m: impl Fn(Lit) -> Lit) -> Vec<u32> {
    let mut lines: Vec<u32> = g.justice.iter().map(|set| set.len() as u32).collect();
    lines.extend(g.justice.iter().flatten().map(|&l| m(l)));
    lines.extend(g.fairness.iter().map(|&l| m(l)));
    lines
}

/// The symbol table: `i<k>`, `l<k>`, `b<k>` and `j<k>` lines for the inputs, latches, bad
/// states and justice properties that have a name.
fn symbols(g: &Aig) -> String {
    let mut s = String::new();
    for (k, &i) in g.inputs.iter().enumerate() {
        if let Some(n) = g.names.get(&(i >> 1)) {
            s += &format!("i{k} {n}\n");
        }
    }
    for (k, l) in g.latches.iter().enumerate() {
        if let Some(n) = g.names.get(&(l.lit >> 1)) {
            s += &format!("l{k} {n}\n");
        }
    }
    for (k, n) in g.bad_names.iter().enumerate().filter(|(_, n)| !n.is_empty()) {
        s += &format!("b{k} {n}\n");
    }
    for (k, n) in g.justice_names.iter().enumerate().filter(|(_, n)| !n.is_empty()) {
        s += &format!("j{k} {n}\n");
    }
    s
}

/// Serializes `g` to ASCII AIGER 1.9 text (`.aag`). Latches with an [`Init::Expr`]
/// reset are written as uninitialized (AIGER cannot express them).
pub fn write_ascii(g: &Aig) -> String {
    let (map, max_var) = renumber(g);
    let m = |l: Lit| 2 * map[(l >> 1) as usize] + (l & 1);
    let mut s = format_header("aag", max_var, g);
    for &i in &g.inputs {
        s += &format!("{}\n", m(i));
    }
    for l in &g.latches {
        let r = match l.init {
            Init::Zero => "0".to_string(),
            Init::One => "1".to_string(),
            Init::Free | Init::Expr(_) => m(l.lit).to_string(),
        };
        s += &format!("{} {} {}\n", m(l.lit), m(l.next), r);
    }
    for &b in &g.bads {
        s += &format!("{}\n", m(b));
    }
    for &c in &g.constraints {
        s += &format!("{}\n", m(c));
    }
    for l in liveness_lines(g, m) {
        s += &format!("{l}\n");
    }
    for (v, n) in g.nodes.iter().enumerate() {
        if let Node::And(a, b) = *n {
            s += &format!("{} {} {}\n", 2 * map[v], m(a), m(b));
        }
    }
    s += &symbols(g);
    s
}

/// Serializes `g` to binary AIGER 1.9 bytes (`.aig`). Latches with an [`Init::Expr`]
/// reset are written as uninitialized.
pub fn write_binary(g: &Aig) -> Vec<u8> {
    let (map, max_var) = renumber(g);
    let m = |l: Lit| 2 * map[(l >> 1) as usize] + (l & 1);
    let mut out = format_header("aig", max_var, g).into_bytes();
    for l in &g.latches {
        let r = match l.init {
            Init::Zero => String::new(),
            Init::One => " 1".into(),
            Init::Free | Init::Expr(_) => format!(" {}", m(l.lit)),
        };
        out.extend(format!("{}{}\n", m(l.next), r).bytes());
    }
    for &b in g.bads.iter().chain(&g.constraints) {
        out.extend(format!("{}\n", m(b)).bytes());
    }
    for l in liveness_lines(g, m) {
        out.extend(format!("{l}\n").bytes());
    }
    let varint = |out: &mut Vec<u8>, mut x: u32| {
        while x >= 0x80 {
            out.push((x as u8 & 0x7f) | 0x80);
            x >>= 7;
        }
        out.push(x as u8);
    };
    for (v, n) in g.nodes.iter().enumerate() {
        if let Node::And(a, b) = *n {
            let lhs = 2 * map[v];
            let (x, y) = (m(a), m(b));
            let (hi, lo) = if x > y { (x, y) } else { (y, x) };
            varint(&mut out, lhs - hi);
            varint(&mut out, hi - lo);
        }
    }
    out.extend(symbols(g).bytes());
    out
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{lit_val, neg};

    #[test]
    fn binary_round_trip_keeps_behaviour() {
        let mut g = Aig::new();
        let (a, b) = (g.input(), g.input());
        let l = g.latch(Init::One);
        let x = g.xor(a, l);
        let n = g.and(x, neg(b));
        g.set_next(l, n);
        let bad = g.and(l, b);
        g.bads.push(bad);
        g.constraints.push(neg(a));
        let r = read(&write_binary(&g)).unwrap();
        assert_eq!((r.inputs.len(), r.latches.len(), r.bads.len(), r.constraints.len()), (2, 1, 1, 1));
        assert_eq!(r.latches[0].init, Init::One);
        for m in 0..8u32 {
            let val = |g: &Aig, l: Lit| {
                let vals = g.eval(|x| {
                    let k = g.inputs.iter().position(|&i| i == x).map(|p| m >> p & 1 == 1);
                    k.unwrap_or(m & 4 == 4)
                });
                lit_val(&vals, l)
            };
            assert_eq!(val(&g, g.latches[0].next), val(&r, r.latches[0].next));
            assert_eq!(val(&g, g.bads[0]), val(&r, r.bads[0]));
        }
    }

    #[test]
    fn rejects_malformed_aiger_inputs_without_panicking() {
        // Varint shift overflow (> 32 bits of continuation bytes).
        let mut bad_varint = b"aig 3 2 0 0 1\n".to_vec();
        bad_varint.extend_from_slice(&[0x80, 0x80, 0x80, 0x80, 0x80, 0x01]);
        assert!(read(&bad_varint).is_err());

        // Header count overflow (ni + nl + na overflows u32).
        assert!(read(b"aig 0 4294967295 1 0 0\n").is_err());
        // Header M overflows 2*M + 1 literal range.
        assert!(read(b"aig 2147483648 2147483648 0 0 0\n").is_err());

        // Empty or too-short latch lines.
        assert!(read(b"aig 1 0 1 0 0\n\n").is_err());
        assert!(read(b"aag 1 0 1 0 0\n2\n").is_err());

        // Multi-byte UTF-8 symbol tag and empty tag must not panic on split_at(1).
        let utf8_sym = "aag 1 1 0 0 0\n2\n\u{00e9}0 name\n name\n";
        let g = read(utf8_sym.as_bytes()).unwrap();
        assert_eq!(g.inputs.len(), 1);
    }
}
