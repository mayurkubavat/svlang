//! Constant expression evaluation, named parameter lookup, and enum member evaluation.

use super::*;

impl<'t> Builder<'t> {
    /// A named constant seen from `scope`: a parameter or localparam, with
    /// type parameters' and value parameters' bindings from `env`.
    fn const_value(
        &self,
        name: &str,
        s: usize,
        dt: Option<NodeRef>,
        val: Option<NodeRef>,
        env: &Env,
        depth: usize,
    ) -> Option<CVal> {
        let v = match (env.get(name), self.scopes[s].kind) {
            (Some(b), ScopeKind::Class(_)) => {
                let _inst = self.maybe_replace_inst(b.vals.clone());
                self.eval(b.node, b.scope, &b.env, depth + 1)?
            }
            _ => match dt {
                Some(d) => return self.eval_typed(val?, packed::Ty::of(d, s), s, env, depth + 1),
                None => self.eval(val?, s, env, depth + 1)?,
            },
        };
        Some(match dt.and_then(|d| self.int_shape(d, s, env, depth + 1)) {
            Some((w, sg)) => v.cast(w, sg),
            None => v,
        })
    }

    pub(super) fn const_named(&self, name: &str, scope: usize, env: &Env, depth: usize) -> Option<CVal> {
        let mut cur = Some(scope);
        while let Some(s) = cur {
            if let Some(&(dt, val)) = self.scopes[s].consts.get(name) {
                // Outside a specialization the value is the scope's own.
                let plain = env.is_empty() && !matches!(self.scopes[s].kind, ScopeKind::Class(_));
                if plain {
                    if let Some(v) = self.cache.const_cache.borrow().get(&(s, name.to_string())) {
                        return v.clone();
                    }
                }
                let v = self.const_value(name, s, dt, val, env, depth);
                if plain {
                    self.cache.const_cache.borrow_mut().insert((s, name.to_string()), v.clone());
                }
                return v;
            }
            if let ScopeKind::Class(c) = self.scopes[s].kind {
                // Inherited parameters.
                if let Some((b, be)) = self.base_env(c, env, depth + 1) {
                    if let Some(v) = self.const_named(name, self.classes[b].scope, &be, depth + 1) {
                        return Some(v);
                    }
                }
                for (pkg, item) in &self.scopes[s].imports {
                    if item.as_deref().is_some_and(|i| i != name) {
                        continue;
                    }
                    if let Some(&p) = self.packages.get(pkg) {
                        if self.scopes[p].consts.contains_key(name) {
                            return self.const_named(name, p, env, depth + 1);
                        }
                    }
                }
            } else {
                for (pkg, item) in &self.scopes[s].imports {
                    if item.as_deref().is_some_and(|i| i != name) {
                        continue;
                    }
                    if let Some(&p) = self.packages.get(pkg) {
                        if self.scopes[p].consts.contains_key(name) {
                            return self.const_named(name, p, env, depth + 1);
                        }
                    }
                }
            }
            cur = self.scopes[s].parent;
        }
        // An enum member.
        self.enum_member(name, scope, depth)
    }

    fn enum_member(&self, name: &str, scope: usize, depth: usize) -> Option<CVal> {
        let mut cur = Some(scope);
        while let Some(s) = cur {
            // Imported: `import p::*;`, `import p::NAME;`.
            for (pkg, item) in &self.scopes[s].imports {
                if item.as_deref().is_some_and(|i| i != name) {
                    continue;
                }
                if let Some(&p) = self.packages.get(pkg) {
                    if p != s {
                        if let Some(v) = self.enum_in(name, p, depth) {
                            return Some(v);
                        }
                    }
                }
            }
            if let Some(v) = self.enum_in(name, s, depth) {
                return Some(v);
            }
            cur = self.scopes[s].parent;
        }
        None
    }

