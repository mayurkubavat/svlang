//! Lexical, package, class, inheritance, and type-argument lookup helpers for [`Builder`].

use std::rc::Rc;

use sv_syntax::SyntaxKind::*;

use super::{Bound, Builder, DeclTypeInfo, Env, Found, MethodDecls, NodeRef, Resolved, ScopeKind};
use crate::fx::{FxMap as HashMap, FxSet as HashSet};
use crate::TypeShape;

impl<'t> Builder<'t> {
    /// A name seen from `scope`: a class, a typedef (with the scope it lives
    /// in) or nothing.
    pub(crate) fn lookup(&self, name: &str, scope: usize, depth: usize) -> Option<Found> {
        if depth > 32 {
            return None;
        }
        let mut cur = Some(scope);
        while let Some(s) = cur {
            if let Some(f) = self.lookup_in(name, s, depth) {
                return Some(f);
            }
            cur = self.scopes[s].parent;
        }
        None
    }

    /// Declared in `s`, inherited into it (classes) or imported into it.
    pub(crate) fn lookup_in(&self, name: &str, s: usize, depth: usize) -> Option<Found> {
        let sc = &self.scopes[s];
        if let Some(d) = sc.type_params.get(name) {
            return Some(Found::Param(*d, s));
        }
        if let Some(&c) = sc.classes.get(name) {
            return Some(Found::Class(c));
        }
        if let Some(&t) = sc.typedefs.get(name) {
            return Some(Found::Typedef(t, s));
        }
        if let ScopeKind::Class(c) = sc.kind {
            // Inherited typedefs, nested classes and parameters (including multi-extends on interface classes).
            if let Some(b) = self.base_of(c, depth + 1) {
                let bs = self.classes[b].scope;
                if bs != s {
                    if let Some(f) = self.lookup_in(name, bs, depth + 1) {
                        return Some(f);
                    }
                }
            }
            for eb in self.extra_bases_of(c, depth + 1) {
                let bs = self.classes[eb].scope;
                if bs != s {
                    if let Some(f) = self.lookup_in(name, bs, depth + 1) {
                        return Some(f);
                    }
                }
            }
        }
        for (pkg, item) in &sc.imports {
            if item.as_deref().is_some_and(|i| i != name) {
                continue;
            }
            if let Some(&p) = self.packages.get(pkg) {
                if p != s {
                    if let Some(f) = self.lookup_pkg_public(p, name, depth + 1) {
                        return Some(f);
                    }
                }
            }
        }
        None
    }

    pub(crate) fn lookup_pkg_public(&self, p: usize, name: &str, depth: usize) -> Option<Found> {
        if depth > 32 {
            return None;
        }
        let ps = &self.scopes[p];
        if let Some(&c) = ps.classes.get(name) {
            return Some(Found::Class(c));
        }
        if let Some(&t) = ps.typedefs.get(name) {
            return Some(Found::Typedef(t, p));
        }
        for (exp_pkg, exp_item) in &ps.exports {
            if exp_item.as_deref().is_some_and(|i| i != name) {
                continue;
            }
            for (imp_pkg, imp_item) in &ps.imports {
                if exp_pkg.as_deref().is_some_and(|ep| ep != imp_pkg) {
                    continue;
                }
                if imp_item.as_deref().is_some_and(|i| i != name) {
                    continue;
                }
                if let Some(&src) = self.packages.get(imp_pkg) {
                    if src != p {
                        if let Some(f) = self.lookup_pkg_public(src, name, depth + 1) {
                            return Some(f);
                        }
                    }
                }
            }
        }
        None
    }

    pub(crate) fn base_of(&self, c: usize, depth: usize) -> Option<usize> {
        self.base_env(c, &Env::default(), depth).map(|(b, _)| b)
    }

    pub(crate) fn extra_bases_of(&self, c: usize, depth: usize) -> Vec<usize> {
        if depth > 32 {
            return Vec::new();
        }
        let parent = self.classes[c].parent;
        self.classes[c]
            .extra_extends
            .iter()
            .filter_map(|&dt| match self.resolve_env(dt, parent, &Env::default(), depth + 1).resolved {
                Resolved::Class(b) if b != c => Some(b),
                _ => None,
            })
            .collect()
    }

