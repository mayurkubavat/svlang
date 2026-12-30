//! Constant evaluation beyond expressions (builder phase N3): constant
//! function calls (IEEE 1800 13.4.3), concatenation and replication, and
//! elements of constant unpacked arrays (`'{1, 2, 3}`).
//!
//! A constant function runs on a small interpreter: its arguments and
//! locals live in a frame on `EvalState::frames`, which name lookups in
//! `eval` read first. Statements: declarations, assignments (`=`, `op=`,
//! `++`, `--`), `if`/`else`, blocks, `for`, `while`, `repeat` and
//! `return`. Anything else gives up (no value), never a wrong one.

use super::packed::Ty;
use super::types::{CVal, Int};
use super::*;

/// How a statement ended.
enum Flow {
    Next,
    Return(Option<CVal>),
}

/// Loop iterations allowed in one call, so a runaway loop gives up.
const MAX_STEPS: usize = 100_000;

impl Builder<'_> {
    /// A user function called in a constant expression.
    pub(crate) fn call_const(
        &self,
        name: &str,
        args: &[NodeRef],
        scope: usize,
        env: &Env,
        depth: usize,
    ) -> Option<CVal> {
        if depth > types::MAX_EVAL_DEPTH || self.eval.frames.borrow().len() > 16 {
            return None;
        }
        let decl = self.function_decl(name, scope)?;
        if self.kind(decl) != FunctionDecl {
            return None;
        }
        // Arguments are evaluated where the call is.
        let vals: Vec<CVal> = args.iter().map(|&a| self.eval(a, scope, env, depth + 1)).collect::<Option<_>>()?;
        let fscope = self.decl_scope(decl).unwrap_or(scope);
        let mut frame: HashMap<String, CVal> = HashMap::default();
        let mut types: HashMap<String, Ty> = HashMap::default();
        let mut k = 0;
        let mut ports: Vec<(String, Option<NodeRef>)> = Vec::new();
        if let Some(pl) = self.child(decl, PortList) {
            let mut dt = None;
            for p in self.children(pl) {
                if self.kind(p) != Port {
                    continue;
                }
                if let Some(d) = self.child(p, DataType) {
                    dt = Some(d);
                }
                if let Some((n, _)) = self.child(p, Declarator).and_then(|d| self.name_of(d)) {
                    ports.push((n, dt));
                }
            }
        }
        let body = self.child(decl, Body)?;
        // Old-style `input int a;` in the body.
        for d in self.children(body) {
            if self.kind(d) == DataDecl
                && self.own_tokens(d).first().is_some_and(|t| matches!(*t, "input" | "inout" | "output" | "ref"))
            {
                let dt = self.child(d, DataType);
                for x in self.children(d) {
                    if let Some((n, _)) = (self.kind(x) == Declarator).then(|| self.name_of(x)).flatten() {
                        ports.push((n, dt));
                    }
                }
            }
        }
        for (n, dt) in ports {
            let v = vals.get(k)?.clone();
            k += 1;
            if let Some(d) = dt {
                types.insert(n.clone(), Ty::of(d, fscope));
            }
            frame.insert(n, self.fit(v, dt, fscope, env, depth + 1));
        }
        let ret_dt = self.child(decl, ReturnType).and_then(|r| self.child(r, DataType));
        let (fname, _) = self.name_of(decl)?;
        if let Some(d) = ret_dt {
            types.insert(fname.clone(), Ty::of(d, fscope));
            types.insert(String::new(), Ty::of(d, fscope));
        }
        frame.insert(fname.clone(), CVal::int(0));
        let frame_guard = self.push_frame(frame);
        let _ftypes_guard = self.push_ftypes(types);
        let init_ret = self.fit(CVal::int(0), ret_dt, fscope, env, depth + 1);
        if let Some(top) = self.eval.frames.borrow_mut().last_mut() {
            top.insert(fname.clone(), init_ret);
        }
        let mut steps = 0;
        let flow = self.exec_list(&self.children(body), fscope, env, depth + 1, &mut steps);
        drop(_ftypes_guard);
        let frame = frame_guard.pop()?;
        let v = match flow? {
            Flow::Return(Some(v)) => v,
            _ => frame.get(&fname)?.clone(),
        };
        Some(self.fit(v, ret_dt, fscope, env, depth + 1))
    }

    /// A value cast to a declared integral type (unchanged when not one).
    fn fit(&self, v: CVal, dt: Option<NodeRef>, scope: usize, env: &Env, depth: usize) -> CVal {
        match dt.and_then(|d| self.int_shape(d, scope, env, depth + 1)) {
            Some((w, s)) => v.cast(w, s),
            None if dt.is_none() => v,
            None => v,
        }
    }

    /// The scope a declaration sits in.
    fn decl_scope(&self, decl: NodeRef) -> Option<usize> {
        let t = self.tree(decl);
        let parent = self.parent_node(decl)?;
        let pr = NodeRef { tree: decl.tree, node: parent };
        if parent == t.root {
            return Some(self.unit_for(decl.tree));
        }
        self.node_scope.get(&pr).copied()
    }

    fn function_decl(&self, name: &str, scope: usize) -> Option<NodeRef> {
        if let Some((pkg, f)) = name.split_once("::") {
            return match self.scopes[*self.packages.get(pkg)?].values.get(f) {
                Some(Member::Sub { decl }) => Some(*decl),
                _ => None,
            };
        }
        let mut cur = Some(scope);
        while let Some(s) = cur {
            if let Some(Member::Sub { decl }) = self.scopes[s].values.get(name) {
                return Some(*decl);
            }
            for (pkg, item) in &self.scopes[s].imports {
                if item.as_deref().is_some_and(|i| i != name) {
                    continue;
                }
                if let Some(&p) = self.packages.get(pkg) {
                    if let Some(Member::Sub { decl }) = self.scopes[p].values.get(name) {
                        return Some(*decl);
                    }
                }
            }
            cur = self.scopes[s].parent;
        }
        None
    }

    fn exec_list(&self, stmts: &[NodeRef], scope: usize, env: &Env, depth: usize, steps: &mut usize) -> Option<Flow> {
        for &st in stmts {
            match self.exec(st, scope, env, depth, steps)? {
                Flow::Next => {}
                r => return Some(r),
            }
        }
        Some(Flow::Next)
    }

    fn set_local(&self, name: &str, v: CVal) -> Option<()> {
        let mut frames = self.eval.frames.borrow_mut();
        let f = frames.last_mut()?;
        let old = f.get_mut(name)?;
        *old = v.cast(old.w, old.s);
        Some(())
    }

    pub(crate) fn get_local(&self, name: &str) -> Option<CVal> {
        self.eval.frames.borrow().last()?.get(name).cloned()
    }

    fn exec(&self, st: NodeRef, scope: usize, env: &Env, depth: usize, steps: &mut usize) -> Option<Flow> {
        *steps += 1;
        if *steps > MAX_STEPS {
            return None;
        }
        match self.kind(st) {
            DataDecl => {
                let own = self.own_tokens(st);
                if own.first().is_some_and(|t| matches!(*t, "input" | "inout" | "output" | "ref")) {
                    return Some(Flow::Next);
                }
                let dt = self.child(st, DataType);
                for d in self.children(st) {
                    if self.kind(d) != Declarator {
                        continue;
                    }
                    let (n, _) = self.name_of(d)?;
                    let init = self.children(d).into_iter().find(|c| !matches!(self.kind(*c), Name | Dim));
                    let v = match (init, dt) {
                        (Some(e), Some(d)) => self.eval_typed(e, Ty::of(d, scope), scope, env, depth + 1)?,
                        (Some(e), None) => self.eval(e, scope, env, depth + 1)?,
                        (None, _) => CVal::int(0),
                    };
                    let v = self.fit(v, dt, scope, env, depth + 1);
                    if let Some(d) = dt {
                        self.eval.ftypes.borrow_mut().last_mut()?.insert(n.clone(), Ty::of(d, scope));
                    }
                    self.eval.frames.borrow_mut().last_mut()?.insert(n, v);
                }
                Some(Flow::Next)
            }
            ExprStmt => {
                let e = *self.children(st).first()?;
                self.effect(e, scope, env, depth)?;
                Some(Flow::Next)
            }
            ReturnStmt => match self.children(st).first() {
                Some(&e) => {
                    let ret = self.eval.ftypes.borrow().last().and_then(|t| t.get("").copied());
                    Some(Flow::Return(Some(match ret {
                        Some(t) => self.eval_typed(e, t, scope, env, depth + 1)?,
                        None => self.eval(e, scope, env, depth + 1)?,
                    })))
                }
                None => Some(Flow::Return(None)),
            },
            SeqBlock => self.exec_list(&self.children(st), scope, env, depth, steps),
            EmptyStmt => Some(Flow::Next),
            IfStmt => {
                let kids = self.children(st);
                let cond = self.eval(*kids.first()?, scope, env, depth + 1)?;
                if cond.is_true() {
                    self.exec(*kids.get(1)?, scope, env, depth, steps)
                } else {
                    match kids.iter().find(|k| self.kind(**k) == ElseClause) {
                        Some(&e) => self.exec(*self.children(e).first()?, scope, env, depth, steps),
                        None => Some(Flow::Next),
                    }
                }
            }
            LoopStmt => self.exec_loop(st, scope, env, depth, steps),
            CaseStmt => self.exec_case(st, scope, env, depth, steps),
            _ => None,
        }
    }

    /// `case`, `casez`, `casex` (not `case inside`): the first item whose
    /// label matches, else `default`.
    fn exec_case(&self, st: NodeRef, scope: usize, env: &Env, depth: usize, steps: &mut usize) -> Option<Flow> {
        let t = self.tree(st);
        let own = self.own_tokens(st);
        let kw = *own.iter().find(|k| matches!(**k, "case" | "casez" | "casex"))?;
        if own.contains(&"inside") || own.contains(&"matches") {
            return None;
        }
        let mut sel: Option<NodeRef> = None;
        let mut labels: Vec<NodeRef> = Vec::new();
        let mut is_default = false;
        let mut items: Vec<(Vec<NodeRef>, bool, NodeRef)> = Vec::new();
        let mut opened = 0;
        for c in &t.node(st.node).children {
            match *c {
                sv_syntax::Child::Token(i) => match &*t.tokens[i as usize].text {
                    "(" => opened += 1,
                    "default" => is_default = true,
                    _ => {}
                },
                sv_syntax::Child::Node(n) => {
                    let r = NodeRef { tree: st.tree, node: n };
                    if sel.is_none() && opened > 0 {
                        sel = Some(r);
                    } else if types::is_expr(self.kind(r)) {
                        labels.push(r);
                    } else {
                        items.push((std::mem::take(&mut labels), std::mem::take(&mut is_default), r));
                    }
                }
            }
        }
        let v = self.eval(sel?, scope, env, depth + 1)?;
        let mut default = None;
        for (labels, dflt, body) in items {
            if dflt {
                default = Some(body);
            }
            for l in labels {
                if self.case_match(kw, &v, l, scope, env, depth)? {
                    return self.exec(body, scope, env, depth, steps);
                }
            }
        }
        match default {
            Some(b) => self.exec(b, scope, env, depth, steps),
            None => Some(Flow::Next),
        }
    }

    fn case_match(&self, kw: &str, v: &CVal, label: NodeRef, scope: usize, env: &Env, depth: usize) -> Option<bool> {
        if kw != "case" && self.kind(label) == Literal {
            let text = self.toks_of(label).concat();
            if let Some((val, care)) = wild_literal(&text, kw == "casex") {
                let w = v.w.max(val.w);
                let x = v.cast(w, false).v.and(&care.cast(w, false).v);
                let y = val.cast(w, false).v.and(&care.cast(w, false).v);
                return Some(x == y);
            }
        }
        let l = self.eval(label, scope, env, depth + 1)?;
        Some(types::binary_op("==", v.clone(), l)?.is_true())
    }

    /// An expression evaluated for its effect: an assignment or `i++`.
    fn effect(&self, e: NodeRef, scope: usize, env: &Env, depth: usize) -> Option<()> {
        let kids = self.children(e);
        match self.kind(e) {
            BinaryExpr => {
                let op = *self.own_tokens(e).first()?;
                let lhs = *kids.first()?;
                let rhs = *kids.get(1)?;
                if matches!(self.kind(lhs), MemberExpr | SelectExpr) {
                    return self.assign_into(lhs, rhs, op, scope, env, depth);
                }
                if self.kind(lhs) != NameExpr {
                    return None;
                }
                let name = self.toks_of(lhs).concat();
                let ty = self.eval.ftypes.borrow().last().and_then(|t| t.get(&name).copied());
                let r = match ty {
                    Some(t) if op == "=" => self.eval_typed(rhs, t, scope, env, depth + 1)?,
                    _ => self.eval(rhs, scope, env, depth + 1)?,
                };
                let v = if op == "=" {
                    r
                } else {
                    let cur = self.get_local(&name)?;
                    let bop = op.strip_suffix('=')?;
                    types::binary_op(bop, cur, r)?
                };
                self.set_local(&name, v)
            }
            PostfixExpr | PrefixExpr => {
                let op = *self.own_tokens(e).first()?;
                let x = *kids.first()?;
                let name = self.toks_of(x).concat();
                let cur = self.get_local(&name)?;
                let d = match op {
                    "++" => 1,
                    "--" => -1,
                    _ => return None,
                };
                self.set_local(&name, cur.bump(d))
            }
            _ => None,
        }
    }

    fn exec_loop(&self, st: NodeRef, scope: usize, env: &Env, depth: usize, steps: &mut usize) -> Option<Flow> {
        let t = self.tree(st);
        let kw = *self.own_tokens(st).first()?;
        // The parts of `for (init; cond; step) body` split by its own tokens.
        let mut part = 0;
        let mut parts: [Vec<NodeRef>; 4] = Default::default();
        for c in &t.node(st.node).children {
            match *c {
                sv_syntax::Child::Token(i) => match &*t.tokens[i as usize].text {
                    ";" | ")" => part += 1,
                    _ => {}
                },
                sv_syntax::Child::Node(n) => parts[part.min(3)].push(NodeRef { tree: st.tree, node: n }),
            }
        }
        match kw {
            "for" => {
                // Loop variables get their own frame entries (and stay; harmless).
                for &i in &parts[0] {
                    match self.kind(i) {
                        DataDecl => {
                            self.exec(i, scope, env, depth, steps)?;
                        }
                        _ => self.effect(i, scope, env, depth)?,
                    }
                }
                let body = *parts[3].first()?;
                loop {
                    *steps += 1;
                    if *steps > MAX_STEPS {
                        return None;
                    }
                    if let Some(&c) = parts[1].first() {
                        if !self.eval(c, scope, env, depth + 1)?.is_true() {
                            break;
                        }
                    }
                    if let r @ Flow::Return(_) = self.exec(body, scope, env, depth, steps)? {
                        return Some(r);
                    }
                    for &s in &parts[2] {
                        self.effect(s, scope, env, depth)?;
                    }
                }
                Some(Flow::Next)
            }
            "while" => {
                let cond = *parts[0].first()?;
                let body = *parts[1].first()?;
                while self.eval(cond, scope, env, depth + 1)?.is_true() {
                    *steps += 1;
                    if *steps > MAX_STEPS {
                        return None;
                    }
                    if let r @ Flow::Return(_) = self.exec(body, scope, env, depth, steps)? {
                        return Some(r);
                    }
                }
                Some(Flow::Next)
            }
            "repeat" => {
                let n = self.eval(*parts[0].first()?, scope, env, depth + 1)?.i();
                let body = *parts[1].first()?;
                for _ in 0..n.clamp(0, MAX_STEPS as i128) {
                    if let r @ Flow::Return(_) = self.exec(body, scope, env, depth, steps)? {
                        return Some(r);
                    }
                }
                Some(Flow::Next)
            }
            _ => None,
        }
    }

    /// `{a, b}`, `{n{a, b}}`, and streaming `{<< [slice] {...}}` / `{>> [slice] {...}}`.
    pub(crate) fn eval_concat(&self, e: NodeRef, scope: usize, env: &Env, depth: usize) -> Option<CVal> {
        let kids = self.children(e);
        let own = self.own_tokens(e);
        if own.iter().any(|t| matches!(*t, "<<" | ">>")) {
            return self.eval_streaming_concat(e, &kids, &own, scope, env, depth);
        }
        if kids.len() == 2 && !own.contains(&",") && self.kind(kids[1]) == ConcatExpr {
            let n = self.eval(kids[0], scope, env, depth + 1)?.i();
            let inner = self.eval_concat(kids[1], scope, env, depth + 1)?;
            if !(0..=1 << 20).contains(&n) || inner.w as i128 * n > 1 << 24 {
                return None;
            }
            if n == 0 {
                // Zero replication is legal only beside other operands.
                self.eval.invalid.set(true);
                return None;
            }
            let mut v = inner.clone();
            for _ in 1..n {
                v = CVal::concat(&v, &inner);
            }
            return Some(v);
        }
        let mut acc: Option<CVal> = None;
        for k in kids {
            if self.zero_replication(k, scope, env, depth) {
                continue;
            }
            let x = self.eval(k, scope, env, depth + 1)?;
            if acc.as_ref().is_some_and(|a| a.w.checked_add(x.w).is_none()) {
                return None;
            }
            acc = Some(match acc {
                Some(a) => CVal::concat(&a, &x),
                None => x.cast(x.w, false),
            });
        }
        acc
    }

    /// `{0{a}}`: no bits, inside a larger concatenation.
    fn zero_replication(&self, e: NodeRef, scope: usize, env: &Env, depth: usize) -> bool {
        let kids = self.children(e);
        let own = self.own_tokens(e);
        self.kind(e) == ConcatExpr
            && kids.len() == 2
            && !own.iter().any(|t| matches!(*t, "," | "<<" | ">>"))
            && self.kind(kids[1]) == ConcatExpr
            && self.eval(kids[0], scope, env, depth + 1).is_some_and(|n| n.known() && n.i() == 0)
    }

    /// Evaluates a constant streaming concatenation `{>> [slice] {...}}` or `{<< [slice] {...}}`.
    fn eval_streaming_concat(
        &self,
        e: NodeRef,
        kids: &[NodeRef],
        own: &[&str],
        scope: usize,
        env: &Env,
        depth: usize,
    ) -> Option<CVal> {
        let reverse = own.contains(&"<<");
        let t = self.tree(e);
        let mut braces = 0u32;
        let mut size_node = None;
        let mut item_nodes = Vec::new();
        let mut after_with = false;
        for c in &t.node(e.node).children {
            match *c {
                sv_syntax::Child::Token(i) => match &*t.tokens[i as usize].text {
                    "{" => braces += 1,
                    "with" if braces >= 2 => after_with = true,
                    "," if braces >= 2 => after_with = false,
                    _ => {}
                },
                sv_syntax::Child::Node(n) => {
                    let nr = NodeRef { tree: e.tree, node: n };
                    if braces < 2 {
                        if kids.contains(&nr) {
                            size_node = Some(nr);
                        }
                    } else if after_with {
                        // `with [...]` on unpacked operands is not constant-folded here.
                        return None;
                    } else if kids.contains(&nr) {
                        item_nodes.push(nr);
                    }
                }
            }
        }
        let block: u32 = match size_node {
            None => 1,
            Some(sz) => {
                if self.kind(sz) == DataType {
                    self.rtl_data_type(sz, scope, env, None, depth + 1).total_bits().filter(|&b| b >= 1)?
                } else if let Some(cv) = self.eval(sz, scope, env, depth + 1) {
                    if !cv.known() || cv.i() <= 0 || cv.i() > i128::from(crate::types::MAX_BIT_WIDTH) {
                        self.eval.invalid.set(true);
                        return None;
                    }
                    cv.i() as u32
                } else {
                    self.rtl_data_type(sz, scope, env, None, depth + 1).total_bits().filter(|&b| b >= 1)?
                }
            }
        };
        if item_nodes.is_empty() {
            return None;
        }
        let mut stream: Option<CVal> = None;
        for k in item_nodes {
            let x = self.eval(k, scope, env, depth + 1)?;
            if stream
                .as_ref()
                .is_some_and(|a| a.w.checked_add(x.w).filter(|&w| w <= crate::types::MAX_BIT_WIDTH).is_none())
            {
                return None;
            }
            stream = Some(match stream {
                Some(a) => CVal::concat(&a, &x),
                None => x.cast(x.w, false),
            });
        }
        let stream = stream?;
        if !reverse || block >= stream.w {
            return Some(stream);
        }
        let mut out: Option<CVal> = None;
        let mut lo = 0u32;
        while lo < stream.w {
            let w = block.min(stream.w - lo);
            let chunk = stream.slice(lo, w, false);
            out = Some(match out {
                Some(acc) => CVal::concat(&acc, &chunk),
                None => chunk,
            });
            lo += w;
        }
        out
    }

    /// `arr[i]` or nested `arr[i][j]...` of a constant unpacked array parameter (`'{...}`).
    /// Supports descending and ascending bounds (`[3:0]`, `[0:3]`, `[N]`), nested patterns,
    /// index-keyed patterns (`'{3:10, 0:40, default:0}`), `'{default: v}`, and replication `'{N{v}}`.
    pub(crate) fn eval_select(&self, e: NodeRef, scope: usize, env: &Env, depth: usize) -> Option<CVal> {
        let mut indices: Vec<i128> = Vec::new();
        let mut cur = e;
        while self.kind(cur) == SelectExpr {
            if self.own_tokens(cur).iter().any(|t| matches!(*t, ":" | "+:" | "-:")) {
                return None;
            }
            let kids = self.children(cur);
            let base = *kids.first()?;
            let idx = self.eval(*kids.get(1)?, scope, env, depth + 1)?.i();
            indices.push(idx);
            cur = base;
        }
        indices.reverse();
        let toks = self.toks_of(cur);
        let (name, mut s) = match toks.as_slice() {
            [n] => (*n, scope),
            [p, "::", n] => (*n, *self.packages.get(*p)?),
            _ => return None,
        };
        // The constant's declaration, up the scopes.
        let (dt, val, decl_scope) = loop {
            if let Some(&(dt, val)) = self.scopes[s].consts.get(name) {
                break (dt, val?, s);
            }
            s = self.scopes[s].parent?;
        };
        // Integral and packed constants: see `eval_packed_select`.
        if self.kind(val) != AssignPattern {
            return None;
        }
        let dims: Vec<NodeRef> =
            self.children(self.decl_of_const(name, decl_scope)?).into_iter().filter(|d| self.kind(*d) == Dim).collect();
        if dims.len() < indices.len() {
            return None;
        }
        let mut cur_pat = val;
        for (dim_node, &sv_idx) in dims.iter().zip(indices.iter()) {
            let (left, right) = {
                let expr_cnt = self.children(*dim_node).into_iter().filter(|c| types::is_expr(self.kind(*c))).count();
                if expr_cnt == 2 {
                    self.dim_range(*dim_node, decl_scope, env)?
                } else if expr_cnt == 1 {
                    let sz = self.eval(
                        self.children(*dim_node).into_iter().find(|c| types::is_expr(self.kind(*c)))?,
                        decl_scope,
                        env,
                        depth + 1,
                    )?;
                    if !sz.known() || sz.i() <= 0 {
                        return None;
                    }
                    (0, sz.i() - 1)
                } else {
                    return None;
                }
            };
            let lo = left.min(right);
            let hi = left.max(right);
            if sv_idx < lo || sv_idx > hi {
                return None;
            }
            let pos = usize::try_from((left - sv_idx).unsigned_abs()).ok()?;
            cur_pat = self.select_assign_pattern_elem(cur_pat, sv_idx, pos, decl_scope, env, depth + 1)?;
        }
        match dt {
            Some(d) => self.eval_typed(cur_pat, Ty::of(d, decl_scope), decl_scope, env, depth + 1),
            None => self.eval(cur_pat, decl_scope, env, depth + 1),
        }
    }

    /// Resolves element at logical index `sv_idx` / left-to-right offset `pos` inside an
    /// `AssignPattern` CST node (positional, index-keyed, `default:`, or `'{N{...}}`).
    fn select_assign_pattern_elem(
        &self,
        pat: NodeRef,
        sv_idx: i128,
        pos: usize,
        scope: usize,
        env: &Env,
        depth: usize,
    ) -> Option<NodeRef> {
        if self.kind(pat) != AssignPattern {
            return None;
        }
        let t = self.tree(pat);
        let mut positional: Vec<NodeRef> = Vec::new();
        let mut keyed: Vec<(Option<NodeRef>, bool, NodeRef)> = Vec::new();
        let mut pending: Vec<NodeRef> = Vec::new();
        let mut has_colon = false;
        let mut is_default = false;
        let mut key_node: Option<NodeRef> = None;

        let flush = |pending: &mut Vec<NodeRef>,
                     has_colon: &mut bool,
                     is_default: &mut bool,
                     key_node: &mut Option<NodeRef>,
                     positional: &mut Vec<NodeRef>,
                     keyed: &mut Vec<(Option<NodeRef>, bool, NodeRef)>| {
            if !*has_colon && pending.len() == 2 && self.kind(pending[1]) == ConcatExpr {
                if let Some(rep_cv) = self.eval(pending[0], scope, env, depth + 1).filter(|c| c.known() && c.i() >= 0) {
                    let rep = usize::try_from(rep_cv.i()).unwrap_or(0).min(4096);
                    let unit: Vec<NodeRef> = self
                        .children(pending[1])
                        .into_iter()
                        .filter(|c| types::is_expr(self.kind(*c)) || self.kind(*c) == AssignPattern)
                        .collect();
                    for _ in 0..rep {
                        positional.extend_from_slice(&unit);
                    }
                }
            } else if let Some(vn) = pending.pop() {
                if *has_colon {
                    keyed.push((key_node.take(), *is_default, vn));
                } else {
                    positional.push(vn);
                }
            }
            pending.clear();
            *has_colon = false;
            *is_default = false;
            *key_node = None;
        };

        for ch in &t.node(pat.node).children {
            match *ch {
                sv_syntax::Child::Token(ti) => {
                    let tok = &t.tokens[ti as usize];
                    if tok.kind.is_trivia() {
                        continue;
                    }
                    match &*tok.text {
                        "'{" | "{" => {}
                        ":" => {
                            has_colon = true;
                            if let Some(kn) = pending.pop() {
                                key_node = Some(kn);
                            }
                        }
                        "," | "}" => {
                            flush(
                                &mut pending,
                                &mut has_colon,
                                &mut is_default,
                                &mut key_node,
                                &mut positional,
                                &mut keyed,
                            );
                        }
                        "default" => {
                            is_default = true;
                        }
                        _ => {}
                    }
                }
                sv_syntax::Child::Node(n) => {
                    if t.kind(n) != Attribute {
                        pending.push(NodeRef { tree: pat.tree, node: n });
                    }
                }
            }
        }
        flush(&mut pending, &mut has_colon, &mut is_default, &mut key_node, &mut positional, &mut keyed);

        if !keyed.is_empty() {
            if !positional.is_empty() {
                return None;
            }
            let mut default_val: Option<NodeRef> = None;
            for (kn_opt, is_def, vn) in keyed {
                if is_def {
                    default_val = Some(vn);
                } else if let Some(kn) = kn_opt {
                    if let Some(kcv) = self.eval(kn, scope, env, depth + 1).filter(|c| c.known()) {
                        if kcv.i() == sv_idx {
                            return Some(vn);
                        }
                    }
                }
            }
            return default_val;
        }
        positional.get(pos).copied()
    }

    /// The Declarator of a constant in a scope.
    fn decl_of_const(&self, name: &str, s: usize) -> Option<NodeRef> {
        let (_, val) = *self.scopes[s].consts.get(name)?;
        let val = val?;
        Some(NodeRef { tree: val.tree, node: self.parent_node(val)? })
    }

    /// The node `n` is a child of.
    pub(crate) fn parent_node(&self, n: NodeRef) -> Option<sv_syntax::NodeId> {
        self.trees.get(n.tree)?.parent(n.node)
    }
}

