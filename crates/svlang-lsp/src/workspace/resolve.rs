//! Scope, include-graph, class-inheritance, member, visibility, and chained
//! type resolution over [`Workspace`].

use std::collections::HashSet;
use std::path::Path;

use crate::index::SymKind;

use super::{Sep, SymRef, Workspace};

impl Workspace {
    /// Resolves an `` `include "rel/or/base.svh" `` directive inside `from_f` to an indexed file id.
    pub fn resolve_include_file(&self, from_f: usize, inc: &str) -> Option<usize> {
        let inc_norm = inc.trim().replace('\\', "/");
        if inc_norm.is_empty() {
            return None;
        }
        let from_path = &self.file(from_f).path;
        if let Some(dir) = from_path.parent() {
            let rel = dir.join(&inc_norm);
            if let Some(id) = self.file_id(&rel) {
                return Some(id);
            }
            if let Ok(canon) = rel.canonicalize() {
                if let Some(id) = self.file_id(&canon) {
                    return Some(id);
                }
            }
        }
        for dir in &self.include_dirs {
            let rel = dir.join(&inc_norm);
            if let Some(id) = self.file_id(&rel) {
                return Some(id);
            }
            if let Ok(canon) = rel.canonicalize() {
                if let Some(id) = self.file_id(&canon) {
                    return Some(id);
                }
            }
        }
        let inc_path = Path::new(&inc_norm);
        let base = inc_path.file_name()?.to_str()?;
        let cands = self.by_filename.get(base)?;
        cands
            .iter()
            .copied()
            .filter(|&id| self.files[id].is_some() && self.file(id).path.ends_with(inc_path))
            .min_by_key(|&id| self.proximity(from_f, id))
    }

    /// Files that directly `` `include `` `target_f`: `(includer_file_id, enclosing_scope_sym, line_0based)`.
    pub fn direct_includers(&self, target_f: usize) -> Vec<(usize, Option<u32>, u32)> {
        let mut out = Vec::new();
        for (fi, fx_opt) in self.files.iter().enumerate() {
            let Some(fx) = fx_opt else { continue };
            if fx.includes.is_empty() {
                continue;
            }
            for (enc, inc_str) in &fx.includes {
                if self.resolve_include_file(fi, inc_str) == Some(target_f) {
                    let line = find_include_line(&fx.text, inc_str);
                    out.push((fi, *enc, line));
                }
            }
        }
        out.sort_by_key(|&(fi, _, ln)| (self.proximity(target_f, fi), ln));
        out
    }

    /// Enclosing `package` declarations that transitively `` `include `` `target_f`:
    /// `(pkg_file_id, pkg_sym_idx, include_line_0based_in_pkg_file)`.
    pub fn owning_packages(&self, target_f: usize) -> Vec<(usize, u32, u32)> {
        let mut out = Vec::new();
        let mut seen_files = HashSet::from([target_f]);
        let mut queue = std::collections::VecDeque::from([(target_f, 0usize)]);
        while let Some((cur_f, depth)) = queue.pop_front() {
            if depth > 8 {
                continue;
            }
            for (inc_f, enc, ln) in self.direct_includers(cur_f) {
                if let Some(sym_idx) = enc {
                    if self.file(inc_f).symbols.get(sym_idx as usize).is_some_and(|s| s.kind == SymKind::Package) {
                        let entry = (inc_f, sym_idx, ln);
                        if !out.contains(&entry) {
                            out.push(entry);
                        }
                        continue;
                    }
                }
                if seen_files.insert(inc_f) {
                    queue.push_back((inc_f, depth + 1));
                }
            }
        }
        out.sort_by_key(|&(pf, _, _)| self.proximity(target_f, pf));
        out
    }

    // ---- resolution ----

    pub(crate) fn named(&self, name: &str) -> &[SymRef] {
        self.globals.get(name).map(|v| v.as_slice()).unwrap_or(&[])
    }

    /// Returns the proximity-closest global symbol named `name` relative to `from_f`.
    pub fn best_global_near(&self, from_f: usize, name: &str) -> Option<SymRef> {
        self.named(name).iter().copied().min_by_key(|&r| {
            let s = self.sym(r);
            (
                !s.kind.is_type(),
                s.parent.is_some() && !matches!(self.parent_of(r).map(|p| self.sym(p).kind), Some(SymKind::Package)),
                self.proximity(from_f, r.0),
            )
        })
    }

