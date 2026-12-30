//! Type string formatting (`Type::toString` parity): declarations, aliases, classes, enums, and structs.

use super::*;

impl<'t> Builder<'t> {
    /// How slang prints a declaration's type: its data type (`None` for an
    /// implicit one) and the unpacked dimensions after the declared name.
    pub(crate) fn type_string(
        &self,
        dt: Option<NodeRef>,
        item: Option<NodeRef>,
        scope: usize,
        env: &Env,
        canonical: bool,
    ) -> String {
        let dims: Vec<NodeRef> =
            item.map(|i| self.children(i).into_iter().filter(|c| self.kind(*c) == Dim).collect()).unwrap_or_default();
        if dims.iter().any(|&d| self.dim_is_error(d, scope, env, true)) {
            return "<error>".into();
        }
        if dims.is_empty() {
            return match dt {
                Some(d) => self.ts(d, scope, env, canonical, 0),
                None => "logic".into(),
            };
        }
        // Only the type itself is canonical: an array keeps its element's
        // alias, unless that alias is an unpacked array itself, whose
        // dimensions then follow ours.
        let mut text = self.unpacked(&dims, scope, env);
        let mut cur = dt.map(|d| (d, scope));
        for _ in 0..16 {
            let Some((d, s)) = cur else { break };
            match self.lookup_type(d, s) {
                Some(Found::Typedef(t, ts)) if self.child(t, Dim).is_some() => {
                    let tdims: Vec<NodeRef> = self.children(t).into_iter().filter(|c| self.kind(*c) == Dim).collect();
                    let tenv = self.scope_env(ts, env);
                    text.push_str(&self.unpacked(&tdims, ts, &tenv));
                    cur = self.child(t, DataType).map(|i| (i, ts));
                }
                _ => break,
            }
        }
        let base = match cur {
            Some((d, s)) => self.ts(d, s, env, false, 0),
            None => "logic".into(),
        };
        format!("{base}${text}")
    }

    fn unpacked(&self, dims: &[NodeRef], scope: usize, env: &Env) -> String {
        let mut s = String::new();
        for &d in dims {
            let inner = {
                let t = self.toks_of(d);
                // A dimension the parser recovered from may have lost a bracket.
                t.get(1..t.len().saturating_sub(1)).unwrap_or_default().to_vec()
            };
            let text = match inner.as_slice() {
                [] => String::new(),
                ["$"] => "$".into(),
                ["*"] => "*".into(),
                ["$", ":", ..] => match self
                    .children(d)
                    .into_iter()
                    .find(|c| body_is_expr(self.kind(*c)))
                    .and_then(|e| self.eval(e, scope, env, 0))
                {
                    Some(v) => format!("$:{}", v.i()),
                    None => inner.concat(),
                },
                _ => {
                    if let Some(t) = self.child(d, DataType) {
                        self.ts(t, scope, env, false, 0)
                    } else if self.dim_shape(d, scope, 0) == TypeShape::AssociativeArray {
                        // `[key_t]` parsed as a name.
                        let e = self.children(d).into_iter().next();
                        e.map_or(inner.concat(), |e| self.ts(e, scope, env, false, 0))
                    } else {
                        match self.dim_range(d, scope, env) {
                            Some((a, b)) => format!("{a}:{b}"),
                            None => inner.concat(),
                        }
                    }
                }
            };
            s.push('[');
            s.push_str(&text);
            s.push(']');
        }
        s
    }

    /// The packed dimensions written after a type name (`fu_data_t [N-1:0]`),
    /// as slang prints them after the alias.
    fn alias_dims(&self, dt: NodeRef, scope: usize, env: &Env) -> String {
        let mut s = String::new();
        for d in self.children(dt) {
            if self.kind(d) == Dim {
                match self.dim_range(d, scope, env) {
                    Some((a, b)) => s.push_str(&format!("[{a}:{b}]")),
                    None => s.push_str(&self.toks_of(d).concat()),
                }
            }
        }
        s
    }

    /// `v_t [1:0]` with `v_t` a packed vector (`logic [3:0]`): slang makes
    /// one packed array of both and prints it without the alias,
    /// `logic[1:0][3:0]`. None when there are no dimensions after the
    /// alias or it is not such a vector (a struct, `int`, a scalar keep it).
    fn merged_vector(&self, dt: NodeRef, scope: usize, env: &Env, outer: &str, depth: usize) -> Option<String> {
        if outer.is_empty() {
            return None;
        }
        let inner = self.ts(dt, scope, env, true, depth + 1);
        let at = inner.find('[')?;
        let base = &inner[..at];
        let simple = matches!(
            base,
            "logic" | "bit" | "reg" | "logic signed" | "bit signed" | "reg signed" | "logic unsigned" | "bit unsigned"
        );
        (simple && !inner.contains('$')).then(|| format!("{base}{outer}{}", &inner[at..]))
    }

