//! Generate construct elaboration (`if`, `case`, `for` loops, named/anonymous
//! `genblkN` scopes) and module/generate body item walking.
//!
//! # Responsibilities
//!
//! - Walking body item lists and evaluating generate conditions and loop bounds.
//! - Unrolling `for` generate loops with per-iteration scope isolation and caching.
//! - Managing `genblkN` naming, uninstantiated-branch tracking, and constant evaluation.

use super::*;

impl<'b, 't> Elab<'b, 't> {
    /// The items of an `if` (with its `else if` chain) or `case` generate.
    pub(super) fn branches(&self, c: NodeRef, out: &mut Vec<NodeRef>) {
        let b = self.b;
        let kids = b.children(c);
        if b.kind(c) == IfGenerate {
            out.extend(kids.get(1).copied());
            if let Some(e) = kids.iter().find(|k| b.kind(**k) == ElseClause) {
                if let Some(&item) = b.children(*e).first() {
                    if b.kind(item) == IfGenerate {
                        self.branches(item, out);
                    } else {
                        out.push(item);
                    }
                }
            }
            return;
        }
        let t = b.tree(c);
        let mut after_colon = false;
        for ch in &t.node(c.node).children {
            match *ch {
                sv_syntax::Child::Token(i) => after_colon |= &*t.tokens[i as usize].text == ":",
                sv_syntax::Child::Node(n) if after_colon => {
                    out.push(NodeRef { tree: c.tree, node: n });
                    after_colon = false;
                }
                _ => {}
            }
        }
    }

    /// Every condition, selector and label of the construct evaluates.
    pub(super) fn decided(&self, c: NodeRef, scope: usize, vals: &Vals) -> bool {
        let b = self.b;
        let kids = b.children(c);
        if b.kind(c) == IfGenerate {
            let Some(cond) = kids.first().and_then(|k| self.eval(*k, scope, vals)) else { return false };
            if cond.is_true() {
                return true;
            }
            return match kids.iter().find(|k| b.kind(**k) == ElseClause).and_then(|e| b.children(*e).first().copied()) {
                Some(i) if b.kind(i) == IfGenerate => self.decided(i, scope, vals),
                _ => true,
            };
        }
        let mut items = Vec::new();
        self.branches(c, &mut items);
        kids.iter().filter(|k| !items.contains(k)).all(|k| self.eval(*k, scope, vals).is_some())
    }

    /// The items of a module body or generate block.
    /// Walks a slice of module/generate body items under `ctx`.
    pub(super) fn items(&mut self, items: &[NodeRef], ctx: WalkScope<'_>, vals: &mut Vals) {
        let mut construct = 0;
        self.walk(items, ctx, vals, &mut construct);
    }

