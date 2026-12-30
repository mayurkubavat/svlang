//! Parameterized class specialization fixpoint and scope-region mapping for [`Builder`].

use std::rc::Rc;

use sv_syntax::SyntaxKind::*;

use super::{Bound, Builder, Env, Found, NodeRef, Resolved, ScopeKind, ScopeMap, SpecSets, SpecUse};
use crate::fx::FxMap as HashMap;

/// Maximum fixpoint rounds for parameterized class specialization discovery.
pub(crate) const MAX_SPEC_ROUNDS: usize = 32;

/// Maximum distinct specializations retained per parameterized class.
pub(crate) const MAX_SPECS_PER_CLASS: usize = 256;

impl Builder<'_> {
    /// Innermost scope around each token range: classes, packages and the
    /// out-of-block bodies of class methods.
    pub(crate) fn regions(&self, tree: usize) -> Vec<(u32, u32, usize)> {
        let t = &self.trees[tree];
        let mut out = Vec::new();
        let mut stack = vec![(t.root, self.unit_for(tree))];
        while let Some((n, scope)) = stack.pop() {
            let r = NodeRef { tree, node: n };
            let mut inner = scope;
            if let Some(&s) = self.node_scope.get(&r) {
                inner = s;
            } else if matches!(t.kind(n), FunctionDecl | TaskDecl) {
                // `function T C::f` belongs to class C.
                if let Some(name) = t.child(n, Name) {
                    let toks = t.token_range(name);
                    if toks.len() >= 3 {
                        let class = &*t.tokens[toks[toks.len() - 3] as usize].text;
                        if let Some(Found::Class(c)) = self.lookup(class, scope, 0) {
                            inner = self.classes[c].scope;
                        }
                    }
                }
            }
            if inner != scope {
                let r = t.token_range(n);
                if let (Some(&lo), Some(&hi)) = (r.first(), r.last()) {
                    out.push((lo, hi, inner));
                }
            }
            if matches!(t.kind(n), ClassDecl | PackageDecl | SourceFile | FunctionDecl | TaskDecl) || inner != scope {
                for c in t.children(n) {
                    stack.push((c, inner));
                }
            }
        }
        out
    }

    pub(crate) fn scope_at(regions: &ScopeMap, tok: u32, unit: usize) -> usize {
        match regions.by_tok.get(tok as usize) {
            Some(&s) if s != u32::MAX => s as usize,
            _ => unit,
        }
    }

    /// [`Self::regions`] indexed by token.
    pub(crate) fn scope_map(&self, tree: usize) -> ScopeMap {
        ScopeMap::new(&self.regions(tree), self.trees[tree].tokens.len())
    }

    /// The generic class whose (unspecialized) body holds `scope`, if any.
    pub(crate) fn generic_owner(&self, scope: usize) -> Option<usize> {
        let mut cur = Some(scope);
        while let Some(s) = cur {
            if let ScopeKind::Class(c) = self.scopes[s].kind {
                if self.classes[c].generic {
                    return Some(c);
                }
            }
            cur = self.scopes[s].parent;
        }
        None
    }

    /// For each specialized generic class, the specialization that prints
    /// first (slang reads the definition's members from that one).
    pub(crate) fn representatives(&mut self) {
        self.collect_block_typedefs();
        // Every specialization by its printed form. Uses inside a generic
        // class that depend on its parameters specialize once per
        // specialization of that class, so this runs to a fixpoint.
        // Keyed by the canonical form (bindings resolved through typedefs
        // and parameters), holding the printed form and the bindings.
        let mut uses = Vec::new();
        let generic: crate::fx::FxSet<&str> =
            self.classes.iter().filter(|c| c.generic).map(|c| c.name.as_str()).collect();
        for tree in 0..self.trees.len() {
            let regions = self.scope_map(tree);
            let t = &self.trees[tree];
            for n in t.preorder() {
                if !matches!(t.kind(n), DataType | NameExpr | ScopedExpr) {
                    continue;
                }
                if t.kind(n) == ScopedExpr && t.child(n, ParamList).is_none() {
                    continue;
                }
                let r = NodeRef { tree, node: n };
                let Some((first, _)) = t.token_bounds(n) else { continue };
                if t.tokens[first as usize].kind != sv_syntax::TokenKind::Identifier {
                    continue;
                }
                let toks = t.token_range(n);
                // Only a class named right here specializes it (not one a
                // typedef or parameter stands for).
                let head = toks.iter().take_while(|&&k| &*t.tokens[k as usize].text != "#").last().unwrap_or(&first);
                let head = &*t.tokens[*head as usize].text;
                if !generic.contains(head) {
                    continue;
                }
                let scope = Self::scope_at(&regions, first, self.unit_for(tree));
                let owner = self.generic_owner(scope);
                // The enclosing generic class (innermost first) whose
                // parameters the use depends on.
                let mut dependent = None;
                let mut cur = owner;
                while let Some(g) = cur {
                    if self.uses_type_param(r, g) {
                        dependent = Some(g);
                        break;
                    }
                    cur = self.scopes[self.classes[g].parent]
                        .parent
                        .and_then(|_| self.generic_owner(self.classes[g].parent));
                }
                uses.push(SpecUse { r, scope, head: head.to_string(), owner, dependent });
            }
        }
        // Representatives come from the named specializations only.
        let (specs, trunc_named) = self.spec_fixpoint(&uses, false);
        // The engine also elaborates each definition's default
        // specialization, and the uses inside it, so counts run the
        // fixpoint again seeded with the defaults.
        let (full, trunc_full) = self.spec_fixpoint(&uses, true);
        self.spec_truncated = trunc_named || trunc_full;
        if let Ok(only) = std::env::var("SV_SPECS_LIST") {
            for (c, m) in &full {
                if self.classes[*c].name == only {
                    for (k, (shown, _)) in m {
                        eprintln!("{k}  =>  {shown}");
                    }
                }
            }
        }
        for c in 0..self.classes.len() {
            if self.classes[c].generic {
                self.spec_counts.insert(c, full.get(&c).map_or(0, |m| m.len()));
            }
        }
        self.spec_sets = full;
        self.named_sets = specs.clone();
        self.rep_env = specs
            .into_iter()
            .filter_map(|(c, m)| m.into_values().min_by(|a, b| a.0.cmp(&b.0)).map(|(_, env)| (c, env)))
            .collect();
        self.cache.chain_cache.borrow_mut().clear();
    }

    /// A typedef declared earlier in a block around `at`, innermost first.
    pub(crate) fn block_typedef(&self, name: &str, at: NodeRef) -> Option<NodeRef> {
        let first = self.trees[at.tree].token_bounds(at.node)?.0;
        self.block_typedefs
            .get(name)?
            .iter()
            .filter(|(t, lo, hi, decl, _)| *t == at.tree && *lo <= first && first <= *hi && *decl < first)
            .min_by_key(|(_, lo, hi, _, _)| hi - lo)
            .map(|x| x.4)
    }

    /// `env` with every unbound parameter of `c` bound to its default; a
    /// default sees the parameters before it (`type RSP = REQ`).
    pub(crate) fn complete_env(&self, c: usize, env: &Env) -> Env {
        let mut full: HashMap<String, Bound> = (**env).clone();
        for (name, _, d) in &self.classes[c].params {
            if full.contains_key(name) {
                continue;
            }
            if let Some(d) = d {
                let prev = Rc::new(full.clone());
                full.insert(name.clone(), Bound { node: *d, scope: self.classes[c].scope, env: prev, vals: None });
            }
        }
        Rc::new(full)
    }

    /// Specializations reachable from the uses, to a fixpoint, keyed by
    /// the canonical form and holding the printed form and bindings. With
    /// `defaults`, every generic's default specialization is a seed and
    /// code in any generic with one is elaborated.
    ///
    /// Returns `(specs, truncated)` where `truncated` is `true` if either
    /// [`MAX_SPEC_ROUNDS`] or [`MAX_SPECS_PER_CLASS`] was reached before convergence.
    pub(crate) fn spec_fixpoint(&self, uses: &[SpecUse], defaults: bool) -> (SpecSets, bool) {
        self.spec_fixpoint_with_limits(uses, defaults, MAX_SPEC_ROUNDS, MAX_SPECS_PER_CLASS)
    }

    pub(crate) fn spec_fixpoint_with_limits(
        &self,
        uses: &[SpecUse],
        defaults: bool,
        max_rounds: usize,
        max_specs: usize,
    ) -> (SpecSets, bool) {
        let mut specs: SpecSets = HashMap::default();
        let mut truncated = false;
        // Each class's specialization keys in the order they were added
        // (entries are only ever added).
        let mut order: crate::fx::FxMap<usize, Vec<String>> = Default::default();
        if defaults {
            for c in 0..self.classes.len() {
                if self.classes[c].generic && self.classes[c].params.iter().all(|p| p.2.is_some()) {
                    let env = self.complete_env(c, &Env::default());
                    let key = self.class_key(c, &env);
                    let shown = self.print_class(c, &env, 0);
                    let m = specs.entry(c).or_default();
                    if !m.contains_key(&key) {
                        order.entry(c).or_default().push(key.clone());
                    }
                    m.insert(key, (shown, env));
                }
            }
        }
        // Whether each class's name is used (code inside an unspecialized
        // generic is never elaborated).
        let used: Vec<bool> = self.classes.iter().map(|k| self.used_names.contains(&k.name)).collect();
        // The (use, specialization) pairs already resolved: resolving one
        // again gives the same key, so only new specializations are visited:
        // a use has seen the first `seen[ui]` keys of its class's `order`
        // (and its one environment when it depends on none).
        let mut seen: Vec<usize> = vec![0; uses.len()];
        let mut converged = false;
        for _round in 0..max_rounds {
            let mut changed = false;
            for (ui, u) in uses.iter().enumerate() {
                if let Some(g) = u.owner {
                    let live = used[g] || (defaults && specs.contains_key(&g));
                    if !live {
                        continue;
                    }
                }
                let envs: Vec<(String, Env)> = match u.dependent {
                    None if seen[ui] == 0 => {
                        seen[ui] = 1;
                        vec![(String::new(), Env::default())]
                    }
                    None => Vec::new(),
                    Some(g) => match (specs.get(&g), order.get(&g)) {
                        (Some(m), Some(o)) if o.len() > seen[ui] => {
                            // In key order, as the map lists them.
                            let mut new: Vec<(String, Env)> =
                                o[seen[ui]..].iter().map(|k| (k.clone(), m[k].1.clone())).collect();
                            new.sort_by(|a, b| a.0.cmp(&b.0));
                            seen[ui] = o.len();
                            new
                        }
                        _ => Vec::new(),
                    },
                };
                for (_ek, env) in envs {
                    let mut info = self.resolve_env(u.r, u.scope, &env, 0);
                    // `C #(..)::member` specializes C.
                    let named = matches!(info.resolved, Resolved::Class(c) if self.classes[c].name == u.head);
                    if defaults && !named && self.child(u.r, ParamList).is_some() {
                        let toks = self.own_tokens(u.r);
                        let at = toks.iter().position(|t| *t == u.head.as_str());
                        let path: Vec<&str> =
                            toks[..at.map_or(0, |a| a + 1)].iter().copied().filter(|t| *t != "::").collect();
                        let found = match path.len() {
                            0 => None,
                            1 => self.lookup(path[0], u.scope, 0),
                            _ => self.lookup_path(&path, u.scope, 0),
                        };
                        if let Some(Found::Class(c)) = found {
                            info.args = self.bind_args(c, u.r, u.scope, &env);
                            info.resolved = Resolved::Class(c);
                        }
                    }
                    let Resolved::Class(c) = info.resolved else {
                        continue;
                    };
                    if self.classes[c].name != u.head || !self.classes[c].generic {
                        continue;
                    }
                    let key = self.class_key(c, &info.args);
                    let m = specs.entry(c).or_default();
                    if !m.contains_key(&key) {
                        if m.len() >= max_specs {
                            truncated = true;
                        } else {
                            order.entry(c).or_default().push(key.clone());
                            let shown = self.print_class(c, &info.args, 0);
                            let env = if defaults { self.complete_env(c, &info.args) } else { info.args };
                            m.insert(key, (shown, env));
                            changed = true;
                        }
                    }
                }
            }
            if !changed {
                converged = true;
                break;
            }
        }
        if !converged {
            truncated = true;
        }
        (specs, truncated)
    }

    /// Whether a type use depends on a parameter of generic class `g`,
    /// directly or through typedefs and type arguments.
    pub(crate) fn uses_type_param(&self, r: NodeRef, g: usize) -> bool {
        // Resolve from inside g, where its parameters are visible.
        let scope = self.classes[g].scope;
        self.depends(r, scope, g, 0)
    }

    pub(crate) fn depends(&self, r: NodeRef, scope: usize, g: usize, depth: usize) -> bool {
        if depth > 16 {
            return false;
        }
        let gscope = self.classes[g].scope;
        let toks: Vec<&str> = self.tokens(r).iter().map(|&t| self.text(r.tree, t)).collect();
        // Every identifier in the use (names, arguments, dimensions).
        for (k, name) in toks.iter().enumerate() {
            if k > 0 && toks[k - 1] == "::" {
                continue;
            }
            if self.classes[g].params.iter().any(|p| p.0 == *name) {
                return true;
            }
            match self.lookup(name, scope, depth + 1) {
                Some(Found::Param(_, s)) if s == gscope => return true,
                Some(Found::Typedef(t, s)) if self.is_within(s, gscope) => {
                    if let Some(dt) = self.child(t, DataType) {
                        if self.depends(dt, s, g, depth + 1) {
                            return true;
                        }
                    }
                }
                _ => {}
            }
        }
        false
    }

    /// `s` is `outer` or nested in it.
    pub(crate) fn is_within(&self, s: usize, outer: usize) -> bool {
        let mut cur = Some(s);
        while let Some(x) = cur {
            if x == outer {
                return true;
            }
            cur = self.scopes[x].parent;
        }
        false
    }

    /// A specialization as slang prints it: `name#(arg,...)`.
    pub(crate) fn print_class(&self, c: usize, env: &Env, depth: usize) -> String {
        self.class_string(c, env, depth)
    }
}