    /// A data type (or a name standing for one) as slang prints it.
    pub(crate) fn ts(&self, dt: NodeRef, scope: usize, env: &Env, canonical: bool, depth: usize) -> String {
        if depth > 24 {
            return String::new();
        }
        let dt = if self.kind(dt) == TypeExpr { self.child(dt, DataType).unwrap_or(dt) } else { dt };
        let toks = self.toks_of(dt);
        let own = self.own_tokens(dt);
        let Some(&first) = toks.first() else {
            return "logic".into();
        };
        let kw = own.iter().find(|t| INT_TYPES.contains(t)).copied();
        let implicit = kw.is_none() && matches!(first, "signed" | "unsigned" | "[");
        if kw.is_some() || implicit {
            let k = kw.unwrap_or("logic");
            let default_signed = int_width(k).1;
            let mut s = k.to_string();
            if own.contains(&"signed") && !default_signed {
                s.push_str(" signed");
            }
            if own.contains(&"unsigned") && default_signed {
                s.push_str(" unsigned");
            }
            for d in self.children(dt) {
                if self.kind(d) == Dim {
                    if self.dim_is_error(d, scope, env, false) {
                        return "<error>".into();
                    }
                    match self.dim_range(d, scope, env) {
                        Some((a, b)) => s.push_str(&format!("[{a}:{b}]")),
                        None => s.push_str(&self.toks_of(d).concat()),
                    }
                }
            }
            return s;
        }
        match first {
            "string" | "event" | "chandle" | "real" | "shortreal" | "realtime" | "void" => {
                return first.to_string();
            }
            "virtual" => {
                let names: Vec<&str> =
                    toks.iter().skip(1).filter(|t| **t != "interface").take_while(|t| **t != "#").copied().collect();
                let name = names.first().copied().unwrap_or("");
                let params = self.interface_params(name, dt, scope, env);
                return format!("{name}{params}{}", names[1.min(names.len())..].concat());
            }
            "enum" => return self.enum_string(dt, scope, env, None),
            "struct" | "union" => return self.struct_string(dt, scope, env, None),
            _ => {}
        }
        let segs = self.type_path_segments(dt);
        let path: Vec<&str> = if !segs.is_empty() {
            segs.iter().map(|(s, _)| *s).collect()
        } else {
            toks.iter().take_while(|t| **t != "#" && **t != "[").filter(|t| **t != "::").copied().collect()
        };
        // A type parameter bound by the specialization.
        if path.len() == 1 {
            if let Some(b) = env.get(first) {
                if canonical {
                    return self.ts(b.node, b.scope, &b.env, true, depth + 1);
                }
            }
        }
        let (mut found, found_env) = match path.len() {
            0 => (None, env.clone()),
            1 => (self.lookup(path[0], scope, depth + 1), env.clone()),
            _ => match self.lookup_type_with_env(dt, scope, env) {
                Some((f, fe)) => (Some(f), fe),
                None => (self.lookup_path(&path, scope, depth + 1), env.clone()),
            },
        };
        // A specialization's identity sees typedefs local to a block.
        if found.is_none() && path.len() == 1 && self.eval.keying.get() {
            found = self.block_typedef(path[0], dt).map(|t| Found::Typedef(t, scope));
        }
        match found {
            Some(Found::Class(c)) => {
                let args = self.bind_args(c, dt, scope, env);
                if self.eval.keying.get() {
                    return self.class_key_at(c, &args, depth + 1);
                }
                self.class_string(c, &args, depth + 1)
            }
            Some(Found::Typedef(t, s)) => {
                let name = self.name_of(t).map(|n| n.0).unwrap_or_default();
                if !canonical {
                    let outer = self.alias_dims(dt, scope, env);
                    if let Some(v) = self.merged_vector(dt, scope, env, &outer, depth) {
                        return v;
                    }
                    return format!("{}{name}{outer}", self.scope_path(s));
                }
                let tenv = self.scope_env(s, &found_env);
                let inner = self.child(t, DataType);
                let dims: Vec<NodeRef> = self.children(t).into_iter().filter(|c| self.kind(*c) == Dim).collect();
                let alias = format!("{}{name}", self.scope_path(s));
                let base = match inner {
                    Some(i) if dims.is_empty() => match self.own_tokens(i).first().copied() {
                        Some("enum") => self.enum_string(i, s, &tenv, Some(&alias)),
                        Some("struct" | "union") => self.struct_string(i, s, &tenv, Some(&alias)),
                        _ => self.ts(i, s, &tenv, true, depth + 1),
                    },
                    Some(i) => self.ts(i, s, &tenv, false, depth + 1),
                    None => "logic".into(),
                };
                if dims.is_empty() {
                    base
                } else {
                    format!("{base}${}", self.unpacked(&dims, s, &tenv))
                }
            }
            Some(Found::Param(default, s)) => {
                let name = path[path.len() - 1];
                if !canonical {
                    let outer = self.alias_dims(dt, scope, env);
                    if let Some(v) = self.merged_vector(dt, scope, env, &outer, depth) {
                        return v;
                    }
                    return format!("{}{name}{outer}", self.scope_path(s));
                }
                match found_env.get(name) {
                    Some(b) => self.ts(b.node, b.scope, &b.env, true, depth + 1),
                    None => default.map_or(String::new(), |d| {
                        let p = self.scopes[s].parent.unwrap_or(s);
                        self.ts(d, p, &Env::default(), true, depth + 1)
                    }),
                }
            }
            // No name before `#` or `[`: not a type this can name; give
            // it back as written.
            None if path.is_empty() => toks.concat(),
            None => {
                if matches!(path.as_slice(), ["process", "state"] | ["std", "process", "state"]) {
                    return "enum{FINISHED=0,RUNNING=1,WAITING=2,SUSPENDED=3,KILLED=4}std::process::state".into();
                }
                let name = if path.len() == 2 && path[0] == "std" { path[1] } else { path[0] };
                match name {
                    "mailbox" | "weak_reference" => {
                        let arg = self
                            .child(dt, ParamList)
                            .and_then(|pl| self.child(pl, ArgList))
                            .and_then(|al| self.children(al).into_iter().find(|a| self.kind(*a) == Arg))
                            .and_then(|a| self.children(a).into_iter().next());
                        match arg {
                            Some(a) => {
                                format!("{name}#({})", self.ts(a, scope, env, false, depth + 1))
                            }
                            None => format!("{name}#(untyped)"),
                        }
                    }
                    "semaphore" | "process" => name.to_string(),
                    _ if self.undeclared_type(dt) => "<error>".into(),
                    _ => crate::model::format_type(&self.tree(dt).bare_text(dt.node)),
                }
            }
        }
    }

