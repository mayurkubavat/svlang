//! Integral type shapes, qualified type-path resolution, dimension bounds, and signal widths.

use super::*;

impl<'t> Builder<'t> {
    /// Width and signedness of an integral data type, if it is one.
    pub(crate) fn int_shape(&self, dt: NodeRef, scope: usize, env: &Env, depth: usize) -> Option<(u32, bool)> {
        if depth > MAX_EVAL_DEPTH {
            return None;
        }
        let dt = if self.kind(dt) == TypeExpr { self.child(dt, DataType).unwrap_or(dt) } else { dt };
        let own = self.own_tokens(dt);
        let kw = own.iter().find(|t| INT_TYPES.contains(t)).copied();
        let implicit = kw.is_none()
            && own.iter().all(|t| matches!(*t, "signed" | "unsigned" | "parameter" | "localparam"))
            && (!own.is_empty() || self.child(dt, Dim).is_some());
        if kw.is_none() && !implicit {
            // `type(...)` operator (IEEE 1800-2023 §6.23).
            if own.first() == Some(&"type") {
                let arg = self.children(dt).into_iter().find(|c| self.kind(*c) != Dim)?;
                let rty = self.rtl_type_of_type_op(arg, scope, env, None, depth + 1);
                let (mut w, mut sg, _) = rty.integral_shape()?;
                if own.contains(&"signed") {
                    sg = true;
                } else if own.contains(&"unsigned") {
                    sg = false;
                }
                for d in self.children(dt) {
                    if self.kind(d) == Dim {
                        let (a, b) = self.dim_range_depth(d, scope, env, depth + 1)?;
                        let cnt = range_len_u32(a, b, MAX_BIT_WIDTH)?;
                        w = w.checked_mul(cnt).filter(|&tw| tw <= MAX_BIT_WIDTH)?;
                    }
                }
                return Some((w, sg));
            }
            // A typedef of an integral type (including `pkg::C#(8)::vec_t` and `pkg::t signed`).
            let segs = self.type_path_segments(dt);
            if !segs.is_empty() {
                if let [(name, None)] = segs.as_slice() {
                    if let Some(bd) = env.get(*name) {
                        let r = {
                            let _inst = self.maybe_replace_inst(bd.vals.clone());
                            self.int_shape(bd.node, bd.scope, &bd.env, depth + 1)
                        };
                        if let Some((mut w, mut sg)) = r {
                            if own.contains(&"signed") {
                                sg = true;
                            } else if own.contains(&"unsigned") {
                                sg = false;
                            }
                            for d in self.children(dt) {
                                if self.kind(d) == Dim {
                                    let (a, b) = self.dim_range_depth(d, scope, env, depth + 1)?;
                                    let cnt = range_len_u32(a, b, MAX_BIT_WIDTH)?;
                                    w = w.checked_mul(cnt).filter(|&tw| tw <= MAX_BIT_WIDTH)?;
                                }
                            }
                            return Some((w, sg));
                        }
                    }
                    let mut cur = Some(scope);
                    while let Some(c) = cur {
                        if let Some(d) = self.scopes[c].type_params.get(*name) {
                            return self.int_shape((*d)?, c, env, depth + 1);
                        }
                        cur = self.scopes[c].parent;
                    }
                    if let Some(t) = self.block_typedef(name, dt) {
                        if self.child(t, Dim).is_none() {
                            if let Some(inner) = self.child(t, DataType) {
                                let (mut w, mut sg) = self.int_shape(inner, scope, env, depth + 1)?;
                                if own.contains(&"signed") {
                                    sg = true;
                                } else if own.contains(&"unsigned") {
                                    sg = false;
                                }
                                for d in self.children(dt) {
                                    if self.kind(d) == Dim {
                                        let (a, b) = self.dim_range_depth(d, scope, env, depth + 1)?;
                                        let cnt = range_len_u32(a, b, MAX_BIT_WIDTH)?;
                                        w = w.checked_mul(cnt).filter(|&tw| tw <= MAX_BIT_WIDTH)?;
                                    }
                                }
                                return Some((w, sg));
                            }
                        }
                    }
                }
                if let Some((Found::Typedef(t, s), tenv)) = self.lookup_type_with_env(dt, scope, env) {
                    let inner = self.child(t, DataType)?;
                    if self.child(t, Dim).is_some() {
                        return None;
                    }
                    let inner_res = {
                        let _inst = matches!(self.scopes[s].kind, ScopeKind::Class(_))
                            .then(|| self.replace_inst(crate::elab::Vals::default()));
                        self.int_shape(inner, s, &tenv, depth + 1)
                    };
                    let (mut w, mut sg) = inner_res?;
                    if own.contains(&"signed") {
                        sg = true;
                    } else if own.contains(&"unsigned") {
                        sg = false;
                    }
                    // `pkg::t [N-1:0]`: the use site's own packed dimensions.
                    for d in self.children(dt) {
                        if self.kind(d) == Dim {
                            let (a, b) = self.dim_range_depth(d, scope, env, depth + 1)?;
                            let cnt = range_len_u32(a, b, MAX_BIT_WIDTH)?;
                            w = w.checked_mul(cnt).filter(|&tw| tw <= MAX_BIT_WIDTH)?;
                        }
                    }
                    return Some((w, sg));
                }
            }
            if matches!(own.first(), Some(&"struct" | &"union"))
                && (own.contains(&"packed") || (own.first() == Some(&"union") && own.contains(&"soft")))
            {
                // Members' widths: summed, or the widest for a union.
                let union = own.first() == Some(&"union");
                let mut w: u32 = 0;
                for m in self.children(dt) {
                    if self.kind(m) != DataDecl {
                        continue;
                    }
                    let (mw, _) = self.int_shape(self.child(m, DataType)?, scope, env, depth + 1)?;
                    let n = self.children(m).into_iter().filter(|d| self.kind(*d) == Declarator).count() as u32;
                    w = if union { w.max(mw) } else { w.checked_add(mw.checked_mul(n)?)? };
                    if w > MAX_BIT_WIDTH {
                        return None;
                    }
                }
                let mut w = w.max(1);
                for d in self.children(dt) {
                    if self.kind(d) == Dim {
                        let (a, b) = self.dim_range_depth(d, scope, env, depth + 1)?;
                        let cnt = range_len_u32(a, b, MAX_BIT_WIDTH)?;
                        w = w.checked_mul(cnt).filter(|&tw| tw <= MAX_BIT_WIDTH)?;
                    }
                }
                return Some((w, own.contains(&"signed")));
            }
            if own.first() == Some(&"enum") {
                return Some(match self.child(dt, DataType) {
                    Some(b) => self.int_shape(b, scope, env, depth + 1)?,
                    None => (32, true),
                });
            }
            return None;
        }
        let (mut w, mut s) = kw.map_or((1, false), int_width);
        if own.contains(&"signed") {
            s = true;
        }
        if own.contains(&"unsigned") {
            s = false;
        }
        for d in self.children(dt) {
            if self.kind(d) == Dim {
                let (a, b) = self.dim_range_depth(d, scope, env, depth + 1)?;
                let cnt = range_len_u32(a, b, MAX_BIT_WIDTH)?;
                w = w.checked_mul(cnt).filter(|&tw| tw <= MAX_BIT_WIDTH)?;
            }
        }
        Some((w, s))
    }