    /// Recursively walks body items and generate constructs, advancing `construct` for anonymous `genblkN` names.
    pub(super) fn walk(&mut self, items: &[NodeRef], ctx: WalkScope<'_>, vals: &mut Vals, construct: &mut usize) {
        let WalkScope { path, scope, over: _, body_params, depth } = ctx;
        let b = self.b;
        for &c in items {
            match b.kind(c) {
                ParamDecl => {
                    let own = b.own_tokens(c);
                    if own.contains(&"defparam") {
                        continue;
                    }
                    if own.contains(&"type") {
                        self.record_type_params(c, scope, vals);
                        continue;
                    }
                    let overridable = body_params && own.contains(&"parameter");
                    let pctx = WalkScope { body_params: overridable, ..ctx };
                    self.params(c, b.child(c, DataType), pctx, vals);
                }
                TypedefDecl | NetTypeDecl => {
                    let alias = b.name_of(c).map(|x| x.0);
                    self.record_enums_in(c, scope, vals, alias.clone());
                    if let Some(tname) = alias {
                        self.record_typedef(c, &tname, scope, vals);
                    }
                }
                ImportDecl => self.record_import(c),
                DataDecl => self.record_data_decl(c, scope, vals),
                ModportDecl => {
                    self.record_modport(c);
                    self.push_item(ElabItemKind::ModportDecl, c, vals);
                }
                ProceduralBlock => {
                    self.push_item(ElabItemKind::ProceduralBlock, c, vals);
                    self.elaborate_procedural_checkers(c, path, scope, vals, depth);
                }
                ContinuousAssign => self.push_item(ElabItemKind::ContinuousAssign, c, vals),
                AssertStmt => self.push_item(ElabItemKind::AssertStmt, c, vals),
                ConcurrentAssert => self.push_item(ElabItemKind::ConcurrentAssert, c, vals),
                ClockingDecl => self.push_item(ElabItemKind::ClockingDecl, c, vals),
                DefaultDisable => self.push_item(ElabItemKind::DefaultDisable, c, vals),
                FunctionDecl => self.push_item(ElabItemKind::FunctionDecl, c, vals),
                TaskDecl => self.push_item(ElabItemKind::TaskDecl, c, vals),
                DpiImport => self.push_item(ElabItemKind::DpiImport, c, vals),
                SequenceDecl => self.push_item(ElabItemKind::SequenceDecl, c, vals),
                PropertyDecl => self.push_item(ElabItemKind::PropertyDecl, c, vals),
                LetDecl => self.push_item(ElabItemKind::LetDecl, c, vals),
                GateInst => {
                    self.push_item(ElabItemKind::GateInst, c, vals);
                    self.record_gate_inst(c);
                }
                NetAlias => {
                    self.push_item(ElabItemKind::NetAlias, c, vals);
                    self.record_net_alias(c);
                }
                SpecifyBlock => {
                    self.push_item(ElabItemKind::SpecifyBlock, c, vals);
                    self.record_specify_block(c, scope, vals);
                }
                ElabTask => {
                    if self.uninst == 0 {
                        let toks = b.toks_of(c);
                        let first = toks.first().copied().unwrap_or("");
                        if matches!(first, "$error" | "$fatal") && self.checked.insert(c) {
                            let detail = Self::format_elab_task_msg(b, c);
                            self.diags.push(crate::names::Diag {
                                tree: c.tree,
                                node: c.node,
                                message: if detail.is_empty() {
                                    format!("{first} encountered")
                                } else {
                                    format!("{first} encountered: {detail}")
                                },
                            });
                        }
                    }
                }
                GenerateRegion => self.walk(&b.children(c), ctx, vals, construct),
                BindDirective => {
                    if self.uninst == 0 {
                        self.active_binds.insert(c);
                        self.record_active_bind(c, scope, vals);
                    }
                }
                Instantiation => self.instantiation(c, path, scope, vals, depth),
                LoopGenerate => {
                    *construct += 1;
                    self.loop_gen(c, path, scope, vals, depth, *construct);
                }
                GenerateBlock => {
                    *construct += 1;
                    self.block(c, None, None, ctx, vals, *construct);
                }
                IfGenerate | CaseGenerate => {
                    *construct += 1;
                    let n = *construct;
                    if self.uninst > 0 {
                        let mut all = Vec::new();
                        self.branches(c, &mut all);
                        for item in all {
                            self.block(item, None, None, ctx, vals, n);
                        }
                        continue;
                    }
                    if self.decided(c, scope, vals) {
                        let mut all = Vec::new();
                        self.branches(c, &mut all);
                        self.considered.extend(all);
                    }
                    let mut item = self.choose(c, scope, vals);
                    let mut chain = vec![c];
                    for _ in 0..64 {
                        match item {
                            Some(i) if matches!(b.kind(i), IfGenerate | CaseGenerate) => {
                                chain.push(i);
                                item = self.choose(i, scope, vals)
                            }
                            _ => break,
                        }
                    }
                    if let Some(item) = item {
                        self.taken.insert(item);
                        self.block(item, None, None, ctx, vals, n);
                    }
                    let mut rest = Vec::new();
                    for &k in &chain {
                        self.branches(k, &mut rest);
                    }
                    self.uninst += 1;
                    self.b.sig_off.set(self.b.sig_off.get() + 1);
                    for r in rest {
                        if Some(r) != item && !chain.contains(&r) {
                            self.block(r, None, None, ctx, vals, n);
                        }
                    }
                    self.uninst -= 1;
                    self.b.sig_off.set(self.b.sig_off.get() - 1);
                }
                _ => {}
            }
        }
    }