    /// `#(W=8)` for an interface with parameters: the vif's arguments or
    /// the defaults.
    fn interface_params(&self, name: &str, dt: NodeRef, scope: usize, env: &Env) -> String {
        let Some(&decl) = self.interfaces.get(name) else {
            return String::new();
        };
        let Some(pl) = self.child(decl, Header).and_then(|h| self.child(h, ParamList)) else {
            return String::new();
        };
        let args: Vec<NodeRef> = self
            .child(dt, ParamList)
            .and_then(|p| self.child(p, ArgList))
            .map(|al| self.children(al).into_iter().filter(|a| self.kind(*a) == Arg).collect())
            .unwrap_or_default();
        let mut out = Vec::new();
        let mut pos = 0;
        for p in self.children(pl) {
            if self.kind(p) != ParamDecl || self.own_tokens(p).contains(&"type") {
                continue;
            }
            let Some(d) = self.child(p, Declarator) else {
                continue;
            };
            let Some((pname, _)) = self.name_of(d) else {
                continue;
            };
            let default = self.children(d).into_iter().find(|c| body_is_expr(self.kind(*c)));
            let actual = args
                .iter()
                .find(|a| self.own_tokens(**a).get(1) == Some(&pname.as_str()))
                .or_else(|| args.get(pos).filter(|a| self.own_tokens(**a).first() != Some(&".")))
                .and_then(|a| self.children(*a).into_iter().find(|c| body_is_expr(self.kind(*c))));
            pos += 1;
            let v = match actual {
                Some(a) => self.eval(a, scope, env, 0),
                None => default.and_then(|e| self.eval(e, scope, &Env::default(), 0)),
            };
            let v = match (v, self.child(p, DataType).and_then(|t| self.int_shape(t, scope, env, 0))) {
                (Some(v), Some((w, s))) => Some(v.cast(w, s)),
                (v, _) => v,
            };
            out.push(format!("{pname}={}", v.map_or(String::new(), |v| v.show())));
        }
        if out.is_empty() {
            String::new()
        } else {
            format!("#({})", out.join(","))
        }
    }

