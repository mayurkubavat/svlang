//! Negation Normal Form (`NormProp`), boolean formula evaluation (`ValFormula`),
//! abort operator peeling, and property reduction for the SVA automaton compiler.
//!
//! # Invariants
//!
//! - Pushes `not` down to boolean leaves, sequence polarity (`strong`/`weak`), and
//!   temporal dualities (`always` <-> `s_eventually`, `until` <-> `release`).
//! - Peels `sync_accept_on` / `sync_reject_on` abort wrappers into explicit [`AbortSpec`]
//!   lists prior to NFA/DFA construction.

use sv_semantic::{CycleBound, CycleRange, ExprId, Loc, PropExpr, SeqExpr};

use crate::ir::{NetOp, Netlist, ValueId};
use crate::sva::{as_seq, bounds_checked, prop_name, too_long, Lookback};

use super::guard::{GVar, Guard};
use super::nfa::{AbortSpec, BoolFormula, NfaSeq, SeqNfaBuilder};
use super::MAX_NFA_STATES;

#[derive(Clone, Debug)]
pub(crate) enum ValFormula {
    Const(bool),
    Leaf(ValueId),
    Not(Box<ValFormula>),
    And(Box<ValFormula>, Box<ValFormula>),
}

#[derive(Clone, Copy, Debug)]
pub(crate) struct ValAbortSpec {
    pub(crate) reject: bool,
    pub(crate) val: ValueId,
}

impl ValFormula {
    pub(crate) fn from_bool_formula(bf: &BoolFormula, leaves: &[Option<ValueId>]) -> Result<Self, String> {
        let not_lowered = || "an expression that was not lowered".to_string();
        match bf {
            BoolFormula::Const(c) => Ok(Self::Const(*c)),
            BoolFormula::Leaf(e) => {
                let v = leaves.get(e.0 as usize).copied().flatten().ok_or_else(not_lowered)?;
                Ok(Self::Leaf(v))
            }
            BoolFormula::Not(x) => Ok(Self::Not(Box::new(Self::from_bool_formula(x, leaves)?))),
            BoolFormula::And(a, b) => Ok(Self::And(
                Box::new(Self::from_bool_formula(a, leaves)?),
                Box::new(Self::from_bool_formula(b, leaves)?),
            )),
        }
    }

    pub(crate) fn max_lookback(&self, nl: &Netlist, memo: &mut Lookback) -> u32 {
        match self {
            Self::Const(_) => 0,
            Self::Leaf(v) => nl.lookback(*v, memo),
            Self::Not(x) => x.max_lookback(nl, memo),
            Self::And(a, b) => a.max_lookback(nl, memo).max(b.max_lookback(nl, memo)),
        }
    }

    pub(crate) fn emit(&self, nl: &mut Netlist, loc: Loc) -> ValueId {
        match self {
            Self::Const(c) => nl.sva_const(1, u32::from(*c), loc),
            Self::Leaf(v) => {
                let b = nl.sva_bool(*v, loc);
                nl.sva_two_state(b, loc)
            }
            Self::Not(x) => {
                let xv = x.emit(nl, loc);
                nl.sva_op(NetOp::LogNot, vec![xv], 1, loc)
            }
            Self::And(a, b) => {
                let av = a.emit(nl, loc);
                let bv = b.emit(nl, loc);
                nl.sva_op(NetOp::LogAnd, vec![av, bv], 1, loc)
            }
        }
    }
}

