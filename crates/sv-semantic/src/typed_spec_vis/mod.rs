//! Parameterized class specialization visibility checks (IEEE 1800-2023 §8.18, §8.25).
//!
//! Different specializations of a parameterized class (e.g. `Box#(1)` vs `Box#(2)`) are
//! distinct classes: a `local` member of `Box#(2)` is not accessible from `Box#(1)`, and a
//! `protected` member of `Box#(2)` is not accessible from a subclass of `Box#(1)`.

mod canon;

pub(super) use canon::split_class_spec;

use crate::fx::{FxMap as HashMap, FxSet as HashSet};

use sv_syntax::{NodeId, SyntaxKind, Tree};
use SyntaxKind::*;

use super::{up, Ctx};
use crate::scopes::{Scopes, SymKind};
use canon::{
    args_provably_distinct, builtin_value_param_type, default_tuple, is_same_as_formals, mentions_any_formal,
    normalize_spec_args, split_top_level_commas, substitute_idents, FormalParam,
};

/// Precomputed parameterized-class metadata for specialization-aware visibility checks.
pub(super) struct SpecVisIndex {
    /// Formal parameters for each parameterized class scope.
    params: HashMap<usize, Vec<FormalParam>>,
    /// Observed concrete specialization arg tuples per parameterized class.
    spec_uses: HashMap<usize, HashSet<String>>,
    /// Direct base class `(base_scope, optional_extends_spec_args)` per class scope.
    base_specs: HashMap<usize, (usize, Option<String>)>,
}

impl SpecVisIndex {
    pub(super) fn build(
        trees: &[Tree],
        scopes: &Scopes,
        opener: &HashMap<(usize, NodeId), usize>,
        parents: &[&[u32]],
        any_class: &HashMap<String, Option<usize>>,
    ) -> Self {
        let mut params: HashMap<usize, Vec<FormalParam>> = HashMap::default();
        let mut spec_uses: HashMap<usize, HashSet<String>> = HashMap::default();
        let mut base_specs: HashMap<usize, (usize, Option<String>)> = HashMap::default();

        for (sc_idx, sc) in scopes.scopes.iter().enumerate() {
            let Some(y_idx) = sc.symbol else { continue };
            let y = &scopes.symbols[y_idx];
            if y.kind != SymKind::Class {
                continue;
            }
            let t = &trees[y.tree];
            let Some(hdr) = t.child(y.node, Header) else { continue };
            if let Some(pl) = t.child(hdr, ParamList) {
                let formals = extract_class_formals(t, pl);
                if !formals.is_empty() {
                    params.insert(sc_idx, formals);
                }
            }
            if let Some(ext) = t.child(hdr, Extends) {
                if let Some(dt) = t.child(ext, DataType) {
                    let raw = compact_tokens(t, dt);
                    if let Some((bname, bargs)) = split_class_spec(&raw) {
                        if let Some(Some(bcs)) = any_class.get(bname) {
                            base_specs.insert(sc_idx, (*bcs, bargs.map(str::to_string)));
                        }
                    }
                }
            }
        }

        // Collect all concrete `C#(...)` specializations (and external bare `C` default-spec uses).
        for (ix, t) in trees.iter().enumerate() {
            let parent = parents[ix];
            for n in t.preorder() {
                if !matches!(t.kind(n), DataType | NameExpr) {
                    continue;
                }
                let raw = compact_tokens(t, n);
                let Some((cname, opt_args)) = split_class_spec(&raw) else { continue };
                let Some(&Some(cs)) = any_class.get(cname) else { continue };
                let Some(formals) = params.get(&cs) else { continue };
                let enc_scopes = enclosing_class_scopes(ix, t, n, parent, opener, any_class);
                match opt_args {
                    Some(arg_str) => {
                        if let Some(norm) = normalize_spec_args(arg_str, formals) {
                            // Filter against ENCLOSING classes' formals (not `cs`'s formals when outside `cs`)
                            // so `module m; Box#(T, 2) b;` is recorded while `Wrapper#(type A)`'s `Box#(A)` is skipped.
                            let mentions_enc_formal = enc_scopes
                                .iter()
                                .any(|ec| params.get(ec).is_some_and(|ef| mentions_any_formal(&norm, ef)));
                            if !mentions_enc_formal {
                                spec_uses.entry(cs).or_default().insert(norm);
                            }
                        }
                    }
                    None => {
                        // Outside `cs` itself (and outside its out-of-block methods), bare `C` as a
                        // type or `C::member` scope references the default specialization (§8.25.1).
                        let is_type_or_scope = t.kind(n) == DataType
                            || up(parent, n)
                                .is_some_and(|p| t.kind(p) == ScopedExpr && t.children(p).next() == Some(n));
                        if is_type_or_scope && !enc_scopes.contains(&cs) {
                            if let Some(def_tuple) = default_tuple(formals) {
                                spec_uses.entry(cs).or_default().insert(def_tuple);
                            }
                        }
                    }
                }
            }
        }

        // Fallback: if a parameterized class has defaults and no observed external uses anywhere,
        // seed its default tuple so standalone generic-class self-checks still validate against it.
        for (&cs, formals) in &params {
            if !spec_uses.contains_key(&cs) {
                if let Some(def_tuple) = default_tuple(formals) {
                    spec_uses.entry(cs).or_default().insert(def_tuple);
                }
            }
        }

        Self { params, spec_uses, base_specs }
    }
}