    /// A specialization's identity: its name and its arguments with every
    /// typedef and parameter resolved (what slang compares, unlike the
    /// printed form, where `C::T` stands for whatever T is bound to).
    pub(crate) fn class_key(&self, c: usize, env: &Env) -> String {
        let _keying = self.enter_keying();
        self.class_key_at(c, env, 0)
    }

    fn class_key_at(&self, c: usize, env: &Env, depth: usize) -> String {
        let def = &self.classes[c];
        let mut s = format!("{}@{}:{}", def.name, def.scope, def.params.len());
        if !def.generic || depth > 24 {
            return s;
        }
        s.push_str("#(");
        let env = &self.complete_env(c, env);
        for (k, (name, is_type, default)) in def.params.iter().enumerate() {
            if k > 0 {
                s.push(',');
            }
            if *is_type {
                let printed = match env.get(name) {
                    Some(b) => self.ts(b.node, b.scope, &b.env, true, depth + 1),
                    None => default.map_or(String::new(), |d| self.ts(d, def.scope, env, true, depth + 1)),
                };
                s.push_str(&printed);
            } else {
                if let Some(b) = env.get(name) {
                    if let [lit] = self.toks_of(b.node).as_slice() {
                        if lit.starts_with('"') {
                            s.push_str(lit);
                            continue;
                        }
                    }
                }
                match self.const_named(name, def.scope, env, depth + 1) {
                    Some(v) => {
                        let shown = v.show();
                        // A string parameter holds a string, whatever
                        // integral form the value was computed in.
                        let is_string = self.scopes[def.scope]
                            .consts
                            .get(name)
                            .and_then(|(dt, _)| *dt)
                            .is_some_and(|dt| self.own_tokens(dt).first() == Some(&"string"));
                        match is_string.then(|| string_of(&v)).flatten() {
                            Some(lit) => s.push_str(&lit),
                            None => s.push_str(&shown),
                        }
                    }
                    None => {
                        if let Some(d) = default {
                            s.push_str(&self.tree(*d).bare_text(d.node));
                        }
                    }
                }
            }
        }
        s.push(')');
        s
    }

    /// `name#(args)` for a specialization, `name` otherwise.
    pub(crate) fn class_string(&self, c: usize, env: &Env, depth: usize) -> String {
        let def = &self.classes[c];
        let mut s = def.name.clone();
        if !def.generic || depth > 24 {
            return s;
        }
        s.push_str("#(");
        for (k, (name, is_type, default)) in def.params.iter().enumerate() {
            if k > 0 {
                s.push(',');
            }
            if *is_type {
                let printed = match env.get(name) {
                    Some(b) => {
                        // `C#(T)` inside C itself names the specialization
                        // being printed: its T stands for what T is bound to.
                        let mut b = b.clone();
                        let toks = self.toks_of(b.node);
                        if let [n] = toks.as_slice() {
                            if *default == Some(b.node) && def.params.iter().any(|p| p.0 == *n) {
                                // A default naming an earlier parameter
                                // (`RSP = REQ`) prints as that parameter.
                                s.push_str(&format!("{}{n}", self.scope_path(def.scope)));
                                continue;
                            }
                            if b.scope == def.scope {
                                if let Some(next) = b.env.get(*n).cloned() {
                                    b = next;
                                }
                            }
                        }
                        self.ts(b.node, b.scope, &b.env, false, depth + 1)
                    }
                    None => default.map_or(String::new(), |d| match self.toks_of(d).as_slice() {
                        // `RSP = REQ` prints as that parameter.
                        [n] if def.params.iter().any(|p| p.0 == *n) => {
                            format!("{}{n}", self.scope_path(def.scope))
                        }
                        _ => self.ts(d, def.scope, env, false, depth + 1),
                    }),
                };
                s.push_str(&printed);
            } else {
                // A string argument prints as written.
                if let Some(b) = env.get(name) {
                    if let Some(&lit) = self.toks_of(b.node).last() {
                        if lit.starts_with('"') {
                            s.push_str(lit);
                            continue;
                        }
                    }
                } else if let Some(d) = default {
                    if let Some(&lit) = self.toks_of(*d).last() {
                        if lit.starts_with('"') {
                            s.push_str(lit);
                            continue;
                        }
                    }
                }
                let v = self.const_named(name, def.scope, env, depth + 1);
                match v {
                    Some(v) => s.push_str(&v.show()),
                    None => {
                        if let Some(d) = default {
                            s.push_str(&self.tree(*d).bare_text(d.node));
                        }
                    }
                }
            }
        }
        s.push(')');
        s
    }