/// A based literal with wildcard digits (`3'b1??`; with x as well for
/// `casex`): its value and the mask of bits that must match.
fn wild_literal(text: &str, x_too: bool) -> Option<(CVal, CVal)> {
    let text = text.replace('_', "");
    let (size, rest) = text.split_at(text.find('\'')?);
    let w: u32 = if size.is_empty() { 32 } else { size.parse().ok()? };
    if w == 0 || w > sv_ir::cval::MAX_BIT_WIDTH {
        return None;
    }
    let after_tick = &rest[1..];
    let rest = after_tick.strip_prefix(['s', 'S']).unwrap_or(after_tick);
    let mut chars = rest.chars();
    let (radix, bits) = match chars.next()?.to_ascii_lowercase() {
        'b' => (2u32, 1u32),
        'o' => (8u32, 3u32),
        'h' => (16u32, 4u32),
        _ => return None,
    };
    let digits: Vec<char> = chars.collect();
    let wild = |c: char| matches!(c, 'z' | 'Z' | '?') || (x_too && matches!(c, 'x' | 'X'));
    if digits.is_empty() || !digits.iter().any(|c| wild(*c)) {
        return None;
    }
    let (mut v, mut care) = (Int::from(0), Int::from(0));
    let full = Int::from((1i128 << bits) - 1);
    for &c in &digits {
        v = v.shl(bits);
        care = care.shl(bits);
        if wild(c) {
            continue;
        }
        let d = if matches!(c, 'x' | 'X') { 0 } else { c.to_digit(radix)? };
        v = v.or(&Int::from(d as i128));
        care = care.or(&full);
    }
    // IEEE 1800-2023 §5.7.1: when fewer digits are written than `w`, a non-wildcard
    // MSB zero-extends (e.g. `4'b1?` -> `4'b001?`), so those upper bits must match `0`
    // (`care = 1`, `v = 0`). Wildcard MSB (`z`/`?`, or `x` in `casex`) extends as don't-care.
    let n = (digits.len() as u32).saturating_mul(bits);
    if n < w && !wild(digits[0]) {
        let upper_mask = Int::from(-1).shl(n).trunc(w, false);
        care = care.or(&upper_mask);
    }
    Some((CVal::new(w, false, v), CVal::new(w, false, care)))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn wild_literal_zero_extends_care_mask_and_validates_radix_and_width() {
        // 4'b1? == 4'b001? -> upper 2 bits MUST be 0 (care = 0b1110, val = 0b0010).
        let (v, care) = wild_literal("4'b1?", false).expect("4'b1?");
        assert_eq!(v, CVal::new(4, false, 0b0010));
        assert_eq!(care, CVal::new(4, false, 0b1110));

        // 4'b?1 == 4'b???1 -> leading wildcard extends as don't-care (care = 0b0001).
        let (v2, care2) = wild_literal("4'b?1", false).expect("4'b?1");
        assert_eq!(v2, CVal::new(4, false, 0b0001));
        assert_eq!(care2, CVal::new(4, false, 0b0001));

        // Invalid digit for binary radix (`2`) and invalid octal digit (`9`) must be rejected.
        assert!(wild_literal("4'b2?", false).is_none());
        assert!(wild_literal("6'o9?", false).is_none());

        // Excessive or zero widths must be rejected without OOM.
        assert!(wild_literal("0'b1?", false).is_none());
        assert!(wild_literal("999999999'b1?", false).is_none());
    }
}