    /// The enum typedef (and its scope) that declares member `name`, seen
    /// from `scope`.
    pub(crate) fn enum_typedef(&self, name: &str, scope: usize) -> Option<(NodeRef, usize)> {
        let own = |s: usize| {
            let m = self.cache.enum_typedefs.borrow().get(&s).cloned();
            let m = m.unwrap_or_else(|| {
                let mut m = HashMap::default();
                for t in self.scopes[s].typedefs.values().copied() {
                    let Some(dt) = self.child(t, DataType) else { continue };
                    if self.own_tokens(dt).first() != Some(&"enum") {
                        continue;
                    }
                    for d in self.children(dt) {
                        if self.kind(d) == Declarator {
                            if let Some(n) = self.name_of(d) {
                                m.entry(n.0).or_insert(t);
                            }
                        }
                    }
                }
                let m = std::rc::Rc::new(m);
                self.cache.enum_typedefs.borrow_mut().insert(s, m.clone());
                m
            });
            m.get(name).copied()
        };
        let mut cur = Some(scope);
        while let Some(s) = cur {
            for (pkg, item) in &self.scopes[s].imports {
                if item.as_deref().is_some_and(|i| i != name) {
                    continue;
                }
                if let Some(&p) = self.packages.get(pkg) {
                    if let Some(t) = own(p) {
                        return Some((t, p));
                    }
                }
            }
            if let Some(t) = own(s) {
                return Some((t, s));
            }
            cur = self.scopes[s].parent;
        }
        None
    }

    /// A member of an enum typedef declared in scope `s` itself.
    fn enum_in(&self, name: &str, s: usize, depth: usize) -> Option<CVal> {
        if let Some(m) = self.cache.enum_cache.borrow().get(&s) {
            return m.get(name).cloned();
        }
        let mut all: HashMap<String, CVal> = HashMap::default();
        for &t in self.scopes[s].typedefs.values() {
            if let Some(dt) = self.child(t, DataType) {
                if self.own_tokens(dt).first() == Some(&"enum") {
                    for (n, v) in self.enum_values(dt, s, &Env::default(), depth + 1) {
                        all.entry(n).or_insert(v);
                    }
                }
            }
        }
        let v = all.get(name).cloned();
        self.cache.enum_cache.borrow_mut().insert(s, std::rc::Rc::new(all));
        v
    }

    /// Each enum member with its value.
    pub(crate) fn enum_values(&self, dt: NodeRef, scope: usize, env: &Env, depth: usize) -> Vec<(String, CVal)> {
        let mut out = Vec::new();
        if depth > MAX_EVAL_DEPTH {
            return out;
        }
        let (w, s) =
            self.child(dt, DataType).and_then(|b| self.int_shape(b, scope, env, depth + 1)).unwrap_or((32, true));
        let mut next = CVal::new(w, s, 0i128);
        for d in self.children(dt) {
            if self.kind(d) != Declarator {
                continue;
            }
            let Some((name, _)) = self.name_of(d) else {
                continue;
            };
            let val = self
                .children(d)
                .into_iter()
                .find(|c| body_is_expr(self.kind(*c)))
                .and_then(|e| self.eval(e, scope, env, depth + 1));
            let v = match val {
                Some(v) => v.cast(w, s),
                None => next.clone(),
            };
            // `C[2]` names C0 and C1.
            match self.child(d, Dim).and_then(|dim| self.dim_range(dim, scope, env)) {
                Some((a, b)) => {
                    let Some(cnt) = range_len_u32(a, b, MAX_ARRAY_ELEMS) else { continue };
                    let mut cur = v;
                    let n = i128::from(cnt);
                    // `C[2]` names C0, C1; `C[3:5]` names C3, C4, C5.
                    let two = self.child(d, Dim).is_some_and(|dim| {
                        self.children(dim).into_iter().filter(|c| body_is_expr(self.kind(*c))).count() == 2
                    });
                    let (start, step) = if two { (a, if b >= a { 1 } else { -1 }) } else { (0, 1) };
                    for k in 0..n {
                        let k = start + k * step;
                        let after = cur.bump(1);
                        out.push((format!("{name}{k}"), cur));
                        cur = after;
                    }
                    next = cur;
                }
                None => {
                    next = v.bump(1);
                    out.push((name, v));
                }
            }
        }
        out
    }