    pub(super) fn parent_of(&self, r: SymRef) -> Option<SymRef> {
        self.sym(r).parent.map(|p| (r.0, p))
    }

    /// Classes (and other scopes) called `name`; a typedef to one is followed.
    pub fn scopes_named(&self, name: &str, kinds: &[SymKind]) -> Vec<SymRef> {
        let mut out = Vec::new();
        let mut seen = HashSet::new();
        let mut todo = vec![(name.to_string(), 0)];
        while let Some((n, depth)) = todo.pop() {
            if depth > 4 || !seen.insert(n.clone()) {
                continue;
            }
            for &r in self.named(&n) {
                let s = self.sym(r);
                if kinds.contains(&s.kind) {
                    out.push(r);
                } else if s.kind == SymKind::Typedef {
                    if let Some(t) = &s.type_name {
                        todo.push((t.clone(), depth + 1));
                    }
                }
            }
        }
        out
    }

    /// Like `scopes_named`, ranked by path/project proximity to `from_f`.
    pub fn scopes_named_near(&self, from_f: usize, name: &str, kinds: &[SymKind]) -> Vec<SymRef> {
        let mut out = self.scopes_named(name, kinds);
        out.sort_by_key(|&r| self.proximity(from_f, r.0));
        out
    }

    /// Resolves `(scope_prefix, name)` (e.g. `("pkg", "T")` for `pkg::T#(int)`)
    /// to matching scope/type symbols, falling back to `scopes_named_near` when
    /// `scope_prefix` is `None`.
    pub fn resolve_scoped_type(
        &self,
        from_f: usize,
        scope_prefix: Option<&str>,
        name: &str,
        kinds: &[SymKind],
    ) -> Vec<SymRef> {
        let bare = name.split('#').next().unwrap_or(name).trim();
        if let Some(prefix) = scope_prefix.map(str::trim).filter(|p| !p.is_empty()) {
            let mut segs = prefix.split("::").map(str::trim).filter(|s| !s.is_empty());
            if let Some(first) = segs.next() {
                let mut cur_scopes =
                    self.scopes_named_near(from_f, first, &[SymKind::Package, SymKind::Class, SymKind::Interface]);
                for seg in segs {
                    let mut next = Vec::new();
                    for sc in cur_scopes {
                        for m in self.members(sc) {
                            if self.sym(m).name == seg && self.sym(m).kind.is_scope() {
                                next.push(m);
                            }
                        }
                    }
                    cur_scopes = next;
                }
                let mut hits = Vec::new();
                for sc in cur_scopes {
                    for m in self.members(sc) {
                        let ms = self.sym(m);
                        if ms.name == bare {
                            if kinds.contains(&ms.kind) {
                                if !hits.contains(&m) {
                                    hits.push(m);
                                }
                            } else if ms.kind == SymKind::Typedef {
                                if let Some(t) = self.target_of(m) {
                                    if kinds.contains(&self.sym(t).kind) && !hits.contains(&t) {
                                        hits.push(t);
                                    }
                                } else if kinds.contains(&SymKind::Typedef) && !hits.contains(&m) {
                                    hits.push(m);
                                }
                            }
                        }
                    }
                }
                if !hits.is_empty() {
                    hits.sort_by_key(|&r| self.proximity(from_f, r.0));
                    return hits;
                }
            }
        }
        self.scopes_named_near(from_f, bare, kinds)
    }

    /// Direct members of a scope, then `` `include ``d header items (for packages/units)
    /// and inherited base-class members (for classes).
    pub fn members(&self, scope: SymRef) -> Vec<SymRef> {
        let mut out = Vec::new();
        let mut seen = HashSet::new();
        self.members_into(scope, &mut out, &mut seen, 0);
        out
    }

    fn collect_included_top_items(
        &self,
        inc_f: usize,
        out: &mut Vec<SymRef>,
        seen: &mut HashSet<SymRef>,
        depth: usize,
    ) {
        if depth > 24 || !seen.insert((inc_f, u32::MAX)) {
            return;
        }
        let inc_file = self.file(inc_f);
        for (i, s) in inc_file.children(None) {
            if !s.local && s.kind != SymKind::Macro {
                out.push((inc_f, i));
                if s.kind == SymKind::Typedef {
                    out.extend(
                        inc_file
                            .children(Some(i))
                            .filter(|(_, e)| e.kind == SymKind::EnumMember)
                            .map(|(j, _)| (inc_f, j)),
                    );
                }
            }
        }
        let nested: Vec<String> =
            inc_file.includes.iter().filter(|(enc, _)| enc.is_none()).map(|(_, p)| p.clone()).collect();
        for sub_inc in nested {
            if let Some(sub_f) = self.resolve_include_file(inc_f, &sub_inc) {
                self.collect_included_top_items(sub_f, out, seen, depth + 1);
            }
        }
    }