    /// The item an `if` or `case` generate takes (`None`: none, or unknown).
    pub(super) fn choose(&self, c: NodeRef, scope: usize, vals: &Vals) -> Option<NodeRef> {
        let b = self.b;
        let t = b.tree(c);
        if b.kind(c) == IfGenerate {
            let kids = b.children(c);
            let cond = self.eval(*kids.first()?, scope, vals)?;
            if cond.is_true() {
                return kids.get(1).copied();
            }
            let e = kids.into_iter().find(|k| b.kind(*k) == ElseClause)?;
            let item = *b.children(e).first()?;
            return if b.kind(item) == IfGenerate { self.choose(item, scope, vals) } else { Some(item) };
        }
        let mut kids = b.children(c).into_iter();
        let sel = self.eval(kids.next()?, scope, vals)?;
        let mut labels: Vec<NodeRef> = Vec::new();
        let mut default = false;
        let mut default_item = None;
        let mut after_colon = false;
        for ch in &t.node(c.node).children {
            match *ch {
                sv_syntax::Child::Token(i) => match &*t.tokens[i as usize].text {
                    ":" => after_colon = true,
                    "default" => default = true,
                    _ => {}
                },
                sv_syntax::Child::Node(n) => {
                    let r = NodeRef { tree: c.tree, node: n };
                    if r.node == b.children(c)[0].node {
                        continue;
                    }
                    if after_colon {
                        if default {
                            default_item = Some(r);
                        } else {
                            for l in &labels {
                                let v = self.eval(*l, scope, vals)?;
                                let w = v.w.max(sel.w);
                                if v.cast(w, v.s && sel.s).v == sel.cast(w, v.s && sel.s).v {
                                    return Some(r);
                                }
                            }
                        }
                        labels.clear();
                        default = false;
                        after_colon = false;
                    } else {
                        labels.push(r);
                    }
                }
            }
        }
        default_item
    }

    pub(super) fn eval(&self, e: NodeRef, scope: usize, vals: &Vals) -> Option<CVal> {
        *self.b.inst.borrow_mut() = vals.clone();
        self.b.eval(e, scope, &self.env(), 0)
    }

    /// A taken generate item: a block of its own (named, or `genblk<n>`).
    /// Elaborates one generate block (optionally named or indexed by a generate-for loop).
    pub(super) fn block(
        &mut self,
        item: NodeRef,
        index: Option<i128>,
        genvar: Option<(&str, &CVal, NodeRef)>,
        ctx: WalkScope<'_>,
        vals: &Vals,
        construct: usize,
    ) {
        let WalkScope { path, scope, depth, .. } = ctx;
        let b = self.b;
        let items: Vec<NodeRef> = if b.kind(item) == GenerateBlock {
            b.children(item).into_iter().filter(|k| !matches!(b.kind(*k), EndLabel | StmtLabel)).collect()
        } else {
            vec![item]
        };
        if self.uninst > 0 {
            self.copy(item);
            let mut v = vals.child();
            let empty_over = Overrides::default();
            let inner_ctx = WalkScope { path, scope, over: &empty_over, body_params: false, depth };
            self.items(&items, inner_ctx, &mut v);
            return;
        }
        let label = if b.kind(item) == GenerateBlock { self.label(item) } else { None };
        let mut name = label.unwrap_or_else(|| format!("genblk{construct}"));
        if let Some(i) = index {
            name = format!("{name}[{i}]");
        }
        self.copy(item);
        if self.uninst == 0 {
            self.out.push(format!("{path} generate {name}"));
        }
        let inner = format!("{path}.{name}");
        let cur_gen = self.cur_gen_prefix();
        let next_gen = if cur_gen.is_empty() { name } else { format!("{cur_gen}.{name}") };
        self.gen_stack.push(next_gen.clone());
        self.set_sig_prefix();
        if let Some((gv_name, gv_val, gv_node)) = genvar {
            self.add_symbol(SymbolSpec {
                raw_name: gv_name,
                gen_prefix: &next_gen,
                kind: SymbolKind::Genvar,
                ty: RtlType::Integral { width: 32, signed: true, four_state: false },
                packed_bounds: None,
                decl: gv_node,
                init_node: None,
                cval: Some(gv_val.clone()),
            });
        }
        let mut v = vals.child();
        let mut blk_over = Overrides::default();
        self.defparams_of(&items, &inner, scope, &mut blk_over, false, &v);
        let blk_ctx = WalkScope { path: &inner, scope, over: &blk_over, body_params: false, depth };
        self.items(&items, blk_ctx, &mut v);
        self.gen_stack.pop();
        self.set_sig_prefix();
    }

    pub(super) fn label(&self, block: NodeRef) -> Option<String> {
        let b = self.b;
        let l = b.child(block, StmtLabel).or_else(|| b.child(block, EndLabel))?;
        b.own_tokens(l).last().map(|s| s.to_string()).filter(|s| *s != ":")
    }