    /// Splits a qualified type path (`pkg::cls#(P)::t`) into `(segment_name, optional_param_list)` pairs.
    pub(crate) fn type_path_segments(&self, dt: NodeRef) -> Vec<(&str, Option<NodeRef>)> {
        let t = self.tree(dt);
        match self.kind(dt) {
            DataType => {
                let mut segs: Vec<(&str, Option<NodeRef>)> = Vec::new();
                for ch in &t.node(dt.node).children {
                    match *ch {
                        sv_syntax::Child::Token(ti) => {
                            let tok = &t.tokens[ti as usize];
                            if tok.kind.is_trivia() {
                                continue;
                            }
                            let s = &*tok.text;
                            if s == "[" {
                                break;
                            }
                            if matches!(s, "::" | "signed" | "unsigned") {
                                continue;
                            }
                            if matches!(
                                s,
                                "struct"
                                    | "union"
                                    | "enum"
                                    | "virtual"
                                    | "interface"
                                    | "type"
                                    | "untyped"
                                    | "sequence"
                                    | "property"
                                    | "."
                            ) || INT_TYPES.contains(&s)
                                || matches!(
                                    s,
                                    "real" | "shortreal" | "realtime" | "string" | "chandle" | "event" | "void"
                                )
                            {
                                return Vec::new();
                            }
                            segs.push((s, None));
                        }
                        sv_syntax::Child::Node(nid) => {
                            let k = t.kind(nid);
                            if k == Dim {
                                break;
                            }
                            if k == ParamList {
                                if let Some(last) = segs.last_mut() {
                                    last.1 = Some(NodeRef { tree: dt.tree, node: nid });
                                }
                            }
                        }
                    }
                }
                segs
            }
            NameExpr => {
                let own = self.own_tokens(dt);
                let Some(&name) = own.first() else { return Vec::new() };
                if matches!(name, "type" | "this" | "super" | "null" | "$" | "local") {
                    return Vec::new();
                }
                let pl = self.child(dt, ParamList);
                vec![(name, pl)]
            }
            ScopedExpr => {
                let mut segs = Vec::new();
                if let Some(lhs) =
                    self.children(dt).into_iter().find(|c| matches!(self.kind(*c), NameExpr | ScopedExpr))
                {
                    segs = self.type_path_segments(lhs);
                }
                if segs.is_empty() {
                    return Vec::new();
                }
                let own = self.own_tokens(dt);
                let Some(&name) = own.iter().rev().find(|&&tok| tok != "::") else { return Vec::new() };
                let pl = self.child(dt, ParamList);
                segs.push((name, pl));
                segs
            }
            _ => Vec::new(),
        }
    }