    fn members_into(&self, scope: SymRef, out: &mut Vec<SymRef>, seen: &mut HashSet<SymRef>, depth: usize) {
        if depth > 24 || !seen.insert(scope) {
            return;
        }
        let file = self.file(scope.0);
        for (i, s) in file.children(Some(scope.1)) {
            if !s.local {
                out.push((scope.0, i));
                // Enum values are visible in the scope holding the typedef.
                if s.kind == SymKind::Typedef {
                    out.extend(
                        file.children(Some(i))
                            .filter(|(_, e)| e.kind == SymKind::EnumMember)
                            .map(|(j, _)| (scope.0, j)),
                    );
                }
            }
        }
        let scoped_includes: Vec<String> =
            file.includes.iter().filter(|(enc, _)| *enc == Some(scope.1)).map(|(_, p)| p.clone()).collect();
        for inc in scoped_includes {
            if let Some(inc_f) = self.resolve_include_file(scope.0, &inc) {
                self.collect_included_top_items(inc_f, out, seen, depth + 1);
            }
        }
        let s = self.sym(scope);
        if s.kind == SymKind::Clocking {
            if let Some(p) = self.parent_of(scope) {
                self.members_into(p, out, seen, depth + 1);
            }
        }
        if s.kind == SymKind::Class {
            if let Some(mut base) = s.type_name.clone() {
                let mut base_scope = s.type_scope.clone();
                if let Some((_, param_sym)) = self
                    .file(scope.0)
                    .children(Some(scope.1))
                    .find(|(_, ps)| ps.kind == SymKind::Parameter && ps.name == base)
                {
                    if let Some(def_ty) = &param_sym.type_name {
                        base = def_ty.clone();
                        base_scope = param_sym.type_scope.clone();
                    }
                }
                for b in self
                    .resolve_scoped_type(scope.0, base_scope.as_deref(), &base, &[SymKind::Class])
                    .into_iter()
                    .take(1)
                {
                    self.members_into(b, out, seen, depth + 1);
                }
            }
            if s.is_interface_class {
                for eb in &s.extra_bases {
                    let no_p = eb.split('#').next().unwrap_or(eb).trim();
                    let (sc, nm) = match no_p.rsplit_once("::") {
                        Some((a, b)) => (Some(a.trim()), b.trim()),
                        None => (None, no_p),
                    };
                    for b in self.resolve_scoped_type(scope.0, sc, nm, &[SymKind::Class]).into_iter().take(1) {
                        self.members_into(b, out, seen, depth + 1);
                    }
                }
            }
        }
    }

    fn push_scoped_imports(
        &self,
        scope: SymRef,
        out: &mut Vec<SymRef>,
        seen_scopes: &mut HashSet<SymRef>,
        depth: usize,
    ) {
        if depth > 16 || !seen_scopes.insert(scope) {
            return;
        }
        let file = self.file(scope.0);
        for (enc, pkg, item) in &file.scoped_imports {
            if *enc != Some(scope.1) {
                continue;
            }
            for p in self.scopes_named_near(scope.0, pkg, &[SymKind::Package]).into_iter().take(1) {
                for m in self.members(p) {
                    if item.as_deref().is_none_or(|i| self.sym(m).name == i) {
                        out.push(m);
                    }
                }
            }
        }
        let s = self.sym(scope);
        if s.kind == SymKind::Class {
            if let Some(base) = &s.type_name {
                for b in self
                    .resolve_scoped_type(scope.0, s.type_scope.as_deref(), base, &[SymKind::Class])
                    .into_iter()
                    .take(1)
                {
                    self.push_scoped_imports(b, out, seen_scopes, depth + 1);
                }
            }
        }
    }

    /// Out-of-block bodies `function T C::name` for a class member.
    pub fn bodies_of(&self, class: &str, name: &str) -> Vec<SymRef> {
        self.named(name).iter().copied().filter(|&r| self.sym(r).scope_class.as_deref() == Some(class)).collect()
    }

    /// Out-of-block bodies ranked by proximity to `from_f`.
    pub fn bodies_of_near(&self, from_f: usize, class: &str, name: &str) -> Vec<SymRef> {
        let mut v = self.bodies_of(class, name);
        v.sort_by_key(|&r| self.proximity(from_f, r.0));
        v
    }