    /// The type a typedef names, as slang prints its target: an enum or
    /// struct carries the typedef's name, anything else is printed as written.
    pub(crate) fn typedef_target(&self, t: NodeRef, s: usize, env: &Env) -> String {
        let name = self.name_of(t).map(|n| n.0).unwrap_or_default();
        let alias = format!("{}{name}", self.scope_path(s));
        let dims: Vec<NodeRef> = self.children(t).into_iter().filter(|c| self.kind(*c) == Dim).collect();
        let Some(i) = self.child(t, DataType) else {
            return "logic".into();
        };
        let base = match self.own_tokens(i).first().copied() {
            Some("enum") if dims.is_empty() => self.enum_string(i, s, env, Some(&alias)),
            Some("struct" | "union") if dims.is_empty() => self.struct_string(i, s, env, Some(&alias)),
            _ => self.ts(i, s, env, false, 0),
        };
        if dims.is_empty() {
            base
        } else {
            format!("{base}${}", self.unpacked(&dims, s, env))
        }
    }

    fn enum_string(&self, dt: NodeRef, scope: usize, env: &Env, alias: Option<&str>) -> String {
        if !env.is_empty() {
            return self.enum_string_of(dt, scope, env, alias);
        }
        let key = (dt.tree, dt.node, scope, alias.map(str::to_string));
        if let Some(v) = self.cache.enum_strings.borrow().get(&key) {
            return v.clone();
        }
        let v = self.enum_string_of(dt, scope, env, alias);
        self.cache.enum_strings.borrow_mut().insert(key, v.clone());
        v
    }

    fn enum_string_of(&self, dt: NodeRef, scope: usize, env: &Env, alias: Option<&str>) -> String {
        let vals = self.enum_values(dt, scope, env, 0);
        let body: Vec<String> = vals.iter().map(|(n, v)| format!("{n}={}", v.show_dec())).collect();
        let name = match alias {
            Some(a) => a.to_string(),
            None => format!("{}e$1", self.scope_path(scope)),
        };
        format!("enum{{{}}}{name}", body.join(","))
    }

    fn struct_string(&self, dt: NodeRef, scope: usize, env: &Env, _alias: Option<&str>) -> String {
        let own = self.own_tokens(dt);
        let kind = own[0];
        let mut s = kind.to_string();
        if own.contains(&"packed") || (kind == "union" && own.contains(&"soft")) {
            s.push_str(" packed");
        }
        if own.contains(&"tagged") {
            s.push_str(" tagged");
        }
        if own.contains(&"signed") {
            s.push_str(" signed");
        }
        s.push('{');
        for m in self.children(dt) {
            if self.kind(m) != DataDecl {
                continue;
            }
            let mdt = self.child(m, DataType);
            for d in self.children(m) {
                if self.kind(d) == Declarator {
                    if let Some((n, _)) = self.name_of(d) {
                        let t = self.type_string(mdt, Some(d), scope, env, false);
                        s.push_str(&format!("{t} {n};"));
                    }
                }
            }
        }
        s.push('}');
        // slang names anonymous structs `s$N` / `u$N` in their scope, by
        // the order it created them.
        let letter = if kind == "union" { 'u' } else { 's' };
        let n = self.anon_index(dt, scope, kind);
        format!("{s}{}{letter}${n}", self.scope_path(scope))
    }

    /// 1-based position of a struct or union type among those of the same
    /// kind declared directly in its scope's typedefs, in source order.
    fn anon_index(&self, dt: NodeRef, scope: usize, kind: &str) -> usize {
        let mut all: Vec<NodeRef> = self.scopes[scope]
            .typedefs
            .values()
            .filter_map(|&t| self.child(t, DataType))
            .filter(|d| self.own_tokens(*d).first() == Some(&kind))
            .collect();
        all.sort_by_key(|d| (d.tree, self.tokens(*d).first().copied().unwrap_or(0)));
        all.iter().position(|d| *d == dt).map_or(1, |p| p + 1)
    }
}

/// The string literal a value's bytes spell (NULs dropped).
fn string_of(v: &CVal) -> Option<String> {
    if !v.known() {
        return None;
    }
    let bits = v.bits_v();
    let n = v.w.div_ceil(8);
    let mut out = String::from("\"");
    for k in (0..n).rev() {
        let b = bits.bits(k * 8, 8).to_i128()? as u8;
        if b != 0 {
            out.push(b as char);
        }
    }
    out.push('"');
    Some(out)
}