    pub(crate) fn resolve_class_ref(&self, dt: NodeRef, c: usize, env: &Env, depth: usize) -> (String, Option<usize>) {
        if depth > 32 {
            return (String::new(), None);
        }
        let parent = self.classes[c].parent;
        let first = self.tokens(dt).first().map(|&t| self.text(dt.tree, t)).unwrap_or("");
        let own = self.classes[c].scope;
        let mut full = (**env).clone();
        for (name, is_type, default) in &self.classes[c].params {
            if *is_type && !full.contains_key(name) {
                if let Some(d) = default {
                    let prev = Rc::new(full.clone());
                    full.insert(name.clone(), Bound { node: *d, scope: parent, env: prev, vals: None });
                }
            }
        }
        let env = &Rc::new(full);
        let info = if let Some(b) = env.get(first) {
            self.resolve_env(b.node, b.scope, &b.env, depth + 1)
        } else if self.scopes[own].type_params.contains_key(first) {
            DeclTypeInfo { resolved: Resolved::Other, shape: TypeShape::Other, args: Env::default() }
        } else {
            self.resolve_env(dt, parent, env, depth + 1)
        };
        match info.resolved {
            Resolved::Class(b) if b != c => (self.classes[b].name.clone(), Some(b)),
            _ => {
                let dt = if self.kind(dt) == TypeExpr { self.child(dt, DataType).unwrap_or(dt) } else { dt };
                let toks: Vec<&str> = self.tokens(dt).iter().map(|&t| self.text(dt.tree, t)).collect();
                let end = toks.iter().position(|t| *t == "#").unwrap_or(toks.len());
                (toks[..end].last().copied().unwrap_or("").to_string(), None)
            }
        }
    }

    /// The base class of `c` specialized with `env`, and the base's own
    /// type arguments.
    pub(crate) fn base_env(&self, c: usize, env: &Env, depth: usize) -> Option<(usize, Env)> {
        if depth > 32 {
            return None;
        }
        if env.is_empty() {
            if let Some(hit) = self.cache.base_cache.borrow().get(&c) {
                return hit.clone();
            }
            let r = self.base_env_uncached(c, env, depth);
            self.cache.base_cache.borrow_mut().insert(c, r.clone());
            return r;
        }
        self.base_env_uncached(c, env, depth)
    }

    pub(crate) fn base_env_uncached(&self, c: usize, env: &Env, depth: usize) -> Option<(usize, Env)> {
        let dt = self.classes[c].extends?;
        let parent = self.classes[c].parent;
        // The class's own type parameters are visible in its extends clause
        // (`extends BASE`); nothing else of its scope is.
        let first = self.tokens(dt).first().map(|&t| self.text(dt.tree, t)).unwrap_or("");
        let own = self.classes[c].scope;
        // The extends clause sees the class's own parameters: bound by
        // `env`, else their defaults.
        let mut full = (**env).clone();
        for (name, is_type, default) in &self.classes[c].params {
            if *is_type && !full.contains_key(name) {
                if let Some(d) = default {
                    // A default sees the parameters before it.
                    let prev = Rc::new(full.clone());
                    full.insert(name.clone(), Bound { node: *d, scope: parent, env: prev, vals: None });
                }
            }
        }
        let env = &Rc::new(full);
        let info = if let Some(b) = env.get(first) {
            self.resolve_env(b.node, b.scope, &b.env, depth + 1)
        } else if self.scopes[own].type_params.contains_key(first) {
            return None;
        } else {
            self.resolve_env(dt, parent, env, depth + 1)
        };
        match info.resolved {
            Resolved::Class(b) if b != c => Some((b, info.args)),
            _ => None,
        }
    }

