//! Formatted constant values: parameters, enum items, time literals, and aggregate initializers.

use super::*;

impl<'t> Builder<'t> {
    /// The value of a parameter, specparam or enum value, as slang prints it.
    pub(crate) fn symbol_value(&self, y: &crate::scopes::Symbol, scope: usize, env: &Env) -> Option<String> {
        use crate::scopes::SymKind as K;
        let t = &self.trees[y.tree];
        let r = |n: NodeId| NodeRef { tree: y.tree, node: n };
        if y.kind == K::EnumValue {
            let dt = y.dtype?;
            // An all-x value of a four-state enum prints as x.
            let init = Some(y.node).and_then(|d| t.children(d).find(|&c| !matches!(t.kind(c), Name | Dim)));
            if let Some(i) = init {
                let mut sub = vec![i];
                let mut k = 0;
                while k < sub.len() {
                    sub.extend(t.children(sub[k]));
                    k += 1;
                }
                let based: Vec<String> = sub
                    .into_iter()
                    .filter(|&n| t.kind(n) == Literal)
                    .map(|n| self.toks_of(r(n)).concat())
                    .filter(|x| x.contains('\''))
                    .collect();
                if !based.is_empty() && based.iter().all(|x| all_x(x)) && !self.two_state(r(dt)) {
                    let (w, sg) = self
                        .child(r(dt), DataType)
                        .and_then(|b| self.int_shape(b, scope, env, 0))
                        .unwrap_or((32, true));
                    return Some(format!("{w}'{}dx", if sg { "s" } else { "" }));
                }
            }
            let vals = self.enum_values(r(dt), scope, env, 0);
            return vals.iter().find(|(n, _)| *n == y.name).map(|(_, v)| v.show());
        }
        let d = if y.kind == K::Specparam { Some(y.node) } else { y.item };
        let v = d.and_then(|d| t.children(d).find(|&c| !matches!(t.kind(c), Name | Dim)));
        let Some(v) = v else {
            return Some("<unset>".into());
        };
        self.value_text(y.dtype.map(r), r(v), scope, env)
    }

    /// A time literal (`300ps`) in the time unit of its design unit: its
    /// `timeunit`, else the `timescale before it, else 1ns.
    pub(crate) fn time_value(&self, lit_node: NodeRef, lit: &str) -> Option<f64> {
        let t = self.tree(lit_node);
        let split = lit.find(|c: char| c.is_ascii_alphabetic())?;
        let num: f64 = lit[..split].replace('_', "").parse().ok()?;
        let exp = time_exp(&lit[split..])?;
        let first = t.token_bounds(lit_node.node)?.0;
        // The top-level item that holds the literal.
        let unit_node = t.children(t.root).find(|&c| t.token_bounds(c).is_some_and(|(a, b)| a <= first && first <= b));
        let mut unit = None;
        if let Some(u) = unit_node {
            let mut stack = vec![u];
            while let Some(n) = stack.pop() {
                stack.extend(t.children(n));
                if t.kind(n) == TimeunitDecl {
                    let toks = self.toks_of(NodeRef { tree: lit_node.tree, node: n });
                    if toks.first() == Some(&"timeunit") {
                        unit = toks.get(1).and_then(|x| {
                            let sp = x.find(|c: char| c.is_ascii_alphabetic())?;
                            let mag = match &x[..sp] {
                                "1" => 0,
                                "10" => 1,
                                "100" => 2,
                                _ => return None,
                            };
                            Some(time_exp(&x[sp..])? + mag)
                        });
                    }
                }
            }
        }
        let at = unit_node.and_then(|u| t.token_bounds(u)).map_or(first, |b| b.0);
        let unit = unit.unwrap_or_else(|| {
            t.timescales.iter().take_while(|(i, _)| *i <= at).last().map_or(DEFAULT_TIME_UNIT, |x| x.1)
        });
        Some(num * 10f64.powi(exp - unit))
    }

