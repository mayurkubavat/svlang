//! Flattening and Pratt precedence-climbing parser for SVA sequences and properties.
//!
//! # Responsibilities
//!
//! - Flattening nested CST `PropertyExpr`/`SeqExpr` chains into [`ChainItem`]
//!   streams (`##` delays, repetition operators, unary/binary temporal operators,
//!   and parenthesized/atomic subexpressions).
//! - Resolving IEEE 1800-2023 Clause 16 operator precedence and associativity,
//!   property `if`/`else` and `case`, and leaf operand lookup (formal
//!   substitutions, named sequences/properties/`let`, or boolean expressions).

use sv_syntax::{Child, NodeId, SyntaxKind};

use crate::expr::ExprId;
use sv_ir::Loc;

use super::{CycleBound, CycleRange, PropExpr, SeqExpr, SvaBindCtx, SvaBinder, SvaClock, SvaValue};

#[derive(Clone, Debug)]
enum PrefixPropOp {
    Not,
    Nexttime { strong: bool, cycles: u32 },
    Always { strong: bool, range: CycleRange },
    Eventually { strong: bool, range: CycleRange },
    AcceptOn { sync: bool, reject: bool, cond: ExprId },
}

impl PrefixPropOp {
    fn prefix_bp(&self) -> u8 {
        match self {
            Self::Not => 55,
            Self::Nexttime { .. } => 24,
            Self::Always { .. } | Self::Eventually { .. } => 8,
            Self::AcceptOn { .. } => 5,
        }
    }
}

#[derive(Clone, Debug)]
enum ChainItem<'t> {
    Delay(CycleRange, Loc),
    PrefixOp(PrefixPropOp, Loc),
    BinOp(&'t str, Loc),
    Atom(NodeId, Vec<NodeId>),
}

impl<'a> SvaBinder<'a> {
    /// Binds a top-level `PropertyExpr` specification with optional leading clock and `disable iff`.
    pub(super) fn bind_property_spec(
        &mut self,
        prop_spec: NodeId,
        ctx: SvaBindCtx<'_>,
    ) -> Option<(Option<SvaClock>, Option<ExprId>, PropExpr)> {
        let SvaBindCtx { tree_idx, inst_id, scope_prefix, gen_consts, substs, .. } = ctx;
        let t = self.tree(tree_idx);
        let mut clock = None;
        if let Some(tc) = t.child(prop_spec, SyntaxKind::TimingControl) {
            clock = Some(self.bind_clock_timing(tc, ctx, 0)?);
        }
        let mut disable_iff = None;
        if let Some(di) = t.child(prop_spec, SyntaxKind::DisableIff) {
            if let Some(pe) = Self::expr_kids(t, di).into_iter().next() {
                disable_iff = Some(self.bind_bool_expr(tree_idx, pe, inst_id, scope_prefix, gen_consts, substs)?);
            }
        }
        let loc = self.loc_of(tree_idx, prop_spec);
        let Some(seq_node) = t.child(prop_spec, SyntaxKind::SequenceExpr) else {
            self.err(loc, "missing property expression");
            return None;
        };
        let val = self.bind_seq_or_prop(seq_node, ctx)?;
        match val {
            SvaValue::Seq(s) => Some((clock, disable_iff, PropExpr::Seq(s))),
            SvaValue::Prop { prop, disable_iff: inner_dis } => {
                if inner_dis.is_some() && disable_iff.is_some() {
                    self.err(loc, "`disable iff` is only legal at the top level of a property");
                    return None;
                }
                Some((clock, disable_iff.or(inner_dis), prop))
            }
        }
    }

    /// Binds an SVA sequence or property expression node into a [`SvaValue`].
    pub(super) fn bind_seq_or_prop(&mut self, node: NodeId, ctx: SvaBindCtx<'_>) -> Option<SvaValue> {
        let SvaBindCtx { tree_idx, inst_id, scope_prefix, gen_consts, substs, .. } = ctx;
        let t = self.tree(tree_idx);
        if matches!(t.kind(node), SyntaxKind::RangeList | SyntaxKind::DistItem) {
            let loc = self.loc_of(tree_idx, node);
            self.err(loc, "dist expressions in assertions are unsupported");
            return None;
        }
        if t.kind(node) != SyntaxKind::SequenceExpr {
            let e = self.bind_bool_expr(tree_idx, node, inst_id, scope_prefix, gen_consts, substs)?;
            return Some(SvaValue::Seq(SeqExpr::Bool(e)));
        }

        let loc = self.loc_of(tree_idx, node);
        let mut chain: Vec<ChainItem<'a>> = Vec::new();
        self.flatten_chain(node, ctx, &mut chain)?;
        if chain.is_empty() {
            self.err(loc, "empty SVA sequence or property expression");
            return None;
        }
        let mut cursor = 0usize;
        let val = self.parse_chain(&chain, &mut cursor, 0, ctx)?;
        if cursor < chain.len() {
            let tail_loc = self.chain_item_loc(&chain[cursor], tree_idx);
            self.err(tail_loc, "unexpected trailing SVA expression or operator");
            return None;
        }
        Some(val)
    }