fn enclosing_class_scopes(
    ix: usize,
    t: &Tree,
    at: NodeId,
    parent: &[u32],
    opener: &HashMap<(usize, NodeId), usize>,
    any_class: &HashMap<String, Option<usize>>,
) -> Vec<usize> {
    let mut out = Vec::new();
    let mut cur = up(parent, at);
    while let Some(a) = cur {
        if t.kind(a) == ClassDecl {
            if let Some(&cs) = opener.get(&(ix, a)) {
                out.push(cs);
            }
        } else if matches!(t.kind(a), FunctionDecl | TaskDecl | ConstraintDecl) {
            if let Some(nm) = t.child(a, Name).map(|nm| t.bare_text(nm)) {
                if let Some((c_raw, _)) = nm.split_once("::") {
                    let cname = c_raw.split('#').next().unwrap_or(c_raw).trim();
                    if let Some(&Some(cs)) = any_class.get(cname) {
                        out.push(cs);
                    }
                }
            }
        }
        cur = up(parent, a);
    }
    out
}

fn join_compact_tokens<'a>(toks: impl IntoIterator<Item = &'a str>) -> String {
    let mut out = String::new();
    let mut prev_word = false;
    for tok in toks {
        let cur_word = tok.chars().next().is_some_and(|c| c.is_ascii_alphanumeric() || c == '_' || c == '$');
        if prev_word && cur_word {
            out.push(' ');
        }
        out.push_str(tok);
        prev_word = cur_word;
    }
    out
}

/// Joins tokens of `n` inserting a single space only between adjacent word-like tokens so
/// multi-word types such as `int unsigned` stay distinct from concatenated identifiers.
pub(super) fn compact_tokens(t: &Tree, n: NodeId) -> String {
    join_compact_tokens(t.token_range(n).into_iter().map(|i| &*t.tokens[i as usize].text))
}

fn extract_class_formals(t: &Tree, pl: NodeId) -> Vec<FormalParam> {
    let mut out = Vec::new();
    for pd in t.children(pl).filter(|&c| t.kind(c) == ParamDecl) {
        let own: Vec<&str> = t.own_token_texts(pd).collect();
        if own.first() == Some(&"localparam") {
            continue;
        }
        let is_type = own.contains(&"type");
        let decls: Vec<NodeId> = t.children(pd).filter(|&c| t.kind(c) == Declarator).collect();
        if !decls.is_empty() && !is_type {
            let dtype_kind = t.child(pd, DataType).and_then(|dt| builtin_value_param_type(&compact_tokens(t, dt)));
            for d in decls {
                let Some(name) = t.decl_name(d) else { continue };
                let has_unpacked_dim = t.children(d).any(|c| t.kind(c) == Dim);
                out.push(FormalParam {
                    name,
                    default: extract_after_eq(t, d),
                    is_type: false,
                    value_type: if has_unpacked_dim { None } else { dtype_kind },
                });
            }
        } else if is_type {
            if let Some(nm) = t.child(pd, Name) {
                out.push(FormalParam {
                    name: t.bare_text(nm).trim().to_string(),
                    default: extract_after_eq(t, pd),
                    is_type: true,
                    value_type: None,
                });
            } else {
                for d in decls {
                    let Some(name) = t.decl_name(d) else { continue };
                    out.push(FormalParam { name, default: extract_after_eq(t, d), is_type: true, value_type: None });
                }
            }
        }
    }
    out
}

fn extract_after_eq(t: &Tree, n: NodeId) -> Option<String> {
    let toks: Vec<&str> = t.token_range(n).into_iter().map(|i| &*t.tokens[i as usize].text).collect();
    let eq = toks.iter().position(|&x| x == "=")?;
    let out = join_compact_tokens(toks[eq + 1..].iter().copied());
    (!out.is_empty()).then_some(out)
}