    /// A constant's value as slang prints it: `v` in a declaration of type
    /// `dtype` (`None`: implicit) in `scope`.
    pub(crate) fn value_text(&self, dtype: Option<NodeRef>, v: NodeRef, scope: usize, env: &Env) -> Option<String> {
        let t = &self.trees[v.tree];
        let r = |n: NodeId| NodeRef { tree: v.tree, node: n };
        let v = v.node;
        let toks = self.toks_of(r(v));
        let kw = dtype.and_then(|d| self.own_tokens(d).first().copied());
        if let [lit] = toks.as_slice() {
            if lit.starts_with('"') {
                if kw == Some("string") {
                    return Some(lit.to_string());
                }
                // A string literal is an integral value, 8 bits a character (handles
                // both `"..."` and `"""..."""`, escape sequences, and guards malformed `"`).
                let c = string_value(lit)?;
                let c = match dtype.and_then(|d| self.int_shape(d, scope, env, 0)) {
                    Some((w, s)) => c.cast(w, s),
                    None => c,
                };
                return Some(c.show());
            }
            let tk = t.token_bounds(v).map(|(i, _)| t.tokens[i as usize].kind);
            let real = match tk {
                Some(sv_syntax::TokenKind::TimeLiteral) => self.time_value(r(v), lit),
                Some(sv_syntax::TokenKind::RealLiteral) => lit.replace('_', "").parse::<f64>().ok(),
                _ => None,
            };
            if let Some(f) = real {
                let shape = dtype.and_then(|d| self.int_shape(d, scope, env, 0));
                return match shape {
                    // A real into an integral type rounds half away from zero.
                    Some((w, s)) if !matches!(kw, Some("real" | "shortreal" | "realtime")) => {
                        let i = f.round();
                        (i.abs() < 1e38).then(|| CVal::new(w, s, i as i128).show())
                    }
                    _ => Some(format!("{f}")),
                };
            }
            if matches!(kw, Some("real" | "shortreal" | "realtime")) {
                return lit.parse::<f64>().ok().map(|f| format!("{f}"));
            }
        }
        let shape = dtype.and_then(|d| self.int_shape(d, scope, env, 0));
        match toks.as_slice() {
            ["$"] => return Some("$".into()),
            // `'0`, `'1`: every bit of the target.
            [fill @ ("'0" | "'1")] => {
                let (w, s) = shape?;
                let v: i128 = if *fill == "'1" { -1 } else { 0 };
                return Some(CVal::new(w, s, v).show());
            }
            _ => {}
        }
        if t.kind(v) == AssignPattern {
            // A packed struct or array is one integer.
            if let Some(d) = dtype.filter(|_| !self.unpacked_decl(r(v))) {
                if let Some(c) = self.eval_typed(r(v), packed::Ty::of(d, scope), scope, env, 0) {
                    if self.width(packed::Ty::of(d, scope), env, 0).is_some() && self.packed_aggregate(d, scope, env) {
                        return Some(c.show());
                    }
                }
            }
            return self.aggregate_value(r(v), dtype, shape, scope, env);
        }
        // A constant unpacked array named by another (`= pkg::Rst`).
        if matches!(t.kind(v), NameExpr | ScopedExpr) && self.unpacked_decl(r(v)) {
            if let Some((ddt, dv, ds)) = self.const_decl(r(v), scope) {
                if self.unpacked_decl(dv) {
                    return self.value_text(ddt, dv, ds, &Env::default());
                }
            }
        }
        let two_state = dtype.is_some_and(|d| self.two_state(d));
        let _invalid = self.enter_invalid_scope();
        let Some(c) = self.eval_xz(r(v), scope, env, two_state) else {
            return self.eval.invalid.get().then(|| "<unset>".into());
        };
        let c = match shape {
            Some((w, s)) if c.w < w => {
                // Sized by the target (IEEE 11.6).
                self.eval_ctx(r(v), w, s, scope, env, 0).unwrap_or_else(|| c.cast(w, s))
            }
            Some((w, s)) => c.cast(w, s),
            None => c,
        };
        Some(if two_state { c.two_state() } else { c }.show())
    }