    /// Returns the source [`Loc`] associated with a [`ChainItem`].
    fn chain_item_loc(&mut self, item: &ChainItem<'_>, tree_idx: usize) -> Loc {
        match *item {
            ChainItem::Delay(_, loc) | ChainItem::PrefixOp(_, loc) | ChainItem::BinOp(_, loc) => loc,
            ChainItem::Atom(n, _) => self.loc_of(tree_idx, n),
        }
    }

    /// Flattens a nested CST sequence/property expression into a linear [`ChainItem`] sequence.
    fn flatten_chain(&mut self, node: NodeId, ctx: SvaBindCtx<'_>, chain: &mut Vec<ChainItem<'a>>) -> Option<()> {
        let SvaBindCtx { tree_idx, inst_id, scope_prefix, gen_consts, substs, .. } = ctx;
        let t = self.tree(tree_idx);
        let kids = Self::expr_kids(t, node);
        let own: Vec<&str> = t.own_token_texts(node).collect();

        if own.contains(&"dist")
            || kids.iter().any(|&c| matches!(t.kind(c), SyntaxKind::RangeList | SyntaxKind::DistItem))
        {
            let dloc = self.loc_of(tree_idx, node);
            self.err(dloc, "dist expressions in assertions are unsupported");
            return None;
        }

        // 1. Greedy unary prefix property operators (`PROP_UNARY` and `ACCEPT_ON`) flatten into `PrefixOp`
        // followed by their trailing `SequenceExpr` so Pratt `parse_chain` applies IEEE 1800 Table 16-1 precedence.
        if let Some(&first_tok) = own.first() {
            match first_tok {
                "not" => {
                    let loc = self.loc_of(tree_idx, node);
                    let inner = *kids.last()?;
                    chain.push(ChainItem::PrefixOp(PrefixPropOp::Not, loc));
                    return self.flatten_chain(inner, ctx, chain);
                }
                "nexttime" | "s_nexttime" => {
                    let loc = self.loc_of(tree_idx, node);
                    let strong = first_tok == "s_nexttime";
                    let cycles = match t.child(node, SyntaxKind::Repetition) {
                        Some(rep) => {
                            let rloc = self.loc_of(tree_idx, rep);
                            let own_rep: Vec<&str> = t.own_token_texts(rep).collect();
                            if own_rep.contains(&":")
                                || own_rep.contains(&"$")
                                || own_rep.contains(&"*")
                                || own_rep.contains(&"+")
                            {
                                self.err(
                                    rloc,
                                    format!("'{first_tok}' requires a single constant cycle count, not a range"),
                                );
                                return None;
                            }
                            let r = self.eval_cycle_range(tree_idx, rep, inst_id, scope_prefix, gen_consts, substs)?;
                            if r.max != CycleBound::Const(r.min) {
                                self.err(
                                    rloc,
                                    format!("'{first_tok}' requires a single constant cycle count, not a range"),
                                );
                                return None;
                            }
                            r.min
                        }
                        None => 1,
                    };
                    let inner = *kids.iter().rfind(|&&c| t.kind(c) == SyntaxKind::SequenceExpr)?;
                    chain.push(ChainItem::PrefixOp(PrefixPropOp::Nexttime { strong, cycles }, loc));
                    return self.flatten_chain(inner, ctx, chain);
                }
                "always" | "s_always" | "eventually" | "s_eventually" => {
                    let loc = self.loc_of(tree_idx, node);
                    let strong = first_tok.starts_with("s_");
                    let is_always = first_tok.ends_with("always");
                    // IEEE 1800-2023 §16.12.11 (`s_always`) & §16.12.13 (weak `eventually`)
                    // require a bounded `constant_range` `[m:n]` (no bare form and no `$`).
                    let requires_bounded = (is_always && strong) || (!is_always && !strong);
                    let range = match t.child(node, SyntaxKind::Repetition) {
                        Some(rep) => {
                            let rtoks: Vec<&str> = t.own_token_texts(rep).collect();
                            if requires_bounded && !rtoks.contains(&":") {
                                let rloc = self.loc_of(tree_idx, rep);
                                self.err(rloc, format!("'{first_tok}' requires a bounded constant range '[m:n]'"));
                                return None;
                            }
                            let r = self.eval_cycle_range(tree_idx, rep, inst_id, scope_prefix, gen_consts, substs)?;
                            if requires_bounded && r.max == CycleBound::Unbounded {
                                let rloc = self.loc_of(tree_idx, rep);
                                self.err(rloc, format!("'{first_tok}' cannot have an unbounded range '$'"));
                                return None;
                            }
                            r
                        }
                        None => {
                            if requires_bounded {
                                self.err(loc, format!("'{first_tok}' requires a bounded constant range '[m:n]'"));
                                return None;
                            }
                            CycleRange::unbounded(0)
                        }
                    };
                    let inner = *kids.iter().rfind(|&&c| t.kind(c) == SyntaxKind::SequenceExpr)?;
                    let op = if is_always {
                        PrefixPropOp::Always { strong, range }
                    } else {
                        PrefixPropOp::Eventually { strong, range }
                    };
                    chain.push(ChainItem::PrefixOp(op, loc));
                    return self.flatten_chain(inner, ctx, chain);
                }
                "accept_on" | "reject_on" | "sync_accept_on" | "sync_reject_on" => {
                    let loc = self.loc_of(tree_idx, node);
                    let sync = first_tok.starts_with("sync_");
                    let reject = first_tok.contains("reject");
                    let cond_node = *kids.first()?;
                    let cond = self.bind_bool_expr(tree_idx, cond_node, inst_id, scope_prefix, gen_consts, substs)?;
                    let inner = *kids.last()?;
                    chain.push(ChainItem::PrefixOp(PrefixPropOp::AcceptOn { sync, reject, cond }, loc));
                    return self.flatten_chain(inner, ctx, chain);
                }
                "strong" | "weak" if own.contains(&"(") => {
                    chain.push(ChainItem::Atom(node, Vec::new()));
                    return Some(());
                }
                "first_match" | "if" | "case" | "(" | "posedge" | "negedge" | "edge" => {
                    chain.push(ChainItem::Atom(node, Vec::new()));
                    return Some(());
                }
                _ => {}
            }
        }

        // 2. Self-contained clocked operand `@(posedge clk) prop_or_seq`.
        if kids.len() == 2
            && t.kind(kids[0]) == SyntaxKind::TimingControl
            && t.kind(kids[1]) == SyntaxKind::SequenceExpr
            && !t.bare_text(kids[0]).trim_start().starts_with("##")
        {
            chain.push(ChainItem::Atom(node, Vec::new()));
            return Some(());
        }

        // 3. Leaf expression operand (`SequenceExpr` wrapping a non-`SequenceExpr` CST expression node).
        if own.is_empty()
            && kids.len() == 1
            && !matches!(t.kind(kids[0]), SyntaxKind::SequenceExpr | SyntaxKind::TimingControl)
        {
            chain.push(ChainItem::Atom(node, Vec::new()));
            return Some(());
        }

        // 4. `property_expr` chain of `TimingControl(##...)`, operand `SequenceExpr`s, postfix `Repetition`s, and binary ops.
        let raw_children = &t.node(node).children;
        for (idx, ch) in raw_children.iter().enumerate() {
            match *ch {
                Child::Token(ti) => {
                    let tok = &t.tokens[ti as usize];
                    if tok.kind.is_trivia() {
                        continue;
                    }
                    let txt = &*tok.text;
                    let loc = self.loc_of_tok(tree_idx, ti);
                    if is_sva_binary_op(txt) {
                        chain.push(ChainItem::BinOp(txt, loc));
                    } else {
                        self.err(loc, format!("unexpected token '{txt}' in SVA expression"));
                        return None;
                    }
                }
                Child::Node(c) => {
                    match t.kind(c) {
                        SyntaxKind::Attribute => {}
                        SyntaxKind::RangeList | SyntaxKind::DistItem => {
                            let loc = self.loc_of(tree_idx, c);
                            self.err(loc, "dist expressions in assertions are unsupported");
                            return None;
                        }
                        SyntaxKind::TimingControl => {
                            let loc = self.loc_of(tree_idx, c);
                            let r = self.eval_delay_timing(tree_idx, c, inst_id, scope_prefix, gen_consts, substs)?;
                            chain.push(ChainItem::Delay(r, loc));
                        }
                        SyntaxKind::Repetition => {
                            if let Some(ChainItem::Atom(_, reps)) = chain.last_mut() {
                                reps.push(c);
                            } else {
                                let loc = self.loc_of(tree_idx, c);
                                self.err(loc, "repetition can only apply to a sequence operand");
                                return None;
                            }
                        }
                        SyntaxKind::SequenceExpr => {
                            let followed_by_rep = raw_children[(idx + 1)..]
                            .iter()
                            .find(|next_ch| match **next_ch {
                                Child::Token(ti) => !t.tokens[ti as usize].kind.is_trivia(),
                                Child::Node(nc) => t.kind(nc) != SyntaxKind::Attribute,
                            })
                            .is_some_and(|next_ch| matches!(*next_ch, Child::Node(nc) if t.kind(nc) == SyntaxKind::Repetition));
                            if followed_by_rep {
                                chain.push(ChainItem::Atom(c, Vec::new()));
                            } else {
                                self.flatten_chain(c, ctx, chain)?;
                            }
                        }
                        _ => {
                            chain.push(ChainItem::Atom(c, Vec::new()));
                        }
                    }
                }
            }
        }
        Some(())
    }