/// Negation Normal Form property IR for `sva_nfa`.
#[derive(Clone, Debug)]
pub(crate) enum NormProp {
    Seq {
        seq: NfaSeq,
        strong: bool,
    },
    NotSeq {
        seq: NfaSeq,
        negated_weak: bool,
    },
    Implication {
        overlapped: bool,
        orig_lhs: Option<SeqExpr>,
        nfa_lhs: NfaSeq,
        rhs: Box<NormProp>,
        neg_rhs: Option<Box<NormProp>>,
    },
    FollowedBy {
        overlapped: bool,
        nfa_lhs: NfaSeq,
        rhs: Box<NormProp>,
    },
    And(Box<NormProp>, Box<NormProp>),
    Or(Box<NormProp>, Box<NormProp>),
    Delay {
        range: CycleRange,
        strong: bool,
        inner: Box<NormProp>,
    },
    Until {
        strong: bool,
        overlapping: bool,
        hold: Option<BoolFormula>,
        release: BoolFormula,
    },
    Abort {
        reject: bool,
        cond: ExprId,
        prop: Box<NormProp>,
    },
}

pub(super) fn bf_or(a: BoolFormula, b: BoolFormula) -> BoolFormula {
    BoolFormula::Not(Box::new(BoolFormula::And(
        Box::new(BoolFormula::Not(Box::new(a))),
        Box::new(BoolFormula::Not(Box::new(b))),
    )))
}

pub(crate) fn as_bool_formula(p: &PropExpr, neg: bool) -> Result<BoolFormula, String> {
    match p {
        PropExpr::Not(inner) => as_bool_formula(inner, !neg),
        PropExpr::Seq(SeqExpr::Bool(e)) | PropExpr::Weak(SeqExpr::Bool(e)) | PropExpr::Strong(SeqExpr::Bool(e)) => {
            let leaf = BoolFormula::Leaf(*e);
            Ok(if neg { BoolFormula::Not(Box::new(leaf)) } else { leaf })
        }
        PropExpr::And(a, b) => {
            if !neg {
                Ok(BoolFormula::And(Box::new(as_bool_formula(a, false)?), Box::new(as_bool_formula(b, false)?)))
            } else {
                Ok(bf_or(as_bool_formula(a, true)?, as_bool_formula(b, true)?))
            }
        }
        PropExpr::Or(a, b) => {
            if !neg {
                Ok(bf_or(as_bool_formula(a, false)?, as_bool_formula(b, false)?))
            } else {
                Ok(BoolFormula::And(Box::new(as_bool_formula(a, true)?), Box::new(as_bool_formula(b, true)?)))
            }
        }
        PropExpr::Implies(a, b) => {
            if !neg {
                Ok(bf_or(as_bool_formula(a, true)?, as_bool_formula(b, false)?))
            } else {
                Ok(BoolFormula::And(Box::new(as_bool_formula(a, false)?), Box::new(as_bool_formula(b, true)?)))
            }
        }
        PropExpr::Iff(a, b) => {
            let ap = as_bool_formula(a, false)?;
            let an = as_bool_formula(a, true)?;
            let bp = as_bool_formula(b, false)?;
            let bn = as_bool_formula(b, true)?;
            if !neg {
                let both = BoolFormula::And(Box::new(ap), Box::new(bp));
                let neither = BoolFormula::And(Box::new(an), Box::new(bn));
                Ok(bf_or(both, neither))
            } else {
                let l1 = BoolFormula::And(Box::new(ap), Box::new(bn));
                let l2 = BoolFormula::And(Box::new(an), Box::new(bp));
                Ok(bf_or(l1, l2))
            }
        }
        PropExpr::IfElse { cond, then_prop, else_prop } => {
            let c_pos = BoolFormula::Leaf(*cond);
            let c_neg = BoolFormula::Not(Box::new(BoolFormula::Leaf(*cond)));
            let t_pos = as_bool_formula(then_prop, false)?;
            let then_branch = bf_or(c_neg.clone(), t_pos);
            let full = match else_prop {
                Some(ep) => {
                    let e_pos = as_bool_formula(ep, false)?;
                    let else_branch = bf_or(c_pos, e_pos);
                    BoolFormula::And(Box::new(then_branch), Box::new(else_branch))
                }
                None => then_branch,
            };
            Ok(if neg { BoolFormula::Not(Box::new(full)) } else { full })
        }
        _ => Err("`until` between properties that are not single booleans".into()),
    }
}