    /// The value of a constant expression.
    pub(crate) fn eval(&self, e: NodeRef, scope: usize, env: &Env, depth: usize) -> Option<CVal> {
        if depth > MAX_EVAL_DEPTH {
            return None;
        }
        match self.kind(e) {
            Literal => {
                if let Some(v) = self.cache.lit_cache.borrow().get(&e) {
                    return v.clone();
                }
                let toks = self.toks_of(e);
                let is_time = self
                    .tree(e)
                    .token_bounds(e.node)
                    .is_some_and(|(i, _)| self.tree(e).tokens[i as usize].kind == sv_syntax::TokenKind::TimeLiteral);
                let v = match toks.as_slice() {
                    [lit] if is_time => self.time_value(e, lit).and_then(|f| {
                        let i = f.round();
                        (i.abs() < 1e38).then(|| CVal::new(64, false, i as i128))
                    }),
                    [lit] if lit.starts_with('"') => string_value(lit),
                    _ => literal(&toks),
                };
                self.cache.lit_cache.borrow_mut().insert(e, v.clone());
                return v;
            }
            NameExpr => {
                let n = self.single_tok(e)?;
                if let Some(v) = self.get_local(n) {
                    return Some(v);
                }
                let here = self.eval.inst.borrow().get(n).cloned();
                return match here {
                    Some(v) => v,
                    None => self.const_named(n, scope, env, depth + 1),
                };
            }
            _ => {}
        }
        // The first three operands (all `eval` reads), without allocating.
        let mut kids: [Option<NodeRef>; 3] = [None; 3];
        let t = self.tree(e);
        for (slot, n) in kids.iter_mut().zip(t.children(e.node).filter(|&c| body_is_expr(t.kind(c)))) {
            *slot = Some(NodeRef { tree: e.tree, node: n });
        }
        let kids = Kids(kids);
        match self.kind(e) {
            Literal | NameExpr => None,
            ScopedExpr => {
                let toks = self.toks_of(e);
                if let Some(val) = match toks.as_slice() {
                    ["process", "::", k] | ["std", "::", "process", "::", k] => match *k {
                        "FINISHED" => Some(0i128),
                        "RUNNING" => Some(1),
                        "WAITING" => Some(2),
                        "SUSPENDED" => Some(3),
                        "KILLED" => Some(4),
                        _ => None,
                    },
                    _ => None,
                } {
                    return Some(CVal::new(32, true, val));
                }
                if toks.len() == 3 && toks[1] == "::" {
                    let p = *self.packages.get(toks[0])?;
                    return self.const_named(toks[2], p, &Env::default(), depth + 1);
                }
                None
            }
            ParenExpr => self.eval(*kids.first()?, scope, env, depth + 1),
            CastExpr => {
                let target = *kids.first()?;
                let inner = *kids.get(1)?;
                if self.kind(inner) == AssignPattern {
                    return self.eval_cast_assign_pattern(target, inner, scope, env, depth + 1);
                }
                let a = self.eval(inner, scope, env, depth + 1)?;
                let toks = self.toks_of(target);
                match toks.as_slice() {
                    ["signed"] => Some(a.cast(a.w, true)),
                    ["unsigned"] => Some(a.cast(a.w, false)),
                    ["const"] => Some(a),
                    [kw] if INT_TYPES.contains(kw) => {
                        let (w, s) = int_width(kw);
                        Some(a.cast(w, s))
                    }
                    _ if self.kind(target) == TypeExpr => {
                        let dt = self.child(target, DataType)?;
                        let (w, s) = self.int_shape(dt, scope, env, depth + 1).or_else(|| {
                            self.rtl_data_type(dt, scope, env, None, depth + 1).integral_shape().map(|(w, s, _)| (w, s))
                        })?;
                        Some(a.cast(w, s))
                    }
                    _ if toks.first() == Some(&"type") && toks.get(1) == Some(&"(") => {
                        let arg = self.children(target).into_iter().next()?;
                        let rty = self.rtl_type_of_type_op(arg, scope, env, None, depth + 1);
                        let (w, s, _) = rty.integral_shape()?;
                        Some(a.cast(w, s))
                    }
                    _ if matches!(self.kind(target), NameExpr | ScopedExpr)
                        && self.int_shape(target, scope, env, depth + 1).is_some() =>
                    {
                        let (w, s) = self.int_shape(target, scope, env, depth + 1)?;
                        Some(a.cast(w, s))
                    }
                    // `8'(x)`, `(W)'(x)`
                    _ => {
                        let n = self.eval(target, scope, env, depth + 1)?.i();
                        if !(1..=1 << 24).contains(&n) {
                            self.eval.invalid.set(n <= 0);
                            return None;
                        }
                        Some(a.cast(n as u32, a.s))
                    }
                }
            }
            ConcatExpr => self.eval_concat(e, scope, env, depth + 1),
            SelectExpr => {
                self.eval_select(e, scope, env, depth + 1).or_else(|| self.eval_packed_select(e, scope, env, depth + 1))
            }
            MemberExpr => self.eval_packed_select(e, scope, env, depth + 1),
            PrefixExpr => {
                let op = self.first_own_tok(e)?;
                let a = self.eval(*kids.first()?, scope, env, depth + 1)?;
                // Includes the reduction operators (IEEE 1800-2023 11.4.9), which are
                // legal in a constant expression such as a generate condition.
                CVal::eval_unary(op, a)
            }
            BinaryExpr => {
                let op = self.first_own_tok(e)?;
                let (l, r) = (*kids.first()?, *kids.get(1)?);
                let a = self.eval(l, scope, env, depth + 1)?;
                let b = self.eval(r, scope, env, depth + 1)?;
                // Operands sized to each other (IEEE 11.6.1): a narrower
                // one is evaluated again in the wider context.
                if is_context_op(op) && (a.w != b.w || a.s != b.s) {
                    let (w, s) = (a.w.max(b.w), a.s && b.s);
                    let a = if a.w < w || a.s != s { self.eval_ctx(l, w, s, scope, env, depth + 1)? } else { a };
                    let b = if b.w < w || b.s != s { self.eval_ctx(r, w, s, scope, env, depth + 1)? } else { b };
                    return binary(op, a, b);
                }
                binary(op, a, b)
            }
            CondExpr => {
                let c = self.eval(*kids.first()?, scope, env, depth + 1)?;
                let (l, r) = (*kids.get(1)?, *kids.get(2)?);
                if c.truth().is_none() {
                    // An unknown condition: the branches merged bit by bit.
                    let (a, b) = (self.eval(l, scope, env, depth + 1)?, self.eval(r, scope, env, depth + 1)?);
                    let (w, s) = (a.w.max(b.w), a.s && b.s);
                    let a = if a.w < w { self.eval_ctx(l, w, s, scope, env, depth + 1)? } else { a.cast(w, s) };
                    let b = if b.w < w { self.eval_ctx(r, w, s, scope, env, depth + 1)? } else { b.cast(w, s) };
                    return Some(CVal::merge(&a, &b));
                }
                let (pick, other) = if c.is_true() { (l, r) } else { (r, l) };
                let v = self.eval(pick, scope, env, depth + 1)?;
                // The branch not taken only sizes the result (and may not
                // evaluate, as in `vec ? w / f(cfg) : 1`).
                let (w, s) = match self.eval(other, scope, env, depth + 1) {
                    Some(o) => (v.w.max(o.w), v.s && o.s),
                    None => (v.w, v.s),
                };
                if v.w < w {
                    return self.eval_ctx(pick, w, s, scope, env, depth + 1);
                }
                Some(v.cast(w, s))
            }
            CallExpr => {
                let callee = *self.children(e).first()?;
                let name = self.toks_of(callee).concat();
                let args: Vec<NodeRef> = self
                    .child(e, ArgList)
                    .map(|al| {
                        self.children(al)
                            .into_iter()
                            .filter(|a| self.kind(*a) == Arg)
                            .filter_map(|a| self.children(a).into_iter().next())
                            .collect()
                    })
                    .unwrap_or_default();
                match name.as_str() {
                    "$clog2" => {
                        let a = self.eval(*args.first()?, scope, env, depth + 1)?;
                        // Unknown bits count as 0, as in slang.
                        let m = a.two_state().v.trunc(a.w, false).sub(&Int::from(1));
                        Some(CVal::int(if m.is_neg() { 0 } else { m.active_bits() as i128 }))
                    }
                    "$countbits" => {
                        if args.len() < 2 {
                            return None;
                        }
                        let v = self.eval(args[0], scope, env, depth + 1)?;
                        let (mut wz, mut wo, mut wx, mut wzz) = (false, false, false, false);
                        for &ca in &args[1..] {
                            let c = self.eval(ca, scope, env, depth + 1)?;
                            match c.bit_state(0) {
                                sv_ir::cval::BitState::Zero => wz = true,
                                sv_ir::cval::BitState::One => wo = true,
                                sv_ir::cval::BitState::X => wx = true,
                                sv_ir::cval::BitState::Z => wzz = true,
                            }
                        }
                        let mut cnt = 0i128;
                        for i in 0..v.w.max(1) {
                            let hit = match v.bit_state(i) {
                                sv_ir::cval::BitState::Zero => wz,
                                sv_ir::cval::BitState::One => wo,
                                sv_ir::cval::BitState::X => wx,
                                sv_ir::cval::BitState::Z => wzz,
                            };
                            if hit {
                                cnt += 1;
                            }
                        }
                        Some(CVal::int(cnt))
                    }
                    "$bits" => {
                        let a = *args.first()?;
                        let w = match self.kind(a) {
                            DataType => self
                                .int_shape(a, scope, env, depth + 1)
                                .map(|(w, _)| w)
                                .or_else(|| self.rtl_data_type(a, scope, env, None, depth + 1).total_bits())?,
                            // A type name (typedef, type parameter) or a value.
                            NameExpr | ScopedExpr => self
                                .int_shape(a, scope, env, depth + 1)
                                .map(|(w, _)| w)
                                .or_else(|| {
                                    self.lookup_type(a, scope)
                                        .and_then(|_| self.rtl_data_type(a, scope, env, None, depth + 1).total_bits())
                                })
                                .or_else(|| self.value_bits(a, scope, env, depth + 1))?,
                            _ => self.value_bits(a, scope, env, depth + 1)?,
                        };
                        Some(CVal::int(w as i128))
                    }
                    _ => self.call_const(&name, &args, scope, env, depth + 1),
                }
            }
            _ => None,
        }
    }

    /// `eval`, reading x and z digits as 0 only for a two-state target.
    pub(crate) fn eval_xz(&self, v: NodeRef, scope: usize, env: &Env, two_state: bool) -> Option<CVal> {
        let c = self.eval(v, scope, env, 0)?;
        Some(if two_state { c.two_state() } else { c })
    }
}

/// Binary operators whose operands are sized to each other.
fn is_context_op(op: &str) -> bool {
    matches!(
        op,
        "+" | "-"
            | "*"
            | "/"
            | "%"
            | "&"
            | "|"
            | "^"
            | "~^"
            | "^~"
            | "=="
            | "!="
            | "==="
            | "!=="
            | "<"
            | "<="
            | ">"
            | ">="
    )
}

/// Up to three operands of an expression (see [`Builder::eval`]).
struct Kids([Option<NodeRef>; 3]);

impl Kids {
    fn first(&self) -> Option<&NodeRef> {
        self.0[0].as_ref()
    }

    fn get(&self, i: usize) -> Option<&NodeRef> {
        self.0.get(i)?.as_ref()
    }
}