    /// The class a method body belongs to: its parent, or `C` of `C::f`.
    pub(super) fn class_of_method(&self, m: SymRef) -> Option<SymRef> {
        let s = self.sym(m);
        if let Some(c) = &s.scope_class {
            return self.scopes_named_near(m.0, c, &[SymKind::Class]).first().copied();
        }
        let p = self.parent_of(m)?;
        (self.sym(p).kind == SymKind::Class).then_some(p)
    }

    /// The scopes around `offset`, innermost first, with the class of an
    /// out-of-block method put after the method.
    pub fn scope_chain(&self, f: usize, offset: u32) -> Vec<SymRef> {
        let file = self.file(f);
        let mut out = Vec::new();
        for i in file.enclosing(offset).into_iter().rev() {
            let r = (f, i);
            out.push(r);
            if self.sym(r).scope_class.is_some() {
                if let Some(c) = self.class_of_method(r) {
                    out.push(c);
                }
            }
        }
        out
    }

    /// Returns the innermost enclosing `class` declaration containing `offset` in `f`.
    pub fn enclosing_class(&self, f: usize, offset: u32) -> Option<SymRef> {
        self.scope_chain(f, offset).into_iter().find(|&r| self.sym(r).kind == SymKind::Class)
    }

    /// Everything visible by plain name at `offset`, innermost first
    /// (locals, the scope's members with inherited ones, file level,
    /// imported packages). Names repeat when shadowed.
    pub fn visible(&self, f: usize, offset: u32) -> Vec<SymRef> {
        let mut out = Vec::new();
        let mut seen_imp_scopes = HashSet::new();
        let file = self.file(f);
        for scope in self.scope_chain(f, offset) {
            if scope.0 == f
                && matches!(
                    self.sym(scope).kind,
                    SymKind::Function | SymKind::Task | SymKind::Covergroup | SymKind::Clocking
                )
            {
                // Ports and locals declared before the cursor.
                for (i, s) in file.children(Some(scope.1)) {
                    if s.start <= offset || s.kind == SymKind::Port {
                        out.push((f, i));
                    }
                }
            } else {
                out.extend(self.members(scope));
                self.push_scoped_imports(scope, &mut out, &mut seen_imp_scopes, 0);
            }
        }
        for (i, s) in file.children(None) {
            out.push((f, i));
            if s.kind == SymKind::Typedef {
                out.extend(file.children(Some(i)).map(|(j, _)| (f, j)));
            }
        }
        for pkg in &file.imports {
            for p in self.scopes_named_near(f, pkg, &[SymKind::Package]).into_iter().take(1) {
                out.extend(self.members(p));
            }
        }
        // Included headers (e.g. `axi_driver.svh` inside `package axi_pkg`) inherit their owning
        // package's sibling declarations and `import`ed packages automatically.
        if file.children(None).all(|(_, s)| s.kind != SymKind::Package) {
            for (pf, psym, _) in self.owning_packages(f).into_iter().take(1) {
                out.extend(self.members((pf, psym)));
                self.push_scoped_imports((pf, psym), &mut out, &mut seen_imp_scopes, 0);
                for pkg in &self.file(pf).imports {
                    for p in self.scopes_named_near(pf, pkg, &[SymKind::Package]).into_iter().take(1) {
                        out.extend(self.members(p));
                    }
                }
            }
        }
        out
    }

    /// The scope a symbol's value or type leads to (for `x.` / `X::`).
    pub fn target_of(&self, r: SymRef) -> Option<SymRef> {
        let s = self.sym(r);
        match s.kind {
            SymKind::Class
            | SymKind::Package
            | SymKind::Module
            | SymKind::Interface
            | SymKind::Program
            | SymKind::Checker
            | SymKind::Clocking => Some(r),
            SymKind::Modport => self.parent_of(r),
            SymKind::Typedef => {
                if let Some(t) = s.type_name.as_ref() {
                    if let Some(hit) = self
                        .resolve_scoped_type(
                            r.0,
                            s.type_scope.as_deref(),
                            t,
                            &[SymKind::Class, SymKind::Module, SymKind::Interface, SymKind::Program, SymKind::Checker],
                        )
                        .into_iter()
                        .next()
                    {
                        return Some(hit);
                    }
                }
                self.scopes_named_near(r.0, &s.name, &[SymKind::Class]).first().copied()
            }
            SymKind::Variable | SymKind::Port | SymKind::Parameter | SymKind::Instance | SymKind::Function => {
                let t = s.type_name.as_ref()?;
                let kinds = [SymKind::Class, SymKind::Module, SymKind::Interface, SymKind::Program, SymKind::Checker];
                if let Some(hit) = self.resolve_scoped_type(r.0, s.type_scope.as_deref(), t, &kinds).into_iter().next()
                {
                    return Some(hit);
                }
                if let Some(p) = self.parent_of(r).filter(|&p| self.sym(p).kind == SymKind::Class) {
                    if let Some((_, ps)) = self
                        .file(p.0)
                        .children(Some(p.1))
                        .find(|(_, ps)| ps.kind == SymKind::Parameter && ps.name == *t)
                    {
                        if let Some(def_ty) = &ps.type_name {
                            return self
                                .resolve_scoped_type(p.0, ps.type_scope.as_deref(), def_ty, &kinds)
                                .into_iter()
                                .next();
                        }
                    }
                }
                None
            }
            _ => None,
        }
    }