fn delay_norm_prop(np: NormProp, range: CycleRange, strong: bool) -> Result<NormProp, String> {
    bounds_checked(&range, "eventually")?;
    match np {
        NormProp::Seq { seq, strong: inner_strong } => {
            let eff_strong = match range.max {
                CycleBound::Const(_) => inner_strong,
                CycleBound::Unbounded => {
                    if strong {
                        if !inner_strong && seq.has_unbounded_wait() {
                            return Err("`s_eventually` wrapping a weak sequence with unbounded wait".into());
                        }
                        true
                    } else {
                        if inner_strong {
                            return Err("weak unbounded delay wrapping a strong sequence".into());
                        }
                        false
                    }
                }
            };
            Ok(NormProp::Seq { seq: NfaSeq::Delay { range, lhs: None, rhs: Box::new(seq) }, strong: eff_strong })
        }
        NormProp::NotSeq { seq, negated_weak } if range.max == CycleBound::Const(range.min) => {
            Ok(NormProp::NotSeq { seq: NfaSeq::Delay { range, lhs: None, rhs: Box::new(seq) }, negated_weak })
        }
        NormProp::NotSeq { seq, negated_weak: true } => {
            let nw = NfaSeq::NotWeak(Box::new(seq));
            Ok(NormProp::Seq { seq: NfaSeq::Delay { range, lhs: None, rhs: Box::new(nw) }, strong })
        }
        NormProp::Implication { .. }
        | NormProp::FollowedBy { .. }
        | NormProp::And(..)
        | NormProp::Or(..)
        | NormProp::Delay { .. } => Ok(NormProp::Delay { range, strong, inner: Box::new(np) }),
        NormProp::Until { .. } => Err("`until`".into()),
        _ => Err("a property operator inside a temporal range".into()),
    }
}