    /// Resolves a `DataType` reference from `scope` under `env`, returning the target declaration and its specialization [`Env`].
    pub(crate) fn lookup_type_with_env(&self, dt: NodeRef, scope: usize, env: &Env) -> Option<(Found, Env)> {
        let segs = self.type_path_segments(dt);
        match segs.len() {
            0 => None,
            1 => {
                let f = self.lookup(segs[0].0, scope, 0)?;
                let out_env = match (&f, segs[0].1) {
                    (Found::Class(c), Some(pl)) => self.bind_args_from_pl(*c, pl, scope, env),
                    _ => env.clone(),
                };
                Some((f, out_env))
            }
            _ => {
                let (mut cur_scope, mut cur_env) = if let Some(&p) = self.packages.get(segs[0].0) {
                    (p, env.clone())
                } else {
                    match self.lookup(segs[0].0, scope, 0)? {
                        Found::Class(c) => {
                            let ce = match segs[0].1 {
                                Some(pl) => self.bind_args_from_pl(c, pl, scope, env),
                                None => Env::default(),
                            };
                            (self.classes[c].scope, ce)
                        }
                        Found::Typedef(t, s) => {
                            let info = self.resolve_typedef(t, s, env, 1);
                            let Resolved::Class(c) = info.resolved else { return None };
                            (self.classes[c].scope, info.args)
                        }
                        _ => return None,
                    }
                };
                for (k, &(seg, pl)) in segs[1..].iter().enumerate() {
                    let last = k == segs.len() - 2;
                    let f = self.lookup_in(seg, cur_scope, 1)?;
                    if last {
                        let out_env = match (&f, pl) {
                            (Found::Class(c), Some(p)) => self.bind_args_from_pl(*c, p, scope, env),
                            _ => cur_env,
                        };
                        return Some((f, out_env));
                    }
                    match f {
                        Found::Class(c) => {
                            cur_scope = self.classes[c].scope;
                            cur_env = match pl {
                                Some(p) => self.bind_args_from_pl(c, p, scope, env),
                                None => Env::default(),
                            };
                        }
                        Found::Typedef(t, s) => {
                            let info = self.resolve_typedef(t, s, &cur_env, 1);
                            let Resolved::Class(c) = info.resolved else { return None };
                            cur_scope = self.classes[c].scope;
                            cur_env = info.args;
                        }
                        _ => return None,
                    }
                }
                None
            }
        }
    }

    /// Resolves a `DataType` reference from `scope` using an empty type-parameter environment.
    pub(crate) fn lookup_type_pub(&self, dt: NodeRef, scope: usize) -> Option<Found> {
        self.lookup_type(dt, scope)
    }

    /// Resolves a `DataType` reference from `scope` (typedef, class, or type parameter).
    pub(crate) fn lookup_type(&self, dt: NodeRef, scope: usize) -> Option<Found> {
        let segs = self.type_path_segments(dt);
        if !segs.is_empty() {
            let path: Vec<&str> = segs.into_iter().map(|(s, _)| s).collect();
            return match path.len() {
                0 => None,
                1 => self.lookup(path[0], scope, 0),
                _ => self.lookup_path(&path, scope, 0),
            };
        }
        let toks = self.toks_of(dt);
        let path: Vec<&str> =
            toks.iter().take_while(|t| **t != "#" && **t != "[").filter(|t| **t != "::").copied().collect();
        match path.len() {
            0 => None,
            1 => self.lookup(path[0], scope, 0),
            _ => self.lookup_path(&path, scope, 0),
        }
    }