    /// Binds a single atomic sequence/property node (parenthesized, clocked, `if`/`case`, or leaf).
    fn bind_atom_node(&mut self, node: NodeId, ctx: SvaBindCtx<'_>) -> Option<SvaValue> {
        let SvaBindCtx { tree_idx, inst_id, scope_prefix, gen_consts, substs, .. } = ctx;
        let t = self.tree(tree_idx);
        if t.kind(node) != SyntaxKind::SequenceExpr {
            let e = self.bind_bool_expr(tree_idx, node, inst_id, scope_prefix, gen_consts, substs)?;
            return Some(SvaValue::Seq(SeqExpr::Bool(e)));
        }

        let kids = Self::expr_kids(t, node);
        let own: Vec<&str> = t.own_token_texts(node).collect();
        let loc = self.loc_of(tree_idx, node);

        if own.contains(&"dist")
            || kids.iter().any(|&c| matches!(t.kind(c), SyntaxKind::RangeList | SyntaxKind::DistItem))
        {
            let dloc = self.loc_of(tree_idx, node);
            self.err(dloc, "dist expressions in assertions are unsupported");
            return None;
        }

        if let Some(&first_tok) = own.first() {
            match first_tok {
                "strong" | "weak" if own.contains(&"(") => {
                    let inner = *kids.iter().find(|&&c| t.kind(c) == SyntaxKind::SequenceExpr)?;
                    let v = self.bind_seq_or_prop(inner, ctx)?;
                    let seq = match v.into_seq() {
                        Ok(s) => s,
                        Err(msg) => {
                            self.err(loc, msg);
                            return None;
                        }
                    };
                    return Some(SvaValue::Prop {
                        prop: if first_tok == "strong" { PropExpr::Strong(seq) } else { PropExpr::Weak(seq) },
                        disable_iff: None,
                    });
                }
                "first_match" => {
                    let inner = *kids.first()?;
                    let v = self.bind_seq_or_prop(inner, ctx)?;
                    let mut seq = match v.into_seq() {
                        Ok(s) => s,
                        Err(msg) => {
                            self.err(loc, msg);
                            return None;
                        }
                    };
                    if kids.len() > 1 {
                        let (assigns, calls) =
                            self.bind_sva_match_items(tree_idx, &kids[1..], inst_id, scope_prefix, gen_consts, substs)?;
                        seq = SeqExpr::MatchItems { seq: Box::new(seq), assigns, calls };
                    }
                    return Some(SvaValue::Seq(SeqExpr::FirstMatch(Box::new(seq))));
                }
                "if" => {
                    let cond_node = *kids.first()?;
                    let cond = self.bind_bool_expr(tree_idx, cond_node, inst_id, scope_prefix, gen_consts, substs)?;
                    let seq_kids: Vec<NodeId> =
                        kids.iter().copied().skip(1).filter(|&c| t.kind(c) == SyntaxKind::SequenceExpr).collect();
                    let then_node = *seq_kids.first()?;
                    let then_loc = self.loc_of(tree_idx, then_node);
                    let then_val = self.bind_seq_or_prop(then_node, ctx)?;
                    let then_prop = self.unwrap_sub_prop(then_val, then_loc)?;
                    let else_prop = if let Some(&el) = seq_kids.get(1) {
                        let el_loc = self.loc_of(tree_idx, el);
                        let el_val = self.bind_seq_or_prop(el, ctx)?;
                        Some(Box::new(self.unwrap_sub_prop(el_val, el_loc)?))
                    } else {
                        None
                    };
                    return Some(SvaValue::Prop {
                        prop: PropExpr::IfElse { cond, then_prop: Box::new(then_prop), else_prop },
                        disable_iff: None,
                    });
                }
                "case" => {
                    return self.bind_property_case(node, ctx);
                }
                "(" => {
                    let inner = *kids.first()?;
                    let v = self.bind_seq_or_prop(inner, ctx)?;
                    if kids.len() > 1 {
                        let seq = match v.into_seq() {
                            Ok(s) => s,
                            Err(msg) => {
                                self.err(loc, msg);
                                return None;
                            }
                        };
                        let (assigns, calls) =
                            self.bind_sva_match_items(tree_idx, &kids[1..], inst_id, scope_prefix, gen_consts, substs)?;
                        return Some(SvaValue::Seq(SeqExpr::MatchItems { seq: Box::new(seq), assigns, calls }));
                    }
                    return Some(v);
                }
                "posedge" | "negedge" | "edge" => {
                    self.err(loc, format!("unexpected event keyword '{first_tok}' outside clocking event"));
                    return None;
                }
                _ => {
                    // A prefix unary operator wrapped directly inside postfix repetition (`(not a)` vs ungrouped)
                    // delegates back to `bind_seq_or_prop`.
                    return self.bind_seq_or_prop(node, ctx);
                }
            }
        }

        // Clocked operand `@(posedge clk) prop_or_seq`.
        if kids.len() == 2
            && t.kind(kids[0]) == SyntaxKind::TimingControl
            && t.kind(kids[1]) == SyntaxKind::SequenceExpr
            && !t.bare_text(kids[0]).trim_start().starts_with("##")
        {
            let clk = self.bind_clock_timing(kids[0], ctx, 0)?;
            let inner_loc = self.loc_of(tree_idx, kids[1]);
            let inner = self.bind_seq_or_prop(kids[1], ctx)?;
            return Some(match inner {
                SvaValue::Seq(s) => SvaValue::Seq(SeqExpr::Clocked { clock: clk, seq: Box::new(s) }),
                other => {
                    let p = self.unwrap_sub_prop(other, inner_loc)?;
                    SvaValue::Prop { prop: PropExpr::Clocked { clock: clk, prop: Box::new(p) }, disable_iff: None }
                }
            });
        }

        // Leaf expression operand (`SequenceExpr` wrapping a non-`SequenceExpr` CST expression node).
        if kids.len() == 1 && !matches!(t.kind(kids[0]), SyntaxKind::SequenceExpr | SyntaxKind::TimingControl) {
            return self.bind_leaf_operand(kids[0], ctx);
        }

        self.bind_seq_or_prop(node, ctx)
    }