pub(crate) fn norm_prop(p: &PropExpr, neg: bool, default_strong: bool, allow_imp: bool) -> Result<NormProp, String> {
    match p {
        PropExpr::Not(inner) => norm_prop(inner, !neg, default_strong, true),
        PropExpr::And(a, b) => {
            let na = norm_prop(a, neg, default_strong, true)?;
            let nb = norm_prop(b, neg, default_strong, true)?;
            Ok(if !neg { NormProp::And(Box::new(na), Box::new(nb)) } else { NormProp::Or(Box::new(na), Box::new(nb)) })
        }
        PropExpr::Or(a, b) => {
            let na = norm_prop(a, neg, default_strong, true)?;
            let nb = norm_prop(b, neg, default_strong, true)?;
            Ok(if !neg { NormProp::Or(Box::new(na), Box::new(nb)) } else { NormProp::And(Box::new(na), Box::new(nb)) })
        }
        PropExpr::Implies(a, b) => {
            let na = norm_prop(a, !neg, default_strong, true)?;
            let nb = norm_prop(b, neg, default_strong, true)?;
            Ok(if !neg { NormProp::Or(Box::new(na), Box::new(nb)) } else { NormProp::And(Box::new(na), Box::new(nb)) })
        }
        PropExpr::Iff(a, b) => {
            let ap = norm_prop(a, false, default_strong, true)?;
            let an = norm_prop(a, true, default_strong, true)?;
            let bp = norm_prop(b, false, default_strong, true)?;
            let bn = norm_prop(b, true, default_strong, true)?;
            if !neg {
                Ok(NormProp::Or(
                    Box::new(NormProp::And(Box::new(ap), Box::new(bp))),
                    Box::new(NormProp::And(Box::new(an), Box::new(bn))),
                ))
            } else {
                Ok(NormProp::Or(
                    Box::new(NormProp::And(Box::new(ap), Box::new(bn))),
                    Box::new(NormProp::And(Box::new(an), Box::new(bp))),
                ))
            }
        }
        PropExpr::IfElse { cond, then_prop, else_prop } => {
            if !neg {
                let t_pos = norm_prop(then_prop, false, default_strong, true)?;
                let t_neg = norm_prop(then_prop, true, default_strong, true).ok().map(Box::new);
                let then_imp = NormProp::Implication {
                    overlapped: true,
                    orig_lhs: Some(SeqExpr::Bool(*cond)),
                    nfa_lhs: NfaSeq::Bool(*cond),
                    rhs: Box::new(t_pos),
                    neg_rhs: t_neg,
                };
                match else_prop {
                    None => Ok(then_imp),
                    Some(ep) => {
                        let e_pos = norm_prop(ep, false, default_strong, true)?;
                        let e_neg = norm_prop(ep, true, default_strong, true).ok().map(Box::new);
                        let else_imp = NormProp::Implication {
                            overlapped: true,
                            orig_lhs: None,
                            nfa_lhs: NfaSeq::NotBool(*cond),
                            rhs: Box::new(e_pos),
                            neg_rhs: e_neg,
                        };
                        Ok(NormProp::And(Box::new(then_imp), Box::new(else_imp)))
                    }
                }
            } else {
                let t_neg = norm_prop(then_prop, true, default_strong, true)?;
                let then_fb =
                    NormProp::FollowedBy { overlapped: true, nfa_lhs: NfaSeq::Bool(*cond), rhs: Box::new(t_neg) };
                match else_prop {
                    None => Ok(then_fb),
                    Some(ep) => {
                        let e_neg = norm_prop(ep, true, default_strong, true)?;
                        let else_fb = NormProp::FollowedBy {
                            overlapped: true,
                            nfa_lhs: NfaSeq::NotBool(*cond),
                            rhs: Box::new(e_neg),
                        };
                        Ok(NormProp::Or(Box::new(then_fb), Box::new(else_fb)))
                    }
                }
            }
        }
        PropExpr::Seq(s) => {
            let is_strong = default_strong;
            if !neg {
                Ok(NormProp::Seq { seq: NfaSeq::from_seq(s), strong: is_strong })
            } else if let SeqExpr::Bool(e) = s {
                Ok(NormProp::Seq { seq: NfaSeq::NotBool(*e), strong: false })
            } else {
                Ok(NormProp::NotSeq { seq: NfaSeq::from_seq(s), negated_weak: !is_strong })
            }
        }
        PropExpr::Strong(s) => {
            if !neg {
                Ok(NormProp::Seq { seq: NfaSeq::from_seq(s), strong: true })
            } else if let SeqExpr::Bool(e) = s {
                Ok(NormProp::Seq { seq: NfaSeq::NotBool(*e), strong: false })
            } else {
                Ok(NormProp::NotSeq { seq: NfaSeq::from_seq(s), negated_weak: false })
            }
        }
        PropExpr::Weak(s) => {
            if !neg {
                Ok(NormProp::Seq { seq: NfaSeq::from_seq(s), strong: false })
            } else if let SeqExpr::Bool(e) = s {
                Ok(NormProp::Seq { seq: NfaSeq::NotBool(*e), strong: false })
            } else {
                Ok(NormProp::NotSeq { seq: NfaSeq::from_seq(s), negated_weak: true })
            }
        }
        PropExpr::OverlappedImplication { lhs, rhs } | PropExpr::NonOverlappedImplication { lhs, rhs } => {
            if !allow_imp {
                return Err("an implication inside another property operator".into());
            }
            let overlapped = matches!(p, PropExpr::OverlappedImplication { .. });
            if !neg {
                let neg_rhs = norm_prop(rhs, true, default_strong, false).ok().map(Box::new);
                Ok(NormProp::Implication {
                    overlapped,
                    orig_lhs: Some(lhs.clone()),
                    nfa_lhs: NfaSeq::from_seq(lhs),
                    rhs: Box::new(norm_prop(rhs, false, default_strong, false)?),
                    neg_rhs,
                })
            } else {
                Ok(NormProp::FollowedBy {
                    overlapped,
                    nfa_lhs: NfaSeq::from_seq(lhs),
                    rhs: Box::new(norm_prop(rhs, true, default_strong, false)?),
                })
            }
        }
        PropExpr::FollowedBy { overlapped, lhs, rhs } => {
            if !neg {
                Ok(NormProp::FollowedBy {
                    overlapped: *overlapped,
                    nfa_lhs: NfaSeq::from_seq(lhs),
                    rhs: Box::new(norm_prop(rhs, false, default_strong, false)?),
                })
            } else {
                let neg_rhs = norm_prop(rhs, false, default_strong, false).ok().map(Box::new);
                Ok(NormProp::Implication {
                    overlapped: *overlapped,
                    orig_lhs: Some(lhs.clone()),
                    nfa_lhs: NfaSeq::from_seq(lhs),
                    rhs: Box::new(norm_prop(rhs, true, default_strong, false)?),
                    neg_rhs,
                })
            }
        }
        PropExpr::AcceptOn { reject, cond, prop: inner, .. } => {
            let eff_reject = if neg { !*reject } else { *reject };
            Ok(NormProp::Abort {
                reject: eff_reject,
                cond: *cond,
                prop: Box::new(norm_prop(inner, neg, default_strong, allow_imp)?),
            })
        }
        PropExpr::Nexttime { strong, cycles, prop: inner } => {
            if *cycles > crate::sva::MAX_PROPERTY_SPAN {
                return Err(too_long());
            }
            let eff_strong = if neg { !*strong } else { *strong };
            let inner_np = norm_prop(inner, neg, default_strong, true)?;
            delay_norm_prop(inner_np, CycleRange::exact(*cycles), eff_strong)
        }
        PropExpr::Eventually { strong, range, prop: inner } => {
            if !neg {
                if !*strong && range.max == CycleBound::Unbounded {
                    return Err(prop_name(p).into());
                }
                if *strong && range.min == 0 && range.max == CycleBound::Unbounded {
                    if let Ok(bf) = as_bool_formula(inner, false) {
                        return Ok(NormProp::Until { strong: true, overlapping: false, hold: None, release: bf });
                    }
                }
                let inner_np = norm_prop(inner, false, default_strong, false)?;
                delay_norm_prop(inner_np, *range, *strong)
            } else {
                // `not (s_eventually [range] inner)` = `always [range] (not inner)`:
                bounds_checked(range, "eventually")?;
                match range.max {
                    CycleBound::Unbounded => {
                        let inner_pos = norm_prop(inner, false, true, false)?;
                        match inner_pos {
                            NormProp::Seq { seq, .. } => Ok(NormProp::NotSeq {
                                seq: NfaSeq::Delay { range: *range, lhs: None, rhs: Box::new(seq) },
                                negated_weak: false,
                            }),
                            NormProp::Until { .. } => Err("`until`".into()),
                            _ => Err(prop_name(p).into()),
                        }
                    }
                    CycleBound::Const(_) => {
                        let s = NfaSeq::from_seq(as_seq(p)?.as_ref());
                        Ok(NormProp::NotSeq { seq: s, negated_weak: !default_strong })
                    }
                }
            }
        }
        PropExpr::Always { strong, range, prop: inner } => {
            if !neg {
                let CycleBound::Const(last) = range.max else {
                    if range.min > crate::sva::MAX_PROPERTY_SPAN {
                        return Err(too_long());
                    }
                    if let Ok(bf) = as_bool_formula(inner, false) {
                        if range.min == 0 {
                            return Ok(NormProp::Until {
                                strong: false,
                                overlapping: false,
                                hold: Some(bf),
                                release: BoolFormula::Const(false),
                            });
                        }
                        match bf {
                            BoolFormula::Leaf(e) => {
                                return Ok(NormProp::NotSeq {
                                    seq: NfaSeq::Delay { range: *range, lhs: None, rhs: Box::new(NfaSeq::NotBool(e)) },
                                    negated_weak: false,
                                });
                            }
                            BoolFormula::Not(nb) => {
                                if let BoolFormula::Leaf(e) = *nb {
                                    return Ok(NormProp::NotSeq {
                                        seq: NfaSeq::Delay { range: *range, lhs: None, rhs: Box::new(NfaSeq::Bool(e)) },
                                        negated_weak: false,
                                    });
                                }
                            }
                            _ => {}
                        }
                    }
                    return Err("`always` with no upper bound".into());
                };
                if last > crate::sva::MAX_PROPERTY_SPAN || last < range.min {
                    return Err(too_long());
                }
                if range.min == last {
                    let inner_np = norm_prop(inner, false, default_strong, false)?;
                    return delay_norm_prop(inner_np, CycleRange::exact(range.min), *strong);
                }
                let s = NfaSeq::from_seq(as_seq(p)?.as_ref());
                Ok(NormProp::Seq { seq: s, strong: default_strong })
            } else {
                // `not (always [range] inner)` = `s_eventually [range] (not inner)`:
                bounds_checked(range, "always")?;
                let eff_strong = !*strong;
                if !eff_strong && range.max == CycleBound::Unbounded {
                    return Err("`eventually`".into());
                }
                if eff_strong && range.min == 0 && range.max == CycleBound::Unbounded {
                    if let Ok(bf) = as_bool_formula(inner, true) {
                        return Ok(NormProp::Until { strong: true, overlapping: false, hold: None, release: bf });
                    }
                }
                let inner_np = norm_prop(inner, true, default_strong, false)?;
                delay_norm_prop(inner_np, *range, eff_strong)
            }
        }
        PropExpr::Until { strong, overlapping, lhs, rhs } => {
            let l_bf = as_bool_formula(lhs, false)?;
            let r_bf = as_bool_formula(rhs, false)?;
            if !neg {
                Ok(NormProp::Until { strong: *strong, overlapping: *overlapping, hold: Some(l_bf), release: r_bf })
            } else {
                let nl = BoolFormula::Not(Box::new(l_bf));
                let nr = BoolFormula::Not(Box::new(r_bf));
                if !*overlapping {
                    let both_neg = BoolFormula::And(Box::new(nl), Box::new(nr.clone()));
                    Ok(NormProp::Until { strong: !*strong, overlapping: true, hold: Some(nr), release: both_neg })
                } else {
                    Ok(NormProp::Until { strong: !*strong, overlapping: false, hold: Some(nr), release: nl })
                }
            }
        }
        other => Err(prop_name(other).into()),
    }
}