    /// Resolves a chain of names (`a`, `.b`, `::c`) to the scope its last
    /// part leads to (including `$root.tb_top.u_dut...` and RTL `generate` block scopes).
    pub fn resolve_chain(&self, f: usize, offset: u32, chain: &[(Sep, String)], trailing: Sep) -> Option<SymRef> {
        let mut cur: Option<SymRef> = None;
        for (k, (sep, name)) in chain.iter().enumerate() {
            if k == 0 && name == "$root" {
                continue;
            }
            let next_sep = chain.get(k + 1).map(|c| c.0).or(Some(trailing));
            cur = match cur {
                None => match name.as_str() {
                    "this" => self.enclosing_class(f, offset),
                    "super" => {
                        let c = self.enclosing_class(f, offset)?;
                        let cs = self.sym(c);
                        let base = cs.type_name.clone()?;
                        self.resolve_scoped_type(f, cs.type_scope.as_deref(), &base, &[SymKind::Class]).first().copied()
                    }
                    _ if next_sep == Some(Sep::Scope) && *sep == Sep::None => {
                        let mut s = self.scopes_named_near(f, name, &[SymKind::Package, SymKind::Class]);
                        if s.is_empty() {
                            s = self
                                .visible(f, offset)
                                .into_iter()
                                .filter(|&r| self.sym(r).name == *name)
                                .filter_map(|r| self.target_of(r))
                                .collect();
                        }
                        s.first().copied()
                    }
                    _ => {
                        let r =
                            self.visible(f, offset).into_iter().find(|&r| self.sym(r).name == *name).or_else(|| {
                                let mut cands: Vec<SymRef> =
                                    self.named(name).iter().copied().filter(|&r| self.target_of(r).is_some()).collect();
                                cands.sort_by_key(|&r| self.proximity(f, r.0));
                                cands.into_iter().next()
                            })?;
                        self.target_of(r)
                    }
                },
                Some(scope) => {
                    if name == "type_id" {
                        self.members(scope)
                            .into_iter()
                            .find(|&r| self.sym(r).name == "type_id")
                            .and_then(|m| self.target_of(m))
                            .or(Some(scope))
                    } else if name == "super" {
                        Some(scope)
                    } else if let Some(m) = self.members(scope).into_iter().find(|&r| self.sym(r).name == *name) {
                        self.target_of(m)
                    } else if matches!(self.sym(scope).kind, SymKind::Module | SymKind::Interface)
                        && self.file(scope.0).idents.contains_key(name)
                    {
                        // Named `generate` block label (`u_dut.gen_lanes[0].u_lane`): instances inside
                        // `gen_lanes` are indexed under `scope`, so pass through cleanly.
                        Some(scope)
                    } else {
                        None
                    }
                }
            };
            cur?;
        }
        cur
    }

    pub(super) fn valid_type_clause_target(&self, r: SymRef, self_cls: Option<SymRef>) -> bool {
        if Some(r) == self_cls {
            return false;
        }
        let s = self.sym(r);
        s.kind.is_type()
            || (s.kind == SymKind::Parameter
                && (s.type_name.is_some() || s.detail.split_whitespace().any(|w| w == "type")))
    }
}

pub(super) fn find_include_line(text: &str, inc_target: &str) -> u32 {
    for (idx, line) in text.lines().enumerate() {
        let t = line.trim_start();
        if t.starts_with("`include") && t.contains(inc_target) {
            return idx as u32;
        }
    }
    0
}
