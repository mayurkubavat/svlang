//! Bit-blasting a parsed Btor2 [`Model`] into an [`Aig`].
//!
//! # Architecture & Invariants
//!
//! 1. **Pass 1 (States):** Every Btor2 `state` allocates `w` free latches upfront
//!    so later `init` and `next` lines can reference states in any order.
//! 2. **Pass 2 (Combinational & Properties):** Every operator is validated for
//!    exact sort/operand widths before lowering to bit-level circuits via
//!    [`crate::words`]. `bad`, `constraint`, `justice`, and `fair` lines require
//!    1-bit operands.
//! 3. **Pass 3 (Free Next-States):** Any state without a `next` line receives a
//!    fresh primary input per bit so its value remains unconstrained every cycle.
//!
//! Array sorts and `read`/`write` operators are rejected because AIGER is
//! purely bit-level.

use crate::err::{anyhow, bail, Result};
use crate::model::{Line, Model, Op, Sort};
use crate::words::Word;
use crate::{neg, Aig, Init, Lit, FALSE, TRUE};
use std::collections::HashMap;

/// Bit-blasts a parsed Btor2 model into an [`Aig`].
pub(crate) fn from_btor2(m: &Model) -> Result<Aig> {
    let bb = Blaster { m };
    let mut g = Aig::new();
    let mut f: HashMap<u32, Word> = HashMap::new();
    // Latches first: init and next expressions may refer to any line.
    for l in m.lines() {
        if let Some(s) = l.sort {
            if matches!(m.sort(s), Some(Sort::Array { .. })) {
                bail!("arrays are not supported at bit level yet");
            }
        }
        if l.op == Op::State {
            let w = bb.width(l)?;
            let bits: Word = (0..w).map(|_| g.latch(Init::Free)).collect();
            for (i, &b) in bits.iter().enumerate() {
                let name = l.symbol.clone().unwrap_or_else(|| format!("s{}", l.id));
                g.names.insert(b >> 1, if w == 1 { name } else { format!("{name}[{i}]") });
            }
            f.insert(l.id, bits);
        }
    }
    for l in m.lines() {
        let w = match l.op {
            Op::State => continue,
            Op::Input => {
                let w = bb.width(l)?;
                let bits: Word = (0..w).map(|_| g.input()).collect();
                let name = l.symbol.clone().unwrap_or_else(|| format!("i{}", l.id));
                for (i, &b) in bits.iter().enumerate() {
                    g.names.insert(b >> 1, if w == 1 { name.clone() } else { format!("{name}[{i}]") });
                }
                bits
            }
            Op::Init => {
                let (s, v) = bb.state_target_and_val(&f, &g, l, "init")?;
                for (b, x) in s.iter().zip(v) {
                    let init = match x {
                        FALSE => Init::Zero,
                        TRUE => Init::One,
                        e => Init::Expr(e),
                    };
                    let latch = g
                        .latches
                        .iter_mut()
                        .find(|q| q.lit == *b)
                        .ok_or_else(|| anyhow!("line {}: init target literal {b} is not a latch", l.id))?;
                    latch.init = init;
                }
                continue;
            }
            Op::Next => {
                let (s, v) = bb.state_target_and_val(&f, &g, l, "next")?;
                for (b, x) in s.iter().zip(v) {
                    if !g.is_latch(*b) {
                        bail!("line {}: next target literal {b} is not a latch", l.id);
                    }
                    g.set_next(*b, x);
                }
                continue;
            }
            Op::Bad => {
                let b = bb.get_bit(&f, &g, l.args[0], l.id, "bad")?;
                g.bads.push(b);
                g.bad_names.push(l.symbol.clone().unwrap_or_default());
                continue;
            }
            Op::Constraint => {
                let c = bb.get_bit(&f, &g, l.args[0], l.id, "constraint")?;
                g.constraints.push(c);
                continue;
            }
            Op::Output => {
                if let Some(name) = &l.symbol {
                    let bits = bb.get(&f, &g, l.args[0])?;
                    g.outputs.push((name.clone(), bits));
                }
                continue;
            }
            Op::Justice => {
                let mut set = Vec::with_capacity(l.args.len());
                for &a in &l.args {
                    set.push(bb.get_bit(&f, &g, a, l.id, "justice")?);
                }
                g.justice.push(set);
                g.justice_names.push(l.symbol.clone().unwrap_or_default());
                continue;
            }
            Op::Fair => {
                let c = bb.get_bit(&f, &g, l.args[0], l.id, "fair")?;
                g.fairness.push(c);
                continue;
            }
            _ => bb.encode(&mut g, &f, l)?,
        };
        f.insert(l.id, w);
    }
    // A state with no `next` keeps a free value every cycle: model it as a
    // latch fed by a fresh input.
    let missing: Vec<Lit> = {
        let has: std::collections::HashSet<u32> = m.with_op(Op::Next).map(|l| l.args[0] as u32).collect();
        m.with_op(Op::State).filter(|l| !has.contains(&l.id)).flat_map(|l| f[&l.id].clone()).collect()
    };
    for b in missing {
        let i = g.input();
        if let Some(latch_name) = g.names.get(&(b >> 1)).cloned() {
            g.names.insert(i >> 1, format!("{latch_name}$next_free"));
        }
        g.set_next(b, i);
    }
    Ok(g)
}