pub(crate) fn peel_aborts(mut np: NormProp) -> (Vec<AbortSpec>, NormProp) {
    let mut aborts = Vec::new();
    while let NormProp::Abort { reject, cond, prop } = np {
        aborts.push(AbortSpec { reject, cond });
        np = *prop;
    }
    (aborts, np)
}

pub(super) fn to_pos_seq(np: NormProp) -> Result<(NfaSeq, bool), String> {
    match np {
        NormProp::Seq { seq, strong } => Ok((seq, strong)),
        NormProp::NotSeq { seq, negated_weak: true } => {
            let st = seq.has_unbounded_wait();
            Ok((NfaSeq::NotWeak(Box::new(seq)), st))
        }
        NormProp::NotSeq { seq, negated_weak: false } if !seq.has_unbounded_wait() => {
            Ok((NfaSeq::NotWeak(Box::new(seq)), false))
        }
        NormProp::Until { hold, .. } => Err(if hold.is_some() { "`until`" } else { "`s_eventually`" }.into()),
        _ => Err("nested property operator with unbounded liveness or abort".into()),
    }
}

pub(crate) fn reduce_norm_prop(
    nl: &Netlist,
    leaves: &[Option<ValueId>],
    np: NormProp,
    for_cover: bool,
) -> Result<NormProp, String> {
    match np {
        NormProp::FollowedBy { overlapped, nfa_lhs, rhs } => {
            reduce_followed_by(nl, leaves, overlapped, nfa_lhs, *rhs, for_cover)
        }
        NormProp::Implication { overlapped, nfa_lhs, neg_rhs: Some(nr), .. } => {
            let bad = reduce_followed_by(nl, leaves, overlapped, nfa_lhs, *nr, for_cover)?;
            match bad {
                NormProp::Seq { seq, strong } => Ok(NormProp::NotSeq { seq, negated_weak: !strong }),
                _ => Err("an implication inside another property operator".into()),
            }
        }
        NormProp::Delay { range, strong, inner } => {
            let red = reduce_norm_prop(nl, leaves, *inner, for_cover)?;
            delay_norm_prop(red, range, strong)
        }
        NormProp::And(a, b) => {
            let ra = reduce_norm_prop(nl, leaves, *a, for_cover)?;
            let rb = reduce_norm_prop(nl, leaves, *b, for_cover)?;
            match (ra, rb) {
                (NormProp::NotSeq { seq: s1, negated_weak: nw1 }, NormProp::NotSeq { seq: s2, negated_weak: nw2 })
                    if (nw1 && s1.has_unbounded_wait()) == (nw2 && s2.has_unbounded_wait()) =>
                {
                    let eff_nw = nw1 && s1.has_unbounded_wait();
                    Ok(NormProp::NotSeq { seq: NfaSeq::Or(Box::new(s1), Box::new(s2)), negated_weak: eff_nw })
                }
                (x, y) => {
                    let (s1, st1) = to_pos_seq(x)?;
                    let (s2, st2) = to_pos_seq(y)?;
                    if st1 != st2 {
                        return Err("cannot combine strong and weak sequences with `and`".into());
                    }
                    Ok(NormProp::Seq { seq: NfaSeq::And(Box::new(s1), Box::new(s2)), strong: st1 })
                }
            }
        }
        NormProp::Or(a, b) => {
            let ra = reduce_norm_prop(nl, leaves, *a, for_cover)?;
            let rb = reduce_norm_prop(nl, leaves, *b, for_cover)?;
            match (ra, rb) {
                (NormProp::Seq { seq: s1, strong: st1 }, NormProp::Seq { seq: s2, strong: st2 }) => {
                    if st1 != st2 {
                        return Err("cannot combine strong and weak sequences with `or`".into());
                    }
                    Ok(NormProp::Seq { seq: NfaSeq::Or(Box::new(s1), Box::new(s2)), strong: st1 })
                }
                (NormProp::NotSeq { seq: s1, negated_weak: nw1 }, NormProp::NotSeq { seq: s2, negated_weak: nw2 })
                    if (nw1 && s1.has_unbounded_wait()) == (nw2 && s2.has_unbounded_wait()) =>
                {
                    let eff_nw = nw1 && s1.has_unbounded_wait();
                    Ok(NormProp::NotSeq { seq: NfaSeq::And(Box::new(s1), Box::new(s2)), negated_weak: eff_nw })
                }
                (x, y) => {
                    let (s1, st1) = to_pos_seq(x)?;
                    let (s2, st2) = to_pos_seq(y)?;
                    if st1 != st2 {
                        return Err("cannot combine strong and weak sequences with `or`".into());
                    }
                    Ok(NormProp::Seq { seq: NfaSeq::Or(Box::new(s1), Box::new(s2)), strong: st1 })
                }
            }
        }
        other => Ok(other),
    }
}