impl<'a> Ctx<'a> {
    /// Looks up `member` in `cls` or any of its base classes (including parameterized bases).
    pub(super) fn class_member_any(&self, mut s: usize, name: &str) -> Option<usize> {
        for _ in 0..64 {
            if let Some(ids) = self.by_name.get(&(s, name)) {
                return (ids.len() == 1).then(|| ids[0]);
            }
            let base = self.bases.get(&s)?.as_ref()?;
            s = (*self.any_class.get(base.as_str())?)?;
        }
        None
    }

    /// Fallback handle type string from a symbol's CST `DataType` when `symbol_info` returns `None`
    /// inside a parameterized class body (resolving unqualified local/class typedefs while respecting
    /// lexical shadowing by inner type parameters or declarations).
    /// Skips declarations with unpacked array/queue/associative dimensions (`Dim`).
    pub(super) fn raw_handle_type(&self, sym: usize) -> Option<String> {
        let mut cur_sym = sym;
        for _ in 0..8 {
            let sy = &self.scopes.symbols[cur_sym];
            let t = &self.trees[sy.tree];
            if t.children(sy.node).any(|c| t.kind(c) == Dim)
                || sy.item.is_some_and(|it| t.children(it).any(|c| t.kind(c) == Dim))
            {
                return None;
            }
            let dt = sy.dtype?;
            let raw = compact_tokens(t, dt);
            if raw.contains("#(") {
                return Some(raw);
            }
            if !raw.contains([' ', '(', '[', '{', '$', ':', '.']) {
                let mut sc = Some(sy.scope);
                let mut next_td = None;
                while let Some(s) = sc {
                    if let Some(ids) = self.by_name.get(&(s, raw.as_str())) {
                        if ids.len() == 1 && self.scopes.symbols[ids[0]].kind == SymKind::Typedef {
                            next_td = Some(ids[0]);
                        }
                        break;
                    }
                    sc = self.scopes.scopes[s].parent;
                }
                if let Some(td_sym) = next_td {
                    cur_sym = td_sym;
                    continue;
                }
            }
            return Some(raw);
        }
        None
    }

    /// Specialization-aware visibility check (IEEE 1800-2023 §8.18, §8.25).
    #[allow(clippy::too_many_arguments)]
    pub(super) fn can_access_spec(
        &self,
        ix: usize,
        t: &Tree,
        at: NodeId,
        parent: &[u32],
        receiver_cls: usize,
        decl_cls: usize,
        v: crate::Visibility,
        target_spec_args: Option<&str>,
    ) -> bool {
        if v == crate::Visibility::Public {
            return true;
        }
        let mut enc_classes = Vec::new();
        let mut cur = up(parent, at);
        while let Some(a) = cur {
            if t.kind(a) == ClassDecl {
                if let Some(&cs) = self.opener.get(&(ix, a)) {
                    enc_classes.push(cs);
                }
            } else if matches!(t.kind(a), FunctionDecl | TaskDecl | ConstraintDecl) {
                if let Some(nm) = t.child(a, Name).map(|nm| t.bare_text(nm)) {
                    if let Some((c_raw, _)) = nm.split_once("::") {
                        let cname = c_raw.split('#').next().unwrap_or(c_raw).trim();
                        if let Some(Some(cs)) = self.any_class.get(cname) {
                            let mut sc_opt = Some(*cs);
                            while let Some(sc) = sc_opt {
                                if self.scopes.scopes[sc]
                                    .symbol
                                    .is_some_and(|y| self.scopes.symbols[y].kind == SymKind::Class)
                                {
                                    enc_classes.push(sc);
                                }
                                sc_opt = self.scopes.scopes[sc].parent;
                            }
                        }
                    }
                }
            }
            cur = up(parent, a);
        }

        let Some(formals) = self.spec_vis.params.get(&decl_cls) else {
            return match v {
                crate::Visibility::Public => true,
                crate::Visibility::Local => enc_classes.contains(&decl_cls),
                crate::Visibility::Protected => enc_classes.iter().any(|&ec| self.is_subclass_of(ec, decl_cls)),
            };
        };

        if enc_classes.contains(&decl_cls) {
            if receiver_cls == decl_cls {
                let Some(raw) = target_spec_args else {
                    // Bare `Box` inside `class Box #(int N)` refers to the current specialization (§8.25.1).
                    return true;
                };
                let Some(nt) = normalize_spec_args(raw, formals) else { return true };
                if is_same_as_formals(&nt, formals) {
                    return true;
                }
                if let Some(uses) = self.spec_vis.spec_uses.get(&decl_cls) {
                    let has_formal = mentions_any_formal(&nt, formals);
                    for u in uses {
                        let target_for_u = if has_formal {
                            let u_parts = split_top_level_commas(u);
                            if u_parts.len() != formals.len() {
                                continue;
                            }
                            let u_env: Vec<(String, String)> = formals
                                .iter()
                                .map(|fp| fp.name.clone())
                                .zip(u_parts.into_iter().map(str::to_string))
                                .collect();
                            substitute_idents(&nt, &u_env)
                        } else {
                            nt.clone()
                        };
                        if args_provably_distinct(u, &target_for_u, formals, &self.any_class, &self.spec_vis.params) {
                            return false;
                        }
                    }
                }
                return true;
            }
            // Accessing `decl_cls`'s member via a derived receiver inside `decl_cls`.
            return true;
        }

        if v == crate::Visibility::Local {
            return false;
        }

        // `protected` access from outside `decl_cls`: compute the receiver's specialization of `decl_cls`.
        let eff_target = if receiver_cls == decl_cls {
            match target_spec_args {
                Some(raw) => normalize_spec_args(raw, formals),
                // Outside `decl_cls`, bare `Box` refers to the default specialization (§8.25.1).
                None => default_tuple(formals),
            }
        } else {
            self.extends_spec_for(receiver_cls, target_spec_args, decl_cls, formals)
        };

        for &ec in &enc_classes {
            if !self.is_subclass_of(ec, decl_cls) {
                continue;
            }
            let Some(ref nt) = eff_target else { return true };
            if let Some(ext_norm) = self.extends_spec_for(ec, None, decl_cls, formals) {
                let ec_formals = self.spec_vis.params.get(&ec).map(Vec::as_slice).unwrap_or(&[]);
                if !mentions_any_formal(&ext_norm, ec_formals) && !mentions_any_formal(nt, ec_formals) {
                    if args_provably_distinct(&ext_norm, nt, formals, &self.any_class, &self.spec_vis.params) {
                        continue;
                    }
                    return true;
                }
            }
            return true;
        }
        false
    }