struct Blaster<'m> {
    m: &'m Model,
}

impl Blaster<'_> {
    fn width(&self, l: &Line) -> Result<u32> {
        let s = l.sort.ok_or_else(|| anyhow!("line {} has no sort", l.id))?;
        self.m.width(s).ok_or_else(|| anyhow!("line {} is not a bit-vector", l.id))
    }

    fn get(&self, f: &HashMap<u32, Word>, g: &Aig, a: i64) -> Result<Word> {
        let w =
            f.get(&(a.unsigned_abs() as u32)).ok_or_else(|| anyhow!("node {} used before it is defined", a.abs()))?;
        Ok(if a < 0 { g.not_w(w) } else { w.clone() })
    }

    /// Fetches a 1-bit operand for boolean Btor2 operators (`bad`, `constraint`, `justice`, `fair`).
    fn get_bit(&self, f: &HashMap<u32, Word>, g: &Aig, a: i64, line_id: u32, op: &str) -> Result<Lit> {
        let w = self.get(f, g, a)?;
        if w.len() != 1 {
            bail!("line {line_id}: {op} requires a 1-bit operand, got {} bits", w.len());
        }
        Ok(w[0])
    }

    /// Validates an `init` or `next` line: target must be a positive `state` id with matching width.
    fn state_target_and_val(&self, f: &HashMap<u32, Word>, g: &Aig, l: &Line, op: &str) -> Result<(Word, Word)> {
        let target = l.args[0];
        if target <= 0 {
            bail!("line {}: {op} target {target} must be a positive state id", l.id);
        }
        let tid = target as u32;
        if !self.m.line(tid).is_some_and(|t| t.op == Op::State) {
            bail!("line {}: {op} target {tid} is not a state", l.id);
        }
        let s = f.get(&tid).ok_or_else(|| anyhow!("line {}: {op} target state {tid} not found", l.id))?.clone();
        let v = self.get(f, g, l.args[1])?;
        let sort_w = self.width(l)? as usize;
        if s.len() != sort_w || v.len() != sort_w {
            bail!("line {}: {op} width mismatch (sort {sort_w}, state {}, value {})", l.id, s.len(), v.len());
        }
        Ok((s, v))
    }

    fn require_unary_same(&self, l: &Line, a: &Word, w: usize) -> Result<()> {
        if a.len() != w {
            bail!("line {}: {} operand width {} != sort width {w}", l.id, l.op.name(), a.len());
        }
        Ok(())
    }

    fn require_binary_same(&self, l: &Line, a: &Word, b: &Word, w: usize) -> Result<()> {
        if a.len() != b.len() || a.len() != w {
            bail!("line {}: {} width mismatch (lhs {}, rhs {}, sort {w})", l.id, l.op.name(), a.len(), b.len());
        }
        Ok(())
    }

    fn require_binary_pred(&self, l: &Line, a: &Word, b: &Word, w: usize) -> Result<()> {
        if a.is_empty() || a.len() != b.len() {
            bail!("line {}: {} operand width mismatch ({} vs {})", l.id, l.op.name(), a.len(), b.len());
        }
        if w != 1 {
            bail!("line {}: {} requires 1-bit result sort, got {w}", l.id, l.op.name());
        }
        Ok(())
    }

    fn encode(&self, g: &mut Aig, f: &HashMap<u32, Word>, l: &Line) -> Result<Word> {
        let w = self.width(l)? as usize;
        let arg = |i: usize| -> Result<Word> { self.get(f, g, l.args[i]) };
        let num = |i: usize| -> Result<usize> {
            l.nums.get(i).and_then(|s| s.parse().ok()).ok_or_else(|| anyhow!("line {}: bad number", l.id))
        };
        let a = if !l.args.is_empty() { Some(arg(0)?) } else { None };
        let b = if l.args.len() > 1 { Some(arg(1)?) } else { None };
        let c = if l.args.len() > 2 { Some(arg(2)?) } else { None };
        let (a_, b_) = (a.as_ref(), b.as_ref());
        let a1 = || a_.unwrap();
        let b1 = || b_.unwrap();
        let bit = |x: Lit| vec![x];
        Ok(match l.op {
            Op::Zero => g.konst((0..w).map(|_| false)),
            Op::One => g.konst((0..w).map(|i| i == 0)),
            Op::Ones => g.konst((0..w).map(|_| true)),
            Op::Const => {
                let s = &l.nums[0];
                g.konst((0..w).map(|i| s.as_bytes().get(s.len().wrapping_sub(1 + i)) == Some(&b'1')))
            }
            Op::Constd => g.konst(decimal_bits(&l.nums[0], w)?),
            Op::Consth => g.konst(hex_bits(&l.nums[0], w)?),
            Op::Sext | Op::Uext => {
                let ext = num(0)?;
                let src = a1();
                let expected =
                    src.len().checked_add(ext).ok_or_else(|| anyhow!("line {}: extension width overflow", l.id))?;
                if expected != w {
                    bail!(
                        "line {}: {} by {ext} on {}-bit operand produces {expected} bits, but sort has {w} bits",
                        l.id,
                        l.op.name(),
                        src.len()
                    );
                }
                let mut v = src.clone();
                let fill = if l.op == Op::Sext {
                    *v.last().ok_or_else(|| anyhow!("line {}: empty sext operand", l.id))?
                } else {
                    FALSE
                };
                v.resize(w, fill);
                v
            }
            Op::Slice => {
                let (hi, lo) = (num(0)?, num(1)?);
                let x = a1();
                if lo > hi || hi >= x.len() {
                    bail!("slice [{hi}:{lo}] out of range for a {}-bit operand", x.len());
                }
                if hi - lo + 1 != w {
                    bail!("line {}: slice [{hi}:{lo}] width {} != sort width {w}", l.id, hi - lo + 1);
                }
                x[lo..=hi].to_vec()
            }
            Op::Not => {
                self.require_unary_same(l, a1(), w)?;
                g.not_w(a1())
            }
            Op::Inc => {
                self.require_unary_same(l, a1(), w)?;
                let one = g.konst((0..w).map(|i| i == 0));
                g.add(a1(), &one)
            }
            Op::Dec => {
                self.require_unary_same(l, a1(), w)?;
                let one = g.konst((0..w).map(|i| i == 0));
                g.sub_c(a1(), &one).0
            }
            Op::Neg => {
                self.require_unary_same(l, a1(), w)?;
                g.neg(a1())
            }
            Op::Redand | Op::Redor | Op::Redxor => {
                if w != 1 || a1().is_empty() {
                    bail!("line {}: {} requires 1-bit sort and non-empty operand", l.id, l.op.name());
                }
                match l.op {
                    Op::Redand => bit(g.and_all(a1())),
                    Op::Redor => bit(g.or_all(a1())),
                    Op::Redxor => bit(a1().iter().fold(FALSE, |acc, &x| g.xor(acc, x))),
                    _ => unreachable!(),
                }
            }
            Op::Iff | Op::Xnor => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.zip(a1(), b1(), |g, x, y| neg(g.xor(x, y)))
            }
            Op::Implies => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.zip(a1(), b1(), |g, x, y| g.or(neg(x), y))
            }
            Op::Eq => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                bit(g.eq_w(a1(), b1()))
            }
            Op::Neq => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                bit(neg(g.eq_w(a1(), b1())))
            }
            Op::Ult => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                bit(g.ult(a1(), b1()))
            }
            Op::Ulte => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                bit(neg(g.ult(b1(), a1())))
            }
            Op::Ugt => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                bit(g.ult(b1(), a1()))
            }
            Op::Ugte => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                bit(neg(g.ult(a1(), b1())))
            }
            Op::Slt => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                bit(g.slt(a1(), b1()))
            }
            Op::Slte => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                bit(neg(g.slt(b1(), a1())))
            }
            Op::Sgt => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                bit(g.slt(b1(), a1()))
            }
            Op::Sgte => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                bit(neg(g.slt(a1(), b1())))
            }
            Op::And => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.zip(a1(), b1(), Aig::and)
            }
            Op::Nand => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.zip(a1(), b1(), |g, x, y| neg(g.and(x, y)))
            }
            Op::Or => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.zip(a1(), b1(), Aig::or)
            }
            Op::Nor => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.zip(a1(), b1(), |g, x, y| neg(g.or(x, y)))
            }
            Op::Xor => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.zip(a1(), b1(), Aig::xor)
            }
            Op::Add => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.add(a1(), b1())
            }
            Op::Sub => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.sub_c(a1(), b1()).0
            }
            Op::Mul => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.mul(a1(), b1())
            }
            Op::Udiv => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.udivrem(a1(), b1()).0
            }
            Op::Urem => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.udivrem(a1(), b1()).1
            }
            Op::Sdiv => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.sdiv(a1(), b1())
            }
            Op::Srem => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.srem(a1(), b1())
            }
            Op::Smod => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.smod(a1(), b1())
            }
            Op::Sll => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.shift(a1(), b1(), true, FALSE)
            }
            Op::Srl => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.shift(a1(), b1(), false, FALSE)
            }
            Op::Sra => {
                self.require_binary_same(l, a1(), b1(), w)?;
                let s = *a1().last().unwrap();
                g.shift(a1(), b1(), false, s)
            }
            Op::Rol => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.rotate(a1(), b1(), true)
            }
            Op::Ror => {
                self.require_binary_same(l, a1(), b1(), w)?;
                g.rotate(a1(), b1(), false)
            }
            Op::Concat => {
                // `concat a b`: a is the high part.
                if a1().len().checked_add(b1().len()) != Some(w) {
                    bail!("line {}: concat width {} + {} != sort width {w}", l.id, a1().len(), b1().len());
                }
                let mut v = b1().clone();
                v.extend_from_slice(a1());
                v
            }
            Op::Ite => {
                let c = c.as_ref().unwrap();
                if a1().len() != 1 {
                    bail!("line {}: ite condition must be 1 bit, got {}", l.id, a1().len());
                }
                if b1().len() != c.len() || b1().len() != w {
                    bail!("line {}: ite branch width mismatch (then {}, else {}, sort {w})", l.id, b1().len(), c.len());
                }
                g.ite_w(a1()[0], b1(), c)
            }
            Op::Uaddo => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                bit(g.add_c(a1(), b1(), FALSE).1)
            }
            Op::Saddo => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                let s = g.add(a1(), b1());
                let (sa, sb, ss) = (*a1().last().unwrap(), *b1().last().unwrap(), *s.last().unwrap());
                let same = neg(g.xor(sa, sb));
                let flip = g.xor(ss, sa);
                bit(g.and(same, flip))
            }
            Op::Usubo => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                bit(g.ult(a1(), b1()))
            }
            Op::Ssubo => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                let s = g.sub_c(a1(), b1()).0;
                let (sa, sb, ss) = (*a1().last().unwrap(), *b1().last().unwrap(), *s.last().unwrap());
                let differ = g.xor(sa, sb);
                let flip = g.xor(ss, sa);
                bit(g.and(differ, flip))
            }
            Op::Umulo => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                let n = a1().len();
                let mut x = a1().clone();
                let mut y = b1().clone();
                x.resize(2 * n, FALSE);
                y.resize(2 * n, FALSE);
                let p = g.mul(&x, &y);
                bit(g.or_all(&p[n..]))
            }
            Op::Smulo => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                let n = a1().len();
                let (sa, sb) = (*a1().last().unwrap(), *b1().last().unwrap());
                let mut x = a1().clone();
                let mut y = b1().clone();
                x.resize(2 * n, sa);
                y.resize(2 * n, sb);
                let p = g.mul(&x, &y);
                // Overflow unless bits n-1 .. 2n-1 all equal.
                let top = p[n - 1];
                let diffs: Vec<_> = p[n..].iter().map(|&q| g.xor(q, top)).collect();
                bit(g.or_all(&diffs))
            }
            Op::Udivo => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                bit(FALSE)
            }
            Op::Sdivo => {
                self.require_binary_pred(l, a1(), b1(), w)?;
                let n = a1().len();
                let min = g.konst((0..n).map(|i| i == n - 1));
                let ones = g.konst((0..n).map(|_| true));
                let x = g.eq_w(a1(), &min);
                let y = g.eq_w(b1(), &ones);
                bit(g.and(x, y))
            }
            Op::Read | Op::Write => bail!("arrays are not supported by this engine yet"),
            op => bail!("unexpected operator {} in expression", op.name()),
        })
    }
}