/// Resolves `FollowedBy` chains over sequences/complement-DFAs into a single `NormProp::Seq`.
pub(super) fn reduce_followed_by(
    nl: &Netlist,
    leaves: &[Option<ValueId>],
    overlapped: bool,
    nfa_lhs: NfaSeq,
    rhs: NormProp,
    for_cover: bool,
) -> Result<NormProp, String> {
    let mut lb = SeqNfaBuilder::new(nl, leaves, MAX_NFA_STATES);
    let linj = lb.pool.var(GVar::Inject)?;
    let lf = lb.build(&nfa_lhs, linj, 0, false)?;
    let ant_has_match = if overlapped {
        lf.min_nonempty_len.is_some() && lf.end_now != Guard::False
    } else {
        lf.accepts_empty || (lf.min_nonempty_len.is_some() && lf.end_now != Guard::False)
    };
    if !ant_has_match {
        return Err("an antecedent that has no match".into());
    }

    let resolved_rhs = match rhs {
        NormProp::FollowedBy { overlapped: inner_ov, nfa_lhs: inner_l, rhs: inner_r } => {
            reduce_followed_by(nl, leaves, inner_ov, inner_l, *inner_r, for_cover)?
        }
        NormProp::Implication { .. } | NormProp::And(..) | NormProp::Or(..) | NormProp::Delay { .. } => {
            reduce_norm_prop(nl, leaves, rhs, for_cover)?
        }
        NormProp::Until { hold: Some(_), .. } if for_cover => {
            return Err("a cover of `until`".into());
        }
        // In `cover property ((a ##1 b) #-# s_eventually done)` (or `assert`), `Until { hold: None, release: Leaf(e) }`
        // is `strong(##[0:$] e)`!
        NormProp::Until { strong: true, overlapping: false, hold: None, release: BoolFormula::Leaf(e) } => {
            NormProp::Seq {
                seq: NfaSeq::Delay { range: CycleRange::unbounded(0), lhs: None, rhs: Box::new(NfaSeq::Bool(e)) },
                strong: true,
            }
        }
        NormProp::Until { strong: true, overlapping: false, hold: None, release: BoolFormula::Not(inner) }
            if matches!(*inner, BoolFormula::Leaf(_)) =>
        {
            let BoolFormula::Leaf(e) = *inner else { unreachable!() };
            NormProp::Seq {
                seq: NfaSeq::Delay { range: CycleRange::unbounded(0), lhs: None, rhs: Box::new(NfaSeq::NotBool(e)) },
                strong: true,
            }
        }
        other => other,
    };

    let (r_seq, r_strong) = match resolved_rhs {
        NormProp::Seq { seq, strong } => (seq, strong),
        NormProp::NotSeq { seq, negated_weak: true } => (NfaSeq::NotWeak(Box::new(seq)), true),
        NormProp::NotSeq { seq, negated_weak: false } if !seq.has_unbounded_wait() => {
            (NfaSeq::NotWeak(Box::new(seq)), false)
        }
        NormProp::Until { hold, .. } => {
            return Err(if hold.is_some() {
                "followed-by (#-#, #=#) before `until`".into()
            } else {
                "followed-by (#-#, #=#) before `s_eventually`".into()
            });
        }
        _ => return Err("followed-by (#-#, #=#) with nested abort or implication".into()),
    };

    let mut rb = SeqNfaBuilder::new(nl, leaves, MAX_NFA_STATES);
    let rinj = rb.pool.var(GVar::Inject)?;
    let rf = rb.build(&r_seq, rinj, 0, true)?;
    if rf.accepts_empty {
        return Err("a sequence that admits an empty match, used as a property".into());
    }
    if rf.min_nonempty_len.is_none() || rf.end_now == Guard::False {
        return Err("a sequence that has no match, used as a property".into());
    }

    let lhs_unbounded = nfa_lhs.has_unbounded_wait();
    if lhs_unbounded && !r_strong && r_seq.has_unbounded_wait() {
        return Err("followed-by (#-#, #=#) with unbounded antecedent and weak unbounded consequent".into());
    }
    let combined = if overlapped {
        NfaSeq::Fusion(Box::new(nfa_lhs.clone()), Box::new(r_seq))
    } else {
        NfaSeq::Delay { range: CycleRange::exact(1), lhs: Some(Box::new(nfa_lhs.clone())), rhs: Box::new(r_seq) }
    };
    let eff_strong = r_strong || lhs_unbounded;
    Ok(NormProp::Seq { seq: combined, strong: eff_strong })
}