    /// Resolves the specialization argument tuple of ancestor `anc` inherited by `sub`, substituting
    /// intermediate class formal parameter bindings along multi-level parameterized inheritance chains.
    fn extends_spec_for(
        &self,
        mut cur: usize,
        initial_args: Option<&str>,
        anc: usize,
        anc_formals: &[FormalParam],
    ) -> Option<String> {
        let mut cur_env: Vec<(String, String)> = if let Some(cur_formals) = self.spec_vis.params.get(&cur) {
            if let Some(raw) = initial_args {
                let norm = normalize_spec_args(raw, cur_formals)?;
                cur_formals
                    .iter()
                    .map(|fp| fp.name.clone())
                    .zip(split_top_level_commas(&norm).into_iter().map(str::to_string))
                    .collect()
            } else {
                cur_formals.iter().map(|fp| (fp.name.clone(), fp.name.clone())).collect()
            }
        } else {
            Vec::new()
        };

        for _ in 0..64 {
            let (bcs, bargs) = self.spec_vis.base_specs.get(&cur)?;
            if *bcs == anc {
                let resolved = match bargs {
                    Some(raw) => normalize_spec_args(&substitute_idents(raw, &cur_env), anc_formals)?,
                    None => default_tuple(anc_formals)?,
                };
                return Some(resolved);
            }
            if let Some(b_formals) = self.spec_vis.params.get(bcs) {
                let b_norm = match bargs {
                    Some(raw) => normalize_spec_args(&substitute_idents(raw, &cur_env), b_formals)?,
                    None => default_tuple(b_formals)?,
                };
                cur_env = b_formals
                    .iter()
                    .map(|fp| fp.name.clone())
                    .zip(split_top_level_commas(&b_norm).into_iter().map(str::to_string))
                    .collect();
            } else {
                cur_env.clear();
            }
            cur = *bcs;
        }
        None
    }

    /// Checks `local`/`protected` visibility on a parameterized-class handle member access `b.member`.
    pub(super) fn check_param_member_vis(
        &self,
        ix: usize,
        n: NodeId,
        ty: &str,
        member: &str,
        err: &mut impl FnMut(NodeId, String),
    ) {
        let Some((cname, spec_args)) = split_class_spec(ty) else { return };
        if matches!(cname, "semaphore" | "mailbox" | "process" | "weak_reference") {
            return;
        }
        let Some(&Some(cs)) = self.any_class.get(cname) else { return };
        let Some(msym) = self.class_member_any(cs, member) else { return };
        let Some(&v) = self.vis.get(&msym) else { return };
        let decl_cls = self.scopes.symbols[msym].scope;
        if !self.can_access_spec(ix, &self.trees[ix], n, self.parents[ix], cs, decl_cls, v, spec_args) {
            err(n, format!("cannot access non-public member '{member}' of class '{cname}'"));
        }
    }
}