/// Bits (LSB first) of a decimal literal, two's complement for negatives.
fn decimal_bits(s: &str, w: usize) -> Result<Vec<bool>> {
    let (neg, digits) = match s.strip_prefix('-') {
        Some(d) => (true, d),
        None => (false, s),
    };
    let mut mag = vec![false; w];
    for ch in digits.chars() {
        // mag = mag * 10 + d (mod 2^w), bit by bit with a carry
        let mut carry = ch.to_digit(10).ok_or_else(|| anyhow!("bad decimal constant {s}"))? as u64;
        for b in mag.iter_mut() {
            let v = *b as u64 * 10 + carry;
            *b = v & 1 == 1;
            carry = v >> 1;
        }
    }
    if neg {
        let mut carry = true;
        for b in mag.iter_mut() {
            let v = !*b;
            *b = v ^ carry;
            carry = v && carry;
        }
    }
    Ok(mag)
}

fn hex_bits(s: &str, w: usize) -> Result<Vec<bool>> {
    let mut bits = Vec::with_capacity(s.len() * 4);
    for ch in s.chars().rev() {
        let d = ch.to_digit(16).ok_or_else(|| anyhow!("bad hex constant {s}"))?;
        for i in 0..4 {
            bits.push((d >> i) & 1 == 1);
        }
    }
    bits.resize(w, false);
    Ok(bits)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn val(bits: &[bool]) -> u64 {
        bits.iter().enumerate().map(|(i, &b)| (b as u64) << i).sum()
    }

    #[test]
    fn constants() {
        assert_eq!(val(&decimal_bits("1234", 16).unwrap()), 1234);
        assert_eq!(val(&decimal_bits("-1", 8).unwrap()), 255);
        assert_eq!(val(&decimal_bits("300", 8).unwrap()), 300 % 256);
        assert_eq!(val(&hex_bits("ff", 12).unwrap()), 255);
    }

    #[test]
    fn rejects_bad_slices_and_huge_references() {
        // slice [2:5] (lo > hi) and [9:0] (past the width) are errors,
        // not panics.
        for line in ["4 slice 3 2 2 5", "4 slice 3 2 9 0"] {
            let text = format!("1 sort bitvec 8\n2 input 1\n3 sort bitvec 4\n{line}\n");
            let m = crate::parse::parse(&text);
            if let Ok(m) = m {
                assert!(from_btor2(&m).is_err(), "{line}");
            }
        }
        // A reference past u32 must not wrap onto node 1.
        let big = format!("1 sort bitvec 1\n2 input 1\n3 not 1 {}\n", (1u64 << 32) + 2);
        assert!(crate::parse::parse(&big).is_err());
    }

    #[test]
    fn rejects_malformed_btor2_semantics_without_panicking() {
        // init/next targeting an input (non-state) or negated state id.
        for bad in [
            "1 sort bitvec 4\n2 input 1\n3 zero 1\n4 init 1 2 3\n",
            "1 sort bitvec 4\n2 input 1\n3 zero 1\n4 next 1 2 3\n",
            "1 sort bitvec 4\n2 state 1\n3 zero 1\n4 next 1 -2 3\n",
            // uext/sext whose nums[0] disagrees with result sort width.
            "1 sort bitvec 4\n2 sort bitvec 8\n3 input 1\n4 uext 2 3 2\n",
            "1 sort bitvec 4\n2 sort bitvec 8\n3 input 1\n4 sext 2 3 8\n",
            // Mismatched operand widths on slt (previously panicked in words::slt).
            "1 sort bitvec 1\n2 sort bitvec 4\n3 sort bitvec 8\n4 input 2\n5 input 3\n6 slt 1 4 5\n",
            // Multi-bit operand on bad, constraint, justice, fair, and ite condition.
            "1 sort bitvec 4\n2 input 1\n3 bad 2\n",
            "1 sort bitvec 4\n2 input 1\n3 constraint 2\n",
            "1 sort bitvec 4\n2 input 1\n3 fair 2\n",
            "1 sort bitvec 4\n2 input 1\n3 justice 1 2\n",
            "1 sort bitvec 4\n2 input 1\n3 ite 1 2 2 2\n",
        ] {
            let m = crate::parse::parse(bad).unwrap_or_else(|e| panic!("unexpected parse error on {bad}: {e}"));
            assert!(from_btor2(&m).is_err(), "expected blast error for:\n{bad}");
        }
    }

    #[test]
    fn nextless_states_register_deterministic_synthetic_input_names() {
        let btor = "\
1 sort bitvec 1
2 sort bitvec 3
3 state 1 foo
4 state 2 bar
5 state 1 held
6 next 1 5 5
";
        let m = crate::parse::parse(btor).unwrap();
        let g = from_btor2(&m).unwrap();
        let names: Vec<&str> = g.inputs.iter().filter_map(|&i| g.names.get(&(i >> 1)).map(String::as_str)).collect();
        assert_eq!(names, vec!["foo$next_free", "bar[0]$next_free", "bar[1]$next_free", "bar[2]$next_free"]);
    }
}