    /// A constant unpacked array, `'{a, b, c}`, as slang prints it:
    /// `[a,b,c]`, each element in the element type.
    /// The declaration of a constant named by `e` (`X`, `pkg::X`): its
    /// type, value and scope.
    fn const_decl(&self, e: NodeRef, scope: usize) -> Option<(Option<NodeRef>, NodeRef, usize)> {
        let toks = self.toks_of(e);
        let (name, mut cur) = match toks.as_slice() {
            [n] => (*n, Some(scope)),
            [p, "::", n] => (*n, Some(*self.packages.get(*p)?)),
            _ => return None,
        };
        while let Some(s) = cur {
            if let Some(&(dt, val)) = self.scopes[s].consts.get(name) {
                return Some((dt, val?, s));
            }
            for (pkg, item) in &self.scopes[s].imports {
                if item.as_deref().is_none_or(|i| i == name) {
                    if let Some(&p) = self.packages.get(pkg) {
                        if let Some(&(dt, val)) = self.scopes[p].consts.get(name) {
                            return Some((dt, val?, p));
                        }
                    }
                }
            }
            cur = self.scopes[s].parent;
        }
        None
    }

    fn aggregate_value(
        &self,
        v: NodeRef,
        dtype: Option<NodeRef>,
        shape: Option<(u32, bool)>,
        scope: usize,
        env: &Env,
    ) -> Option<String> {
        let own = self.own_tokens(v);
        // Keyed and default patterns are not plain lists.
        if own.contains(&":") {
            return None;
        }
        let mut out = Vec::new();
        for e in self.children(v).into_iter().filter(|c| body_is_expr(self.kind(*c)) || self.kind(*c) == AssignPattern)
        {
            // Elements of the declared element type (a packed struct too).
            if let Some(d) = dtype.filter(|d| self.packed_aggregate(*d, scope, env) || self.kind(e) == AssignPattern) {
                out.push(self.eval_typed(e, packed::Ty::of(d, scope), scope, env, 0)?.show());
                continue;
            }
            if self.kind(e) == AssignPattern {
                return None;
            }
            let c = self.eval(e, scope, env, 0)?;
            let c = if dtype.is_some_and(|d| self.two_state(d)) { c.two_state() } else { c };
            out.push(match shape {
                Some((w, s)) => c.cast(w, s).show(),
                None => c.show(),
            });
        }
        Some(format!("[{}]", out.join(",")))
    }

    /// The type of a parameter declared without one: its value's.
    pub(crate) fn value_type(&self, v: NodeRef, scope: usize, env: &Env) -> String {
        let toks = self.toks_of(v);
        if let [lit] = toks.as_slice() {
            if lit.starts_with('"') {
                let n = lit.len().saturating_sub(2).max(1) * 8;
                return format!("logic[{}:0]", n - 1);
            }
            if lit.contains('.') || (lit.contains(['e', 'E']) && !lit.contains('\'') && lit.parse::<f64>().is_ok()) {
                return "real".into();
            }
        }
        match self.eval(v, scope, env, 0) {
            Some(c) => {
                let sign = if c.s { " signed" } else { "" };
                format!("logic{sign}[{}:0]", c.w.max(1) - 1)
            }
            None => "logic".into(),
        }
    }
}

/// A based literal whose digits are all x.
fn all_x(t: &str) -> bool {
    match t.find('\'') {
        Some(i) => t[i + 1..]
            .trim_start_matches(['s', 'S'])
            .get(1..)
            .is_some_and(|d| !d.is_empty() && d.chars().all(|c| matches!(c, 'x' | 'X' | '_'))),
        None => false,
    }
}

/// 1ns, the time unit without a `timescale, as a power of ten femtoseconds.
const DEFAULT_TIME_UNIT: i32 = 6;

/// A time unit suffix as a power of ten femtoseconds.
fn time_exp(u: &str) -> Option<i32> {
    Some(match u {
        "fs" => 0,
        "ps" => 3,
        "ns" => 6,
        "us" => 9,
        "ms" => 12,
        "s" => 15,
        _ => return None,
    })
}