    /// The bounds of a `[a:b]` or `[n]` dimension.
    /// A dimension slang rejects, which makes the declaration's type an
    /// error: a division or modulo by a constant zero in a bound, or (when
    /// `unpacked`) a size `[N]` that is not positive.
    pub(crate) fn dim_is_error(&self, d: NodeRef, scope: usize, env: &Env, unpacked: bool) -> bool {
        let exprs: Vec<NodeRef> = self.children(d).into_iter().filter(|c| body_is_expr(self.kind(*c))).collect();
        if unpacked && !self.own_tokens(d).contains(&":") {
            if let [n] = exprs.as_slice() {
                if self.eval(*n, scope, env, 0).and_then(dim_bound).is_some_and(|v| v <= 0) {
                    return true;
                }
            }
        }
        let mut todo = exprs;
        while let Some(e) = todo.pop() {
            let kids = self.children(e);
            if self.kind(e) == BinaryExpr && self.own_tokens(e).iter().any(|t| matches!(*t, "/" | "%")) {
                if let [_, r] = kids.as_slice() {
                    if self.eval(*r, scope, env, 0).is_some_and(|v| v.known() && v.i() == 0) {
                        return true;
                    }
                }
            }
            todo.extend(kids);
        }
        false
    }

    /// Evaluates a packed or unpacked dimension `[left:right]` or `[size]` to `(left, right)` bounds.
    pub(crate) fn dim_range(&self, d: NodeRef, scope: usize, env: &Env) -> Option<(i128, i128)> {
        self.dim_range_depth(d, scope, env, 0)
    }

    /// Evaluates a dimension node to `(left, right)` bounds with an explicit recursion depth budget.
    pub(crate) fn dim_range_depth(&self, d: NodeRef, scope: usize, env: &Env, depth: usize) -> Option<(i128, i128)> {
        if depth > MAX_EVAL_DEPTH {
            return None;
        }
        let _visiting = self.enter_dim_visiting(d)?;
        let exprs: Vec<NodeRef> = self.children(d).into_iter().filter(|c| body_is_expr(self.kind(*c))).collect();
        let own = self.own_tokens(d);
        match exprs.as_slice() {
            [a, b] if own.contains(&":") => Some((
                dim_bound(self.eval(*a, scope, env, depth + 1)?)?,
                dim_bound(self.eval(*b, scope, env, depth + 1)?)?,
            )),
            [n] if !own.contains(&":") => {
                self.eval(*n, scope, env, depth + 1).and_then(dim_bound).map(|hi| (0, hi - 1))
            }
            _ => None,
        }
    }

    /// `$bits` of a value: a constant's width, or the width of a signal, a member of
    /// one, or a concatenation of them, from the signals elaboration has declared.
    pub(super) fn value_bits(&self, e: NodeRef, scope: usize, env: &Env, depth: usize) -> Option<u32> {
        if depth > 64 {
            return None;
        }
        if let Some(v) = self.eval(e, scope, env, depth + 1) {
            return Some(v.w);
        }
        match self.kind(e) {
            ParenExpr => self.value_bits(*self.children(e).first()?, scope, env, depth + 1),
            // `{a, b}` only: a replication has a count in front of its inner braces.
            ConcatExpr if self.own_tokens(e).iter().all(|t| matches!(*t, "{" | "}" | ",")) => {
                let mut total = 0u32;
                for k in self.children(e) {
                    if self.kind(k) == ConcatExpr {
                        return None;
                    }
                    total = total.checked_add(self.value_bits(k, scope, env, depth + 1)?)?;
                }
                Some(total)
            }
            ConcatExpr if self.own_tokens(e).iter().any(|t| matches!(*t, "<<" | ">>")) => {
                let t = self.tree(e);
                let mut braces = 0u32;
                let mut total = 0u32;
                let mut after_with = false;
                for c in &t.node(e.node).children {
                    match *c {
                        sv_syntax::Child::Token(i) => match &*t.tokens[i as usize].text {
                            "{" => braces += 1,
                            "with" if braces >= 2 => after_with = true,
                            "," if braces >= 2 => after_with = false,
                            _ => {}
                        },
                        sv_syntax::Child::Node(n) if braces >= 2 => {
                            if after_with {
                                return None;
                            }
                            let nr = NodeRef { tree: e.tree, node: n };
                            total = total.checked_add(self.value_bits(nr, scope, env, depth + 1)?)?;
                        }
                        _ => {}
                    }
                }
                Some(total)
            }
            NameExpr | MemberExpr | SelectExpr => self.signal_type(e, scope, env, depth + 1)?.total_bits(),
            _ => None,
        }
    }