    /// `c` and its bases, with type arguments followed through.
    pub(crate) fn chain(&self, c: usize) -> Vec<usize> {
        let mut out = vec![c];
        let mut cur = (c, self.rep_env.get(&c).cloned().unwrap_or_default());
        while out.len() <= self.classes.len() {
            let Some(next) = self.base_env(cur.0, &cur.1, 0) else {
                break;
            };
            out.push(next.0);
            cur = next;
        }
        out
    }

    /// [`Self::chain`], remembered per class (bindings are fixed by then).
    pub(crate) fn chain_cached(&self, c: usize) -> Rc<Vec<usize>> {
        if let Some(v) = self.cache.chain_cache.borrow().get(&c) {
            return v.clone();
        }
        let v = Rc::new(self.chain(c));
        self.cache.chain_cache.borrow_mut().insert(c, v.clone());
        v
    }

    /// Methods a class declares by name: whether the first declaration has
    /// `virtual`, and whether any does.
    pub(crate) fn method_decls(&self, c: usize) -> MethodDecls<'t> {
        if let Some(v) = self.cache.decl_cache.borrow().get(&c) {
            return v.clone();
        }
        let mut map: HashMap<&'t str, (bool, bool)> = HashMap::default();
        for m in self.children(self.classes[c].node) {
            if !matches!(self.kind(m), FunctionDecl | TaskDecl | MethodPrototype) {
                continue;
            }
            let Some((n, _)) = self.name_str(m) else {
                continue;
            };
            let v = self.own_tokens(m).contains(&"virtual");
            let e = map.entry(n).or_insert((v, false));
            e.1 |= v;
        }
        let v = Rc::new(map);
        self.cache.decl_cache.borrow_mut().insert(c, v.clone());
        v
    }

    /// A base class or implemented interface class declares (or inherits) a
    /// virtual method of this name.
    pub(crate) fn overrides_virtual(&self, c: usize, name: &str) -> bool {
        // The nearest base that declares the name decides.
        let chain = self.chain_cached(c);
        let mut found_non_virtual = false;
        for (k, &b) in chain.iter().enumerate().skip(1) {
            if let Some(&(first_virtual, _)) = self.method_decls(b).get(name) {
                if first_virtual {
                    return true;
                }
                // Not declared virtual: virtual if an ancestor or interface declares it virtual.
                if chain[k + 1..].iter().any(|&x| self.method_decls(x).get(name).is_some_and(|d| d.1)) {
                    return true;
                }
                found_non_virtual = true;
                break;
            }
        }
        let mut visited = HashSet::default();
        let mut iface_queue: std::collections::VecDeque<usize> = std::collections::VecDeque::new();
        for &anc in chain.iter() {
            for eb in self.extra_bases_of(anc, 0) {
                iface_queue.push_back(eb);
            }
            let parent = self.classes[anc].parent;
            for &imp in &self.classes[anc].implements {
                if let Resolved::Class(ic) = self.resolve_env(imp, parent, &Env::default(), 0).resolved {
                    iface_queue.push_back(ic);
                }
            }
        }
        while let Some(ic) = iface_queue.pop_front() {
            if ic == c || !visited.insert(ic) {
                continue;
            }
            if self.method_decls(ic).contains_key(name) {
                return true;
            }
            if let Some(b) = self.base_of(ic, 0) {
                iface_queue.push_back(b);
            }
            for eb in self.extra_bases_of(ic, 0) {
                iface_queue.push_back(eb);
            }
        }
        let _ = found_non_virtual;
        false
    }

    /// Resolves a type (a DataType, or a name expression standing for a
    /// type) seen from `scope`, with type parameters bound by `env`.
    pub(crate) fn resolve_env(&self, dt: NodeRef, scope: usize, env: &Env, depth: usize) -> DeclTypeInfo {
        let other = DeclTypeInfo { resolved: Resolved::Other, shape: TypeShape::Other, args: Env::default() };
        if depth > 32 {
            return other;
        }
        let dt = if self.kind(dt) == TypeExpr { self.child(dt, DataType).unwrap_or(dt) } else { dt };
        let toks: Vec<&str> = self.tokens(dt).iter().map(|&t| self.text(dt.tree, t)).collect();
        let Some(&first) = toks.first() else {
            return other;
        };
        if first == "virtual" || first == "interface" {
            return DeclTypeInfo { resolved: Resolved::Vif, ..other };
        }
        if matches!(first, "struct" | "union") {
            let packed = toks.get(1).is_some_and(|t| *t == "packed")
                || toks.get(2).is_some_and(|t| *t == "packed")
                || (first == "union" && toks.contains(&"soft"));
            let shape = if packed { TypeShape::Other } else { TypeShape::UnpackedStruct };
            return DeclTypeInfo { shape, ..other };
        }
        if self.trees[dt.tree].tokens[self.tokens(dt)[0] as usize].kind != sv_syntax::TokenKind::Identifier {
            let resolved = match first {
                "string" => Resolved::Str,
                "event" => Resolved::Event,
                "enum" => Resolved::Enum,
                _ => Resolved::Other,
            };
            return DeclTypeInfo { resolved, ..other };
        }
        // `a::b::c`, stopping at `#(` and dimensions.
        let mut path = vec![first];
        let mut i = 1;
        loop {
            // `C#(...)::T`: the arguments do not name anything here.
            let mut j = i;
            if toks.get(j) == Some(&"#") && toks.get(j + 1) == Some(&"(") {
                let mut depth = 0;
                j += 1;
                while j < toks.len() {
                    match toks[j] {
                        "(" => depth += 1,
                        ")" => {
                            depth -= 1;
                            if depth == 0 {
                                j += 1;
                                break;
                            }
                        }
                        _ => {}
                    }
                    j += 1;
                }
            }
            if j + 1 < toks.len() && toks[j] == "::" {
                path.push(toks[j + 1]);
                i = j + 2;
            } else {
                break;
            }
        }
        if path.len() == 1 {
            if let Some(b) = env.get(first) {
                return self.resolve_env(b.node, b.scope, &b.env, depth + 1);
            }
        }
        let (found, found_env) = if path.len() == 1 {
            (self.lookup(path[0], scope, depth + 1), env.clone())
        } else if let Some((f, fe)) = self.lookup_type_with_env(dt, scope, env) {
            (Some(f), fe)
        } else {
            (self.lookup_path(&path, scope, depth + 1), env.clone())
        };
        match found {
            Some(Found::Class(c)) => DeclTypeInfo {
                resolved: Resolved::Class(c),
                shape: TypeShape::Other,
                args: self.bind_args(c, dt, scope, env),
            },
            Some(Found::Typedef(t, s)) => {
                let tenv = if found_env.is_empty() && matches!(self.scopes[s].kind, ScopeKind::Class(_)) {
                    self.scope_env(s, &found_env)
                } else {
                    found_env
                };
                self.resolve_typedef(t, s, &tenv, depth + 1)
            }
            Some(Found::Param(Some(d), s)) => {
                // A type parameter: its default, which is what the
                // definition's own specialization uses.
                // Earlier parameters are visible in a default.
                self.resolve_env(d, s, env, depth + 1)
            }
            None => {
                if matches!(path.as_slice(), ["process", "state"] | ["std", "process", "state"]) {
                    return DeclTypeInfo {
                        resolved: Resolved::Std("process::state"),
                        shape: TypeShape::Other,
                        ..other
                    };
                }
                let name = if path.len() == 2 && path[0] == "std" { path[1] } else { path[0] };
                match (path.len() == 1 || (path.len() == 2 && path[0] == "std"), name) {
                    (true, "process") => DeclTypeInfo { resolved: Resolved::Std("process"), ..other },
                    (true, "semaphore") => DeclTypeInfo { resolved: Resolved::Std("semaphore"), ..other },
                    (true, "mailbox") => DeclTypeInfo { resolved: Resolved::Std("mailbox"), ..other },
                    _ => other,
                }
            }
            _ => other,
        }
    }

    /// The type arguments in `#(...)` after a class name.
    pub(crate) fn bind_args(&self, c: usize, node: NodeRef, scope: usize, env: &Env) -> Env {
        let Some(pl) = self.child(node, ParamList) else {
            return Env::default();
        };
        self.bind_args_from_pl(c, pl, scope, env)
    }

    pub(crate) fn bind_args_from_pl(&self, c: usize, pl: NodeRef, scope: usize, env: &Env) -> Env {
        let Some(al) = self.child(pl, ArgList) else {
            return Env::default();
        };
        let params = &self.classes[c].params;
        let captured_vals = Some(self.eval.inst.borrow().clone());
        let mut map = HashMap::default();
        let mut pos = 0;
        for a in self.children(al) {
            if self.kind(a) != Arg {
                continue;
            }
            let own = self.own_tokens(a);
            let name = if own.first() == Some(&".") {
                own.get(1).map(|s| s.to_string())
            } else {
                pos += 1;
                params.get(pos - 1).map(|p| p.0.clone())
            };
            let Some(name) = name else { continue };
            let Some(value) = self.children(a).into_iter().next() else {
                continue;
            };
            if params.iter().any(|p| p.0 == name) {
                map.insert(name, Bound { node: value, scope, env: env.clone(), vals: captured_vals.clone() });
            }
        }
        Rc::new(map)
    }

    pub(crate) fn lookup_path(&self, path: &[&str], scope: usize, depth: usize) -> Option<Found> {
        // The first segment is a package or a class.
        let mut cur = if let Some(&p) = self.packages.get(path[0]) {
            p
        } else {
            match self.lookup(path[0], scope, depth)? {
                Found::Class(c) => self.classes[c].scope,
                // `typedef C #(T) t;` then `t::x`.
                Found::Typedef(t, s) => match self.resolve_typedef(t, s, &Env::default(), depth + 1).resolved {
                    Resolved::Class(c) => self.classes[c].scope,
                    _ => return None,
                },
                _ => return None,
            }
        };
        for (k, seg) in path[1..].iter().enumerate() {
            let last = k == path.len() - 2;
            let f = self.lookup_in(seg, cur, depth + 1)?;
            if last {
                return Some(f);
            }
            match f {
                Found::Class(c) => cur = self.classes[c].scope,
                _ => return None,
            }
        }
        None
    }

    pub(crate) fn resolve_typedef(&self, td: NodeRef, scope: usize, env: &Env, depth: usize) -> DeclTypeInfo {
        let Some(dt) = self.child(td, DataType) else {
            return DeclTypeInfo { resolved: Resolved::Other, shape: TypeShape::Other, args: Env::default() };
        };
        let mut info = self.resolve_env(dt, scope, env, depth + 1);
        // Unpacked dimensions after the typedef's name.
        if let Some(d) = self.children(td).into_iter().find(|c| self.kind(*c) == Dim) {
            info.shape = self.dim_shape(d, scope, depth);
        }
        info
    }

    /// The array kind of one unpacked dimension.
    pub(crate) fn dim_shape(&self, d: NodeRef, scope: usize, depth: usize) -> TypeShape {
        let toks: Vec<&str> = self.tokens(d).iter().map(|&t| self.text(d.tree, t)).collect();
        let inner = &toks[1..toks.len().saturating_sub(1)];
        match inner {
            [] => TypeShape::DynamicArray,
            ["$", ..] => TypeShape::Queue,
            ["*"] => TypeShape::AssociativeArray,
            [t] if sv_syntax::is_builtin_type(t) => TypeShape::AssociativeArray,
            _ => {
                // `[name]`: a type makes it associative, a value fixed.
                let first = inner[0];
                let is_type = inner.len() == 1
                    && self.tree(d).tokens[self.tokens(d)[1] as usize].kind == sv_syntax::TokenKind::Identifier
                    && matches!(
                        self.lookup(first, scope, depth + 1),
                        Some(Found::Class(_)) | Some(Found::Typedef(..)) | Some(Found::Param(..))
                    );
                if is_type {
                    TypeShape::AssociativeArray
                } else {
                    TypeShape::FixedUnpackedArray
                }
            }
        }
    }
}