    /// `for (i = 0; i < N; i++) begin : g ... end`
    pub(super) fn loop_gen(
        &mut self,
        c: NodeRef,
        path: &str,
        scope: usize,
        vals: &Vals,
        depth: usize,
        construct: usize,
    ) {
        let b = self.b;
        let t = b.tree(c);
        let mut part = 0;
        let mut parts: [Vec<NodeRef>; 4] = Default::default();
        let mut var = None;
        let mut var_node = c;
        for ch in &t.node(c.node).children {
            match *ch {
                sv_syntax::Child::Token(i) => {
                    if matches!(&*t.tokens[i as usize].text, ";" | ")") {
                        part += 1;
                    }
                }
                sv_syntax::Child::Node(n) => {
                    let r = NodeRef { tree: c.tree, node: n };
                    if part == 0 && b.kind(r) == Name {
                        var = b.own_tokens(r).last().map(|s| s.to_string());
                        var_node = r;
                        continue;
                    }
                    parts[part.min(3)].push(r);
                }
            }
        }
        let Some(var) = var else { return };
        let (Some(&init), Some(&cond), Some(&step), Some(&body)) =
            (parts[0].first(), parts[1].first(), parts[2].first(), parts[3].first())
        else {
            return;
        };
        let mut v = vals.child();
        let empty_over = Overrides::default();
        let bctx = WalkScope { path, scope, over: &empty_over, body_params: false, depth };
        let Some(mut i) = self.eval(init, scope, &v).map(|x| x.cast(32, true)) else {
            if self.uninst > 0 {
                self.block(body, None, None, bctx, &v, construct);
            }
            return;
        };
        let mut same: Option<Vec<(NodeRef, usize)>> = None;
        let mut skipped = 0;
        for k in 0..MAX_ITER {
            *self.b.inst.borrow_mut() = Vals::default();
            v.insert(var.clone(), Some(i.clone()));
            match self.eval(cond, scope, &v) {
                Some(x) if x.is_true() => {}
                c if k == 0 && (c.is_some() || self.uninst > 0) => {
                    *self.b.inst.borrow_mut() = Vals::default();
                    v.remove(&var);
                    self.uninst += 1;
                    self.b.sig_off.set(self.b.sig_off.get() + 1);
                    self.block(body, None, None, bctx, &v, construct);
                    self.uninst -= 1;
                    self.b.sig_off.set(self.b.sig_off.get() - 1);
                    break;
                }
                _ => break,
            }
            let before = self.out.len();
            if same.is_some() {
                skipped += 1;
            } else if self.uninst > 0 {
                let start = self.rec.len();
                let h0 = v.0.hits.get();
                self.recording += 1;
                self.block(body, Some(i.i()), None, bctx, &v, construct);
                self.recording -= 1;
                if v.0.hits.get() == h0 {
                    same = Some(self.rec[start..].to_vec());
                }
                if self.recording == 0 {
                    self.rec.truncate(start);
                }
            } else {
                self.block(body, Some(i.i()), Some((&var, &i, var_node)), bctx, &v, construct);
            }
            if self.uninst == 0 && self.out.len() > before {
                let head = self.out[before].clone();
                if let Some(name) = head.strip_prefix(&format!("{path} generate ")) {
                    self.out.push(format!("{path}.{name} parameter {var} = {}", i.show()));
                }
            }
            let Some(n) = self.step(step, &var, scope, &v) else { break };
            if n.v == i.v {
                break;
            }
            i = n;
        }
        if let Some(log) = same {
            self.repeat(&log, skipped);
        }
    }

    /// The genvar's next value: `i++`, `i--`, `i = e`, `i += e` ...
    pub(super) fn step(&self, s: NodeRef, var: &str, scope: usize, vals: &Vals) -> Option<CVal> {
        let b = self.b;
        let cur = vals.get(var)?.clone()?;
        let kids = b.children(s);
        let op = *b.own_tokens(s).first()?;
        let v = match (b.kind(s), op) {
            (PostfixExpr | PrefixExpr, "++") => cur.bump(1),
            (PostfixExpr | PrefixExpr, "--") => cur.bump(-1),
            (BinaryExpr, "=") => self.eval(*kids.get(1)?, scope, vals)?,
            (BinaryExpr, op) => {
                let r = self.eval(*kids.get(1)?, scope, vals)?;
                types::binary_op(op.strip_suffix('=')?, cur, r)?
            }
            _ => return None,
        };
        Some(v.cast(32, true))
    }
}