    /// The type of a signal of the instance being elaborated, or of a member/element of one.
    pub(crate) fn signal_type(&self, e: NodeRef, scope: usize, env: &Env, depth: usize) -> Option<RtlType> {
        if self.eval.sig_off.get() > 0 || depth > 64 {
            return None;
        }
        match self.kind(e) {
            NameExpr => {
                let toks = self.toks_of(e);
                let [name] = toks.as_slice() else { return None };
                let name = name.strip_prefix('\\').unwrap_or(name);
                let scopes = self.eval.sig_scopes.borrow();
                let top = scopes.last()?;
                // Innermost generate scope first, then outward to the instance.
                let mut prefix = top.prefix.as_str();
                loop {
                    let key = if prefix.is_empty() { name.to_string() } else { format!("{prefix}.{name}") };
                    if let Some(ty) = top.types.get(&key) {
                        return Some(ty.clone());
                    }
                    if prefix.is_empty() {
                        return None;
                    }
                    prefix = prefix.rsplit_once('.').map_or("", |(outer, _)| outer);
                }
            }
            MemberExpr => {
                let base = self.signal_type(*self.children(e).first()?, scope, env, depth + 1)?;
                let member = *self.own_tokens(e).last()?;
                if let Some(pf) = base.packed_field(member) {
                    return Some(pf.ty.clone());
                }
                if let RtlType::UnpackedStruct { fields, .. } = &base {
                    return fields.iter().find(|(n, _)| n == member).map(|(_, t)| t.clone());
                }
                None
            }
            SelectExpr => {
                let kids = self.children(e);
                let base = self.signal_type(*kids.first()?, scope, env, depth + 1)?;
                let own = self.own_tokens(e);
                let has_colon = own.iter().any(|t| matches!(*t, ":" | "+:" | "-:"));
                match base {
                    RtlType::UnpackedArray { elem, dims } if !dims.is_empty() => {
                        if has_colon {
                            let (hi, lo) = (*kids.get(1)?, *kids.get(2)?);
                            let (hv, lv) =
                                (self.eval(hi, scope, env, depth + 1)?.i(), self.eval(lo, scope, env, depth + 1)?.i());
                            let mut new_dims = dims;
                            new_dims[0] = if own.contains(&"+:") {
                                (hv, hv + lv - 1)
                            } else if own.contains(&"-:") {
                                (hv, hv - lv + 1)
                            } else {
                                (hv, lv)
                            };
                            Some(RtlType::UnpackedArray { elem, dims: new_dims })
                        } else if dims.len() > 1 {
                            Some(RtlType::UnpackedArray { elem, dims: dims[1..].to_vec() })
                        } else {
                            Some(*elem)
                        }
                    }
                    RtlType::PackedArray { elem, .. } if !has_colon => Some(*elem),
                    other if other.is_packed() => {
                        let four_state = other.is_four_state();
                        if !has_colon {
                            return Some(RtlType::Integral { width: 1, signed: false, four_state });
                        }
                        let (hi, lo) = (*kids.get(1)?, *kids.get(2)?);
                        let (hv, lv) =
                            (self.eval(hi, scope, env, depth + 1)?.i(), self.eval(lo, scope, env, depth + 1)?.i());
                        let width = if own.contains(&"+:") || own.contains(&"-:") {
                            u32::try_from(lv).ok().filter(|&w| w >= 1)?
                        } else {
                            u32::try_from((hv - lv).unsigned_abs().checked_add(1)?).ok()?
                        };
                        Some(RtlType::Integral { width, signed: false, four_state })
                    }
                    _ => None,
                }
            }
            _ => None,
        }
    }
}

/// A range bound as slang reads it: a known value as a 32-bit int
/// (`W - 1` with an unsigned `W` of 0 is -1).
fn dim_bound(c: CVal) -> Option<i128> {
    if !c.known() {
        return None;
    }
    Some(if c.w <= 32 { c.cast(32, true).i() } else { c.i() })
}
