//! Lexical, package, class, and design AST scope collection for [`Builder`].

use sv_syntax::SyntaxKind::*;

use super::{BlockTypedefs, Builder, ClassDef, Member, NodeRef, ScopeKind};
use crate::fx::{FxMap as HashMap, FxSet as HashSet};

impl Builder<'_> {
    pub(crate) fn collect_names(&mut self) {
        for (ti, t) in self.trees.iter().enumerate() {
            for id in t.preorder() {
                let r = NodeRef { tree: ti, node: id };
                let k = t.kind(id);
                if k == InterfaceDecl {
                    if let Some(n) = t.child(id, Name) {
                        if let Some(&tok) = t.token_range(n).last() {
                            self.interfaces.entry(t.tokens[tok as usize].text.to_string()).or_insert(r);
                        }
                    }
                }
                let set = match k {
                    ClassDecl | TypedefDecl | ForwardTypedef | InterfaceDecl | ModuleDecl | ProgramDecl
                    | CovergroupDecl | PackageDecl | NetTypeDecl | CheckerDecl => &mut self.type_names,
                    FunctionDecl | TaskDecl | MethodPrototype | DpiImport => &mut self.sub_names,
                    _ => continue,
                };
                if let Some(n) = t.child(id, Name) {
                    if let Some(&tok) = t.token_range(n).last() {
                        set.insert(t.tokens[tok as usize].text.to_string());
                    }
                }
                let _ = r;
            }
            // `type T` parameters.
            for w in t.tokens.windows(2) {
                if &*w[0].text == "type" && w[1].kind == sv_syntax::TokenKind::Identifier {
                    self.type_names.insert(w[1].text.to_string());
                }
            }
        }
    }

    pub(crate) fn collect(&mut self) {
        for i in 0..self.trees.len() {
            let root = NodeRef { tree: i, node: self.trees[i].root };
            let u = self.unit_for(i);
            self.collect_scope(root, u);
        }
        self.specialized_generics();
        self.representatives();
    }

    pub(crate) fn collect_scope(&mut self, r: NodeRef, scope: usize) {
        for c in self.children(r) {
            match self.kind(c) {
                PackageDecl => {
                    let Some((name, _)) = self.name_of(c) else {
                        continue;
                    };
                    let s = match self.packages.get(&name) {
                        Some(&s) => s,
                        None => {
                            let s = self.new_scope(ScopeKind::Package, &name, Some(self.unit_for(c.tree)));
                            self.packages.insert(name.clone(), s);
                            s
                        }
                    };
                    if !self.package_nodes.iter().any(|&(ps, _)| ps == s) {
                        self.package_nodes.push((s, c));
                    }
                    self.node_scope.insert(c, s);
                    self.collect_scope(c, s);
                }
                ClassDecl => self.collect_class(c, scope),
                ModuleDecl | InterfaceDecl | ProgramDecl | CheckerDecl if self.config.collect_designs => {
                    let Some((name, _)) = self.name_of(c) else {
                        continue;
                    };
                    let s = self.new_scope(ScopeKind::Design, &name, Some(scope));
                    self.node_scope.insert(c, s);
                    if let Some(h) = self.child(c, Header) {
                        // `module m import p::*; #(...)`
                        for i in self.children(h) {
                            if self.kind(i) == ImportDecl {
                                self.collect_import(i, s);
                            }
                        }
                    }
                    if let Some(pl) = self.child(c, Header).and_then(|h| self.child(h, ParamList)) {
                        self.collect_design_params(pl, s);
                    }
                    self.collect_scope(c, s);
                }
                GenerateRegion if self.config.collect_designs => self.collect_scope(c, scope),
                IfGenerate | LoopGenerate | CaseGenerate | GenerateBlock | ElseClause
                    if self.config.collect_designs && self.config.collect_block_consts =>
                {
                    self.collect_block_consts(c, scope)
                }
                TypedefDecl | NetTypeDecl => {
                    if let Some((name, _)) = self.name_of(c) {
                        self.scopes[scope].typedefs.insert(name, c);
                    }
                }
                ImportDecl => self.collect_import(c, scope),
                ExportDecl => self.collect_export(c, scope),
                ParamDecl if self.config.collect_designs && self.own_tokens(c).contains(&"type") => {
                    self.collect_type_params(c, scope)
                }
                ParamDecl => self.collect_consts(c, scope),
                FunctionDecl | TaskDecl => {
                    // `function T C::f(...)`: an out-of-block body.
                    if let Some(n) = self.child(c, Name) {
                        let toks = self.tokens(n);
                        if toks.len() >= 3 {
                            let class = self.text(c.tree, toks[toks.len() - 3]).to_string();
                            let method = self.text(c.tree, toks[toks.len() - 1]).to_string();
                            self.bodies.entry((class, method)).or_insert(c);
                        } else if let Some(&t) = toks.last() {
                            let name = self.text(c.tree, t).to_string();
                            self.scopes[scope].values.entry(name).or_insert(Member::Sub { decl: c });
                        }
                    }
                }
                DpiImport => {
                    if let Some((name, _)) = self.name_of(c) {
                        self.scopes[scope].values.entry(name).or_insert(Member::Sub { decl: c });
                    }
                }
                DataDecl => {
                    for item in self.children(c) {
                        if self.kind(item) == Declarator {
                            if let Some((name, _)) = self.name_of(item) {
                                self.scopes[scope].values.entry(name).or_insert(Member::Var { decl: c, item });
                            }
                        }
                    }
                }
                _ => {}
            }
        }
    }

    /// `#(parameter type T = int, U = bit, int N = 1)` of a design unit.
    pub(crate) fn collect_block_consts(&mut self, r: NodeRef, scope: usize) {
        for c in self.children(r) {
            match self.kind(c) {
                IfGenerate | LoopGenerate | CaseGenerate | GenerateBlock | ElseClause | GenerateRegion => {
                    self.collect_block_consts(c, scope)
                }
                ParamDecl if !self.own_tokens(c).contains(&"type") => {
                    let fresh = self
                        .children(c)
                        .into_iter()
                        .filter(|d| self.kind(*d) == Declarator)
                        .all(|d| self.name_of(d).is_some_and(|n| !self.scopes[scope].consts.contains_key(&n.0)));
                    if fresh {
                        self.collect_consts(c, scope);
                    }
                }
                _ => {}
            }
        }
    }

    pub(crate) fn collect_design_params(&mut self, pl: NodeRef, s: usize) {
        let mut ty = false;
        for p in self.children(pl) {
            if self.kind(p) != ParamDecl {
                continue;
            }
            let own = self.own_tokens(p);
            if own.contains(&"type") {
                ty = true;
            } else if own.iter().any(|t| matches!(*t, "parameter" | "localparam")) || self.child(p, DataType).is_some()
            {
                ty = false;
            }
            if !ty {
                self.collect_consts(p, s);
                continue;
            }
            self.collect_type_params(p, s);
        }
    }

    /// The names of a `type` parameter declaration, with their defaults.
    pub(crate) fn collect_type_params(&mut self, p: NodeRef, s: usize) {
        if let Some(n) = self.child(p, Name) {
            if let Some((name, _)) = self.tokens(n).last().map(|&t| (self.text(n.tree, t).to_string(), t)) {
                let d = self.child(p, DataType);
                self.scopes[s].type_params.insert(name, d);
            }
        }
        for d in self.children(p) {
            if self.kind(d) == Declarator {
                if let Some((name, _)) = self.name_of(d) {
                    let v = self.children(d).into_iter().find(|c| !matches!(self.kind(*c), Name | Dim));
                    self.scopes[s].type_params.insert(name, v);
                }
            }
        }
    }

    /// `localparam int A = 1, B = A + 1;`
    pub(crate) fn collect_consts(&mut self, r: NodeRef, scope: usize) {
        if self.own_tokens(r).contains(&"type") {
            return;
        }
        let dt = self.child(r, DataType);
        for d in self.children(r) {
            if self.kind(d) != Declarator {
                continue;
            }
            if let Some((n, _)) = self.name_of(d) {
                let v = self.children(d).into_iter().find(|c| !matches!(self.kind(*c), Name | Dim));
                self.scopes[scope].consts.entry(n).or_insert((dt, v));
            }
        }
    }

    pub(crate) fn collect_import(&mut self, r: NodeRef, scope: usize) {
        let toks: Vec<&str> = self.tokens(r).iter().map(|&t| self.text(r.tree, t)).collect();
        // import a::*, b::x;
        let mut i = 1;
        while i + 2 < toks.len() {
            if toks[i + 1] == "::" {
                let item = if toks[i + 2] == "*" { None } else { Some(toks[i + 2].to_string()) };
                self.scopes[scope].imports.push((toks[i].to_string(), item));
                i += 3;
            } else {
                i += 1;
            }
            if i < toks.len() && toks[i] == "," {
                i += 1;
            }
        }
    }

    pub(crate) fn collect_export(&mut self, r: NodeRef, scope: usize) {
        let toks: Vec<&str> = self.tokens(r).iter().map(|&t| self.text(r.tree, t)).collect();
        // export *::*, a::*, b::x;
        let mut i = 1;
        while i + 2 < toks.len() {
            if toks[i + 1] == "::" {
                let pkg = if toks[i] == "*" { None } else { Some(toks[i].to_string()) };
                let item = if toks[i + 2] == "*" { None } else { Some(toks[i + 2].to_string()) };
                self.scopes[scope].exports.push((pkg, item));
                i += 3;
            } else {
                i += 1;
            }
            if i < toks.len() && toks[i] == "," {
                i += 1;
            }
        }
    }

    pub(crate) fn collect_class(&mut self, r: NodeRef, parent: usize) {
        let Some((name, _)) = self.name_of(r) else {
            return;
        };
        let idx = self.classes.len();
        let own = self.new_scope(ScopeKind::Class(idx), &name, Some(parent));
        let header = self.child(r, Header);
        let mut generic = false;
        let mut extends = None;
        let mut extra_extends = Vec::new();
        let mut implements = Vec::new();
        let mut params = Vec::new();
        if let Some(h) = header {
            if let Some(pl) = self.child(h, ParamList) {
                generic = true;
                // `type` carries over to the following parameters until a
                // data type or `parameter` says otherwise.
                let mut sticky_type = false;
                for p in self.children(pl) {
                    if self.kind(p) != ParamDecl {
                        continue;
                    }
                    let own_toks = self.own_tokens(p);
                    if own_toks.contains(&"type") {
                        sticky_type = true;
                    } else if own_toks.iter().any(|t| matches!(*t, "parameter" | "localparam"))
                        || self.child(p, DataType).is_some()
                    {
                        sticky_type = false;
                    }
                    let (pname, default) = if let Some(n) = self.child(p, Name) {
                        (self.tokens(n).last().map(|&t| self.text(n.tree, t).to_string()), self.child(p, DataType))
                    } else if let Some(d) = self.child(p, Declarator) {
                        let n = self.name_of(d).map(|(n, _)| n);
                        let v = self.children(d).into_iter().find(|c| !matches!(self.kind(*c), Name | Dim));
                        (n, v)
                    } else {
                        (None, None)
                    };
                    let Some(pname) = pname else { continue };
                    if sticky_type {
                        self.scopes[own].type_params.insert(pname.clone(), default);
                    } else {
                        let dt = self.child(p, DataType);
                        self.scopes[own].consts.insert(pname.clone(), (dt, default));
                    }
                    params.push((pname, sticky_type, default));
                }
            }
            // `implements` lists share the Extends node kind; separate `extends`
            // (including multi-extends for `interface class`) from `implements`.
            for e in self.children(h) {
                if self.kind(e) != Extends {
                    continue;
                }
                match self.own_tokens(e).first().copied() {
                    Some("extends") => {
                        let dts: Vec<NodeRef> =
                            self.children(e).into_iter().filter(|c| self.kind(*c) == DataType).collect();
                        if let Some((&first, rest)) = dts.split_first() {
                            if extends.is_none() {
                                extends = Some(first);
                                extra_extends.extend_from_slice(rest);
                            } else {
                                extra_extends.extend(dts);
                            }
                        }
                    }
                    Some("implements") => {
                        implements.extend(self.children(e).into_iter().filter(|c| self.kind(*c) == DataType));
                    }
                    _ => {}
                }
            }
        }
        let mut members = crate::fx::FxMap::default();
        for m in self.children(r) {
            match self.kind(m) {
                DataDecl => {
                    for item in self.children(m) {
                        if self.kind(item) == Declarator {
                            if let Some((n, _)) = self.name_of(item) {
                                members.entry(n).or_insert(Member::Var { decl: m, item });
                            }
                        }
                    }
                }
                FunctionDecl | TaskDecl | MethodPrototype => {
                    if let Some((n, _)) = self.name_of(m) {
                        members.entry(n).or_insert(Member::Sub { decl: m });
                    }
                }
                // An embedded covergroup is also a property of its type.
                CovergroupDecl => {
                    if let Some((n, _)) = self.name_of(m) {
                        members.entry(n).or_insert(Member::Var { decl: m, item: m });
                    }
                }
                _ => {}
            }
        }
        self.classes.push(ClassDef {
            name: name.clone(),
            node: r,
            parent,
            scope: own,
            generic,
            extends,
            extra_extends,
            implements,
            params,
            members,
        });
        self.scopes[parent].classes.entry(name).or_insert(idx);
        self.node_scope.insert(r, own);
        for c in self.children(r) {
            match self.kind(c) {
                ClassDecl => self.collect_class(c, own),
                TypedefDecl => {
                    if let Some((n, _)) = self.name_of(c) {
                        self.scopes[own].typedefs.insert(n, c);
                    }
                }
                ParamDecl => self.collect_consts(c, own),
                ImportDecl => self.collect_import(c, own),
                _ => {}
            }
        }
    }

    /// Identifiers used outside the name of their own declaration, each
    /// with the parameterized class whose body it is in (if any).
    pub(crate) fn collect_name_uses(
        &self,
        tree: usize,
        generics: &HashSet<&str>,
        uses: &mut HashSet<(String, Option<String>)>,
    ) {
        let t = &self.trees[tree];
        let mut own = HashSet::default();
        // Token ranges of generic class bodies (and their out-of-block
        // methods), innermost last after sorting by start.
        let mut regions: Vec<(u32, u32, String)> = Vec::new();
        for n in t.preorder() {
            let k = t.kind(n);
            match k {
                ClassDecl | ForwardTypedef | EndLabel | FunctionDecl | TaskDecl => {
                    if let Some(name) = t.child(n, Name) {
                        own.extend(t.token_range(name));
                    }
                    if k == EndLabel {
                        own.extend(t.token_range(n));
                    }
                }
                _ => {}
            }
            let owner = match k {
                ClassDecl => t.child(n, Name).and_then(|x| t.token_range(x).last().copied()),
                FunctionDecl | TaskDecl => t.child(n, Name).and_then(|x| {
                    let r = t.token_range(x);
                    (r.len() >= 3).then(|| r[r.len() - 3])
                }),
                _ => None,
            };
            if let Some(o) = owner {
                let name = &*t.tokens[o as usize].text;
                if generics.contains(name) {
                    let r = t.token_range(n);
                    if let (Some(&lo), Some(&hi)) = (r.first(), r.last()) {
                        regions.push((lo, hi, name.to_string()));
                    }
                }
            }
        }
        for (i, tok) in t.tokens.iter().enumerate() {
            let i = i as u32;
            if tok.kind != sv_syntax::TokenKind::Identifier || own.contains(&i) || !generics.contains(&*tok.text) {
                continue;
            }
            // The innermost generic region holding the use.
            let owner = regions
                .iter()
                .filter(|(lo, hi, _)| *lo <= i && i <= *hi)
                .min_by_key(|(lo, hi, _)| hi - lo)
                .map(|(_, _, n)| n.clone());
            uses.insert((tok.text.to_string(), owner));
        }
    }

    /// Parameterized classes something specializes: used from code that is
    /// itself elaborated (anything outside an unspecialized generic class).
    pub(crate) fn specialized_generics(&mut self) {
        let generics: HashSet<&str> = self.classes.iter().filter(|c| c.generic).map(|c| c.name.as_str()).collect();
        let mut uses = HashSet::default();
        for i in 0..self.trees.len() {
            self.collect_name_uses(i, &generics, &mut uses);
        }
        let mut live: crate::fx::FxSet<String> = Default::default();
        loop {
            let before = live.len();
            for (name, owner) in &uses {
                if owner.as_ref().is_none_or(|o| live.contains(o) && o != name) {
                    live.insert(name.clone());
                }
            }
            if live.len() == before {
                break;
            }
        }
        self.used_names = live;
    }

    pub(crate) fn collect_block_typedefs(&mut self) {
        let mut out: BlockTypedefs = HashMap::default();
        for (ti, t) in self.trees.iter().enumerate() {
            let mut stack = vec![t.root];
            while let Some(n) = stack.pop() {
                let in_block = !matches!(t.kind(n), ClassDecl | PackageDecl | ModuleDecl | InterfaceDecl | ProgramDecl)
                    && n != t.root;
                for c in t.children(n) {
                    if in_block && t.kind(c) == TypedefDecl {
                        let (Some(nm), Some((lo, hi)), Some((at, _))) =
                            (t.child(c, Name), t.token_bounds(n), t.token_bounds(c))
                        else {
                            continue;
                        };
                        out.entry(t.bare_text(nm)).or_default().push((ti, lo, hi, at, NodeRef { tree: ti, node: c }));
                    }
                    stack.push(c);
                }
            }
        }
        self.block_typedefs = out;
    }
}