    /// Precedence-climbing parser over a flattened [`ChainItem`] stream.
    fn parse_chain(
        &mut self,
        chain: &[ChainItem<'_>],
        cursor: &mut usize,
        min_bp: u8,
        ctx: SvaBindCtx<'_>,
    ) -> Option<SvaValue> {
        let SvaBindCtx { tree_idx, inst_id, scope_prefix, gen_consts, substs, .. } = ctx;
        let first = chain.get(*cursor)?.clone();
        *cursor += 1;
        let mut lhs = match first {
            ChainItem::Delay(range, loc) => {
                let rhs_val = self.parse_chain(chain, cursor, 81, ctx)?;
                let rhs_seq = match rhs_val.into_seq() {
                    Ok(s) => s,
                    Err(msg) => {
                        self.err(loc, msg);
                        return None;
                    }
                };
                SvaValue::Seq(SeqExpr::Delay { range, lhs: None, rhs: Box::new(rhs_seq) })
            }
            ChainItem::PrefixOp(op, loc) => {
                let p_bp = op.prefix_bp();
                let rhs_val = self.parse_chain(chain, cursor, p_bp, ctx)?;
                let inner_prop = self.unwrap_sub_prop(rhs_val, loc)?;
                let prop = match op {
                    PrefixPropOp::Not => PropExpr::Not(Box::new(inner_prop)),
                    PrefixPropOp::Nexttime { strong, cycles } => {
                        PropExpr::Nexttime { strong, cycles, prop: Box::new(inner_prop) }
                    }
                    PrefixPropOp::Always { strong, range } => {
                        PropExpr::Always { strong, range, prop: Box::new(inner_prop) }
                    }
                    PrefixPropOp::Eventually { strong, range } => {
                        PropExpr::Eventually { strong, range, prop: Box::new(inner_prop) }
                    }
                    PrefixPropOp::AcceptOn { sync, reject, cond } => {
                        PropExpr::AcceptOn { sync, reject, cond, prop: Box::new(inner_prop) }
                    }
                };
                SvaValue::Prop { prop, disable_iff: None }
            }
            ChainItem::Atom(op_node, reps) => {
                let mut val = self.bind_atom_node(op_node, ctx)?;
                for rep in reps {
                    let loc = self.loc_of(tree_idx, rep);
                    let seq = match val.into_seq() {
                        Ok(s) => s,
                        Err(msg) => {
                            self.err(loc, msg);
                            return None;
                        }
                    };
                    let (kind, range) =
                        self.eval_repetition(tree_idx, rep, inst_id, scope_prefix, gen_consts, substs)?;
                    val = SvaValue::Seq(SeqExpr::Repeat { kind, range, seq: Box::new(seq) });
                }
                val
            }
            ChainItem::BinOp(op, loc) => {
                self.err(loc, format!("unexpected SVA binary operator '{op}'"));
                return None;
            }
        };

        while let Some(next) = chain.get(*cursor) {
            let (l_bp, r_bp) = match next {
                ChainItem::Delay(_, _) => (80u8, 81u8),
                ChainItem::BinOp(op, _) => sva_infix_bp(op),
                ChainItem::Atom(_, _) | ChainItem::PrefixOp(_, _) => break,
            };
            if l_bp < min_bp {
                break;
            }
            let op_item = next.clone();
            *cursor += 1;
            let rhs = self.parse_chain(chain, cursor, r_bp, ctx)?;
            lhs = match op_item {
                ChainItem::Delay(range, loc) => {
                    let l_seq = match lhs.into_seq() {
                        Ok(s) => s,
                        Err(msg) => {
                            self.err(loc, msg);
                            return None;
                        }
                    };
                    let r_seq = match rhs.into_seq() {
                        Ok(s) => s,
                        Err(msg) => {
                            self.err(loc, msg);
                            return None;
                        }
                    };
                    if range.min == 0 && range.max == CycleBound::Const(0) {
                        SvaValue::Seq(SeqExpr::Fusion(Box::new(l_seq), Box::new(r_seq)))
                    } else {
                        SvaValue::Seq(SeqExpr::Delay { range, lhs: Some(Box::new(l_seq)), rhs: Box::new(r_seq) })
                    }
                }
                ChainItem::BinOp(op, loc) => self.combine_binop(op, lhs, rhs, loc)?,
                ChainItem::Atom(_, _) | ChainItem::PrefixOp(_, _) => unreachable!(),
            };
        }
        Some(lhs)
    }

    fn combine_binop(&mut self, op: &str, lhs: SvaValue, rhs: SvaValue, loc: Loc) -> Option<SvaValue> {
        match op {
            "throughout" => {
                let l_seq = match lhs.into_seq() {
                    Ok(s) => s,
                    Err(msg) => {
                        self.err(loc, msg);
                        return None;
                    }
                };
                let SeqExpr::Bool(cond) = l_seq else {
                    self.err(loc, "left operand of 'throughout' must be a boolean expression");
                    return None;
                };
                let r_seq = match rhs.into_seq() {
                    Ok(s) => s,
                    Err(msg) => {
                        self.err(loc, msg);
                        return None;
                    }
                };
                Some(SvaValue::Seq(SeqExpr::Throughout { cond, seq: Box::new(r_seq) }))
            }
            "within" | "intersect" => {
                let l_seq = match lhs.into_seq() {
                    Ok(s) => s,
                    Err(msg) => {
                        self.err(loc, msg);
                        return None;
                    }
                };
                let r_seq = match rhs.into_seq() {
                    Ok(s) => s,
                    Err(msg) => {
                        self.err(loc, msg);
                        return None;
                    }
                };
                Some(SvaValue::Seq(if op == "within" {
                    SeqExpr::Within(Box::new(l_seq), Box::new(r_seq))
                } else {
                    SeqExpr::Intersect(Box::new(l_seq), Box::new(r_seq))
                }))
            }
            "and" | "or" => match (lhs, rhs) {
                (SvaValue::Seq(a), SvaValue::Seq(b)) => Some(SvaValue::Seq(if op == "and" {
                    SeqExpr::And(Box::new(a), Box::new(b))
                } else {
                    SeqExpr::Or(Box::new(a), Box::new(b))
                })),
                (a, b) => {
                    let pa = self.unwrap_sub_prop(a, loc)?;
                    let pb = self.unwrap_sub_prop(b, loc)?;
                    let prop = if op == "and" {
                        PropExpr::And(Box::new(pa), Box::new(pb))
                    } else {
                        PropExpr::Or(Box::new(pa), Box::new(pb))
                    };
                    Some(SvaValue::Prop { prop, disable_iff: None })
                }
            },
            "|->" | "|=>" | "#-#" | "#=#" => {
                let l_seq = match lhs.into_seq() {
                    Ok(s) => s,
                    Err(msg) => {
                        if msg.contains("disable iff") {
                            self.err(loc, msg);
                        } else {
                            self.err(loc, format!("antecedent of '{op}' must be a sequence, not a property"));
                        }
                        return None;
                    }
                };
                let r_prop = Box::new(self.unwrap_sub_prop(rhs, loc)?);
                let prop = match op {
                    "|->" => PropExpr::OverlappedImplication { lhs: l_seq, rhs: r_prop },
                    "|=>" => PropExpr::NonOverlappedImplication { lhs: l_seq, rhs: r_prop },
                    "#-#" => PropExpr::FollowedBy { overlapped: true, lhs: l_seq, rhs: r_prop },
                    _ => PropExpr::FollowedBy { overlapped: false, lhs: l_seq, rhs: r_prop },
                };
                Some(SvaValue::Prop { prop, disable_iff: None })
            }
            "until" | "s_until" | "until_with" | "s_until_with" => {
                let pa = self.unwrap_sub_prop(lhs, loc)?;
                let pb = self.unwrap_sub_prop(rhs, loc)?;
                Some(SvaValue::Prop {
                    prop: PropExpr::Until {
                        strong: op.starts_with("s_"),
                        overlapping: op.ends_with("_with"),
                        lhs: Box::new(pa),
                        rhs: Box::new(pb),
                    },
                    disable_iff: None,
                })
            }
            "implies" => {
                let pa = self.unwrap_sub_prop(lhs, loc)?;
                let pb = self.unwrap_sub_prop(rhs, loc)?;
                Some(SvaValue::Prop { prop: PropExpr::Implies(Box::new(pa), Box::new(pb)), disable_iff: None })
            }
            "iff" => {
                let pa = self.unwrap_sub_prop(lhs, loc)?;
                let pb = self.unwrap_sub_prop(rhs, loc)?;
                Some(SvaValue::Prop { prop: PropExpr::Iff(Box::new(pa), Box::new(pb)), disable_iff: None })
            }
            _ => {
                self.err(loc, format!("unsupported SVA binary operator '{op}'"));
                None
            }
        }
    }

    /// Binds a leaf operand: formal substitution, named sequence/property/`let`, or boolean expression.
    pub(super) fn bind_leaf_operand(&mut self, mut expr_node: NodeId, ctx: SvaBindCtx<'_>) -> Option<SvaValue> {
        let SvaBindCtx { tree_idx, inst_id, scope_prefix, gen_consts, substs, .. } = ctx;
        let t = self.tree(tree_idx);
        while t.kind(expr_node) == SyntaxKind::ParenExpr {
            let kids = Self::expr_kids(t, expr_node);
            if kids.len() == 1 {
                expr_node = kids[0];
            } else {
                break;
            }
        }

        // 1. Bare or package-qualified identifier: check formal substitution or zero-arg named `sequence`/`property`/`let`.
        if t.kind(expr_node) == SyntaxKind::NameExpr {
            let raw = t.bare_text(expr_node);
            let ident = raw.trim().strip_prefix('\\').unwrap_or(raw.trim());
            if let Some(sub) = substs.get(ident) {
                return Some(sub.sva_val.clone());
            }
            if let Some(target) = self.find_sva_decl(inst_id, scope_prefix, None, ident) {
                return self.expand_sva_decl(target, ctx, None);
            }
        } else if t.kind(expr_node) == SyntaxKind::ScopedExpr {
            let toks: Vec<&str> = t.token_range(expr_node).into_iter().map(|ti| &*t.tokens[ti as usize].text).collect();
            if let [pkg, "::", raw] = toks.as_slice() {
                let ident = raw.strip_prefix('\\').unwrap_or(raw);
                if let Some(target) = self.find_sva_decl(inst_id, scope_prefix, Some(pkg), ident) {
                    return self.expand_sva_decl(target, ctx, None);
                }
            }
        }

        // 2. Call expression `seq_name(a, b)`, `pkg::prop_name(a, b)`, `prop_name(.x(req), .y(ack))`, or `let_name(x)`.
        if t.kind(expr_node) == SyntaxKind::CallExpr {
            let kids = Self::expr_kids(t, expr_node);
            if let Some(&callee) = kids.first() {
                let target: Option<(Option<String>, String)> = match t.kind(callee) {
                    SyntaxKind::NameExpr => {
                        let raw = t.bare_text(callee);
                        Some((None, raw.trim().strip_prefix('\\').unwrap_or(raw.trim()).to_string()))
                    }
                    SyntaxKind::ScopedExpr => {
                        let toks: Vec<&str> =
                            t.token_range(callee).into_iter().map(|ti| &*t.tokens[ti as usize].text).collect();
                        match toks.as_slice() {
                            [pkg, "::", raw] => {
                                Some((Some((*pkg).to_string()), raw.strip_prefix('\\').unwrap_or(raw).to_string()))
                            }
                            _ => None,
                        }
                    }
                    _ => None,
                };
                if let Some((pkg_opt, ident)) = target {
                    if let Some(target) = self.find_sva_decl(inst_id, scope_prefix, pkg_opt.as_deref(), &ident) {
                        let arg_list = t.child(expr_node, SyntaxKind::ArgList);
                        return self.expand_sva_decl(target, ctx, arg_list);
                    }
                }
            }
        }

        let b = self.bind_bool_expr(tree_idx, expr_node, inst_id, scope_prefix, gen_consts, substs)?;
        Some(SvaValue::Seq(SeqExpr::Bool(b)))
    }

    /// Binds an IEEE 1800-2023 `case (sel) ... endcase` property expression.
    fn bind_property_case(&mut self, node: NodeId, ctx: SvaBindCtx<'_>) -> Option<SvaValue> {
        let tree_idx = ctx.tree_idx;
        let t = self.tree(tree_idx);
        let mut items: Vec<(Vec<NodeId>, NodeId)> = Vec::new();
        let mut default_prop: Option<NodeId> = None;
        let mut sel_node: Option<NodeId> = None;
        let mut cur_pats: Vec<NodeId> = Vec::new();
        let mut in_default = false;
        let mut after_colon = false;

        for ch in &t.node(node).children {
            match *ch {
                Child::Token(ti) => {
                    let tok = &t.tokens[ti as usize];
                    if tok.kind.is_trivia() {
                        continue;
                    }
                    match &*tok.text {
                        "default" => in_default = true,
                        ":" => after_colon = true,
                        ";" => {
                            cur_pats.clear();
                            in_default = false;
                            after_colon = false;
                        }
                        _ => {}
                    }
                }
                Child::Node(c) => {
                    if t.kind(c) == SyntaxKind::Attribute {
                        continue;
                    }
                    if sel_node.is_none() {
                        sel_node = Some(c);
                    } else if t.kind(c) == SyntaxKind::SequenceExpr && (after_colon || in_default) {
                        if in_default {
                            default_prop = Some(c);
                        } else {
                            items.push((std::mem::take(&mut cur_pats), c));
                        }
                    } else {
                        cur_pats.push(c);
                    }
                }
            }
        }
        let sel = sel_node?;
        let mut acc: Option<PropExpr> = match default_prop {
            Some(dp) => {
                let dloc = self.loc_of(tree_idx, dp);
                let dval = self.bind_seq_or_prop(dp, ctx)?;
                Some(self.unwrap_sub_prop(dval, dloc)?)
            }
            None => None,
        };
        for (pats, prop_node) in items.into_iter().rev() {
            let ploc = self.loc_of(tree_idx, prop_node);
            let bval = self.bind_seq_or_prop(prop_node, ctx)?;
            let branch_prop = self.unwrap_sub_prop(bval, ploc)?;
            let mut cond_acc: Option<ExprId> = None;
            for pat in pats {
                let eq = self.bind_case_eq(sel, pat, ctx)?;
                cond_acc = Some(match cond_acc {
                    None => eq,
                    Some(prev) => {
                        let loc = self.arena.get(eq).loc;
                        self.arena.alloc(
                            crate::expr::ExprKind::Binary { op: crate::expr::BinaryOp::LogOr, lhs: prev, rhs: eq },
                            crate::elab_ir::RtlType::Integral { width: 1, signed: false, four_state: false },
                            None,
                            loc,
                        )
                    }
                });
            }
            if let Some(cond) = cond_acc {
                acc = Some(PropExpr::IfElse { cond, then_prop: Box::new(branch_prop), else_prop: acc.map(Box::new) });
            }
        }
        acc.map(|prop| SvaValue::Prop { prop, disable_iff: None })
    }

    /// Binds a case-equality comparison `sel === pat` for a property `case` item (IEEE 1800-2023 §16.12.16).
    fn bind_case_eq(&mut self, sel: NodeId, pat: NodeId, ctx: SvaBindCtx<'_>) -> Option<ExprId> {
        let SvaBindCtx { tree_idx, inst_id, scope_prefix, gen_consts, substs, .. } = ctx;
        let (s, p, b_diags) = {
            let mut binder = self.make_expr_binder(inst_id, scope_prefix, gen_consts, substs);
            let s = binder.bind_self(tree_idx, sel);
            let p = binder.bind_self(tree_idx, pat);
            (s, p, binder.diags)
        };
        self.diags.extend(b_diags);
        let (s, p) = (s?, p?);
        let loc = self.arena.get(p).loc;
        let (sw, ss, s4) = self.arena.get(s).ty.integral_shape()?;
        let (pw, ps, p4) = self.arena.get(p).ty.integral_shape()?;
        let cw = sw.max(pw);
        let cs = ss && ps;
        let c4 = s4 || p4;
        let lhs = self.arena.coerce(s, cw, cs, c4, loc);
        let rhs = self.arena.coerce(p, cw, cs, c4, loc);
        Some(self.arena.alloc(
            crate::expr::ExprKind::Binary { op: crate::expr::BinaryOp::CaseEq, lhs, rhs },
            crate::elab_ir::RtlType::Integral { width: 1, signed: false, four_state: false },
            None,
            loc,
        ))
    }
}

fn is_sva_binary_op(tok: &str) -> bool {
    matches!(
        tok,
        "and"
            | "or"
            | "intersect"
            | "throughout"
            | "within"
            | "iff"
            | "until"
            | "s_until"
            | "until_with"
            | "s_until_with"
            | "implies"
            | "|->"
            | "|=>"
            | "#-#"
            | "#=#"
    )
}

/// Returns `(left_bp, right_bp)` per IEEE 1800-2023 Table 16-1 operator precedence.
fn sva_infix_bp(op: &str) -> (u8, u8) {
    match op {
        "throughout" => (71, 70),
        "within" => (65, 66),
        "intersect" => (60, 61),
        "and" => (50, 51),
        "or" => (40, 41),
        "until" | "s_until" | "until_with" | "s_until_with" => (26, 25),
        "|->" | "|=>" | "#-#" | "#=#" => (21, 20),
        "implies" => (16, 15),
        "iff" => (12, 11),
        _ => (1, 2),
    }
}
