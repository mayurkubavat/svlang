//! Semantic [`Design`] model emission (`finish`, `make_class`, `method`, etc.) for [`Builder`].

use sv_syntax::SyntaxKind::*;

use super::{Builder, Env, NodeRef, Resolved, ScopeKind};
use crate::{
    Argument, Class, ClassId, Constraint, Design, Direction, Loc, Local, MacroUse, Method, Package, Property,
    SourceSpan, Timings, TypeShape, Typedef, Visibility,
};

impl Builder<'_> {
    pub(crate) fn finish(mut self) -> Design {
        // Ids: plain classes first, then parameterized definitions, as in
        // slang's model.
        let mut order: Vec<usize> = (0..self.classes.len()).filter(|&c| !self.classes[c].generic).collect();
        order.extend((0..self.classes.len()).filter(|&c| self.classes[c].generic));
        let mut ids = vec![0 as ClassId; self.classes.len()];
        for (id, &c) in order.iter().enumerate() {
            ids[c] = id as ClassId;
        }
        let mut out = Vec::with_capacity(order.len());
        for (id, &c) in order.iter().enumerate() {
            out.push(self.make_class(c, id as ClassId, &ids));
        }
        // A definition nothing specialized takes its base, extra bases, and implements by name.
        for i in 0..out.len() {
            if out[i].base.is_none() && !out[i].base_name.is_empty() {
                let name = out[i].base_name.clone();
                if let Some(b) = out.iter().position(|c| c.name == name) {
                    if b != i {
                        out[i].base = Some(b as ClassId);
                    }
                }
            }
            if out[i].extra_bases.len() < out[i].extra_base_names.len() {
                let names = out[i].extra_base_names.clone();
                let mut resolved = out[i].extra_bases.clone();
                for name in names {
                    if let Some(b) = out.iter().position(|c| c.name == name) {
                        if b != i && !resolved.contains(&(b as ClassId)) {
                            resolved.push(b as ClassId);
                        }
                    }
                }
                out[i].extra_bases = resolved;
            }
            if out[i].implements.len() < out[i].implements_names.len() {
                let names = out[i].implements_names.clone();
                let mut resolved = out[i].implements.clone();
                for name in names {
                    if let Some(b) = out.iter().position(|c| c.name == name) {
                        if b != i && !resolved.contains(&(b as ClassId)) {
                            resolved.push(b as ClassId);
                        }
                    }
                }
                out[i].implements = resolved;
            }
        }
        // Specialized classes record their resolved inheritance lineage
        // (including type-parameterized bases); unspecialized generic classes
        // leave `lineage` empty.
        for (id, &c) in order.iter().enumerate() {
            if !self.classes[c].generic || self.used_names.contains(&self.classes[c].name) {
                out[id].lineage = self.chain(c).into_iter().map(|x| ids[x]).collect();
            }
        }
        let pkg_nodes = std::mem::take(&mut self.package_nodes);
        let mut packages = Vec::with_capacity(pkg_nodes.len());
        for (ps, pn) in pkg_nodes {
            let name = self.scopes[ps].name.clone();
            let (_, tok) = self.name_of(pn).unwrap_or_default();
            let loc = self.loc(pn.tree, tok);
            let span = self.node_span(pn);
            let imports = self.scopes[ps]
                .imports
                .iter()
                .map(|(pkg, item)| format!("{pkg}::{}", item.as_deref().unwrap_or("*")))
                .collect();
            let mut typedefs = Vec::new();
            for ch in self.children(pn) {
                if self.kind(ch) == TypedefDecl {
                    if let Some((tname, ttok)) = self.name_of(ch) {
                        typedefs.push(Typedef { name: tname, loc: self.loc(ch.tree, ttok) });
                    }
                }
            }
            packages.push(Package { name, loc, span, imports, typedefs });
        }
        let files = std::mem::take(&mut self.locator).into_files();
        let counts = order.iter().map(|c| self.spec_counts.get(c).map_or(1, |&n| n as u32)).collect();
        let mut d = Design::from_parts(files, out, 0, Timings::default());
        d.set_specializations(counts);
        d.set_packages(packages);
        d
    }

    pub(crate) fn make_class(&mut self, c: usize, id: ClassId, ids: &[ClassId]) -> Class {
        let (r, generic, scope_idx, parent) =
            (self.classes[c].node, self.classes[c].generic, self.classes[c].scope, self.classes[c].parent);
        let name = self.classes[c].name.clone();
        let (_, name_tok) = self.name_of(r).unwrap_or_default();
        let loc = self.loc(r.tree, name_tok);
        let span = self.node_span(r);
        let scope = match self.scopes[parent].kind {
            ScopeKind::Package | ScopeKind::Class(_) | ScopeKind::Design => self.scopes[parent].name.clone(),
            ScopeKind::Unit => String::new(),
        };
        let own = self.own_tokens(r);
        let is_interface = own.contains(&"interface");
        let is_virtual = own.contains(&"virtual");
        let specialized = !generic || self.used_names.contains(&name);
        let imports: Vec<String> = self.scopes[scope_idx]
            .imports
            .iter()
            .map(|(pkg, item)| format!("{pkg}::{}", item.as_deref().unwrap_or("*")))
            .collect();
        let mut class = Class {
            id,
            name,
            scope,
            base_name: String::new(),
            base: None,
            extra_base_names: Vec::new(),
            extra_bases: Vec::new(),
            implements_names: Vec::new(),
            implements: Vec::new(),
            imports,
            lineage: Vec::new(),
            is_virtual,
            is_parameterized: generic,
            is_library: false,
            is_interface,
            loc,
            span,
            properties: Vec::new(),
            methods: Vec::new(),
            constraints: Vec::new(),
            macros: self.macros_in(r),
            typedefs: Vec::new(),
        };
        if !specialized {
            // No specialization to read members from: the base as written
            // and the macros used, nothing else.
            class.is_virtual = false;
            class.is_interface = false;
            if let Some(dt) = self.classes[c].extends {
                let toks: Vec<&str> = self.tokens(dt).iter().map(|&t| self.text(dt.tree, t)).collect();
                let end = toks.iter().position(|t| *t == "#").unwrap_or(toks.len());
                class.base_name = toks[..end].last().copied().unwrap_or("").to_string();
            }
            for &dt in &self.classes[c].extra_extends {
                let toks: Vec<&str> = self.tokens(dt).iter().map(|&t| self.text(dt.tree, t)).collect();
                let end = toks.iter().position(|t| *t == "#").unwrap_or(toks.len());
                let n = toks[..end].last().copied().unwrap_or("").to_string();
                if !n.is_empty() {
                    class.extra_base_names.push(n);
                }
            }
            for &dt in &self.classes[c].implements {
                let toks: Vec<&str> = self.tokens(dt).iter().map(|&t| self.text(dt.tree, t)).collect();
                let end = toks.iter().position(|t| *t == "#").unwrap_or(toks.len());
                let n = toks[..end].last().copied().unwrap_or("").to_string();
                if !n.is_empty() {
                    class.implements_names.push(n);
                }
            }
            return class;
        }
        let env = self.rep_env.get(&c).cloned().unwrap_or_default();
        if let Some((b, _)) = self.base_env(c, &env, 0) {
            class.base_name = self.classes[b].name.clone();
            class.base = Some(ids[b]);
        }
        let extra_dts = self.classes[c].extra_extends.clone();
        for dt in extra_dts {
            let (bname, bid) = self.resolve_class_ref(dt, c, &env, 0);
            if !bname.is_empty() {
                class.extra_base_names.push(bname);
            }
            if let Some(b) = bid {
                let mapped = ids[b];
                if !class.extra_bases.contains(&mapped) {
                    class.extra_bases.push(mapped);
                }
            }
        }
        let impl_dts = self.classes[c].implements.clone();
        for dt in impl_dts {
            let (iname, iid) = self.resolve_class_ref(dt, c, &env, 0);
            if !iname.is_empty() {
                class.implements_names.push(iname);
            }
            if let Some(i) = iid {
                let mapped = ids[i];
                if !class.implements.contains(&mapped) {
                    class.implements.push(mapped);
                }
            }
        }
        for m in self.children(r) {
            match self.kind(m) {
                DataDecl => self.properties(m, scope_idx, &env, ids, &mut class.properties),
                CovergroupDecl => {
                    // An embedded covergroup is also a property of its type.
                    if let Some((n, t)) = self.name_of(m) {
                        let loc = self.loc(m.tree, t);
                        class.properties.push(Property {
                            name: n,
                            ty: "<unnamed covergroup>".into(),
                            type_class: None,
                            visibility: Visibility::Public,
                            is_static: false,
                            // The covergroup handle cannot be reassigned.
                            is_const: true,
                            is_rand: false,
                            is_virtual_interface: false,
                            loc,
                        });
                    }
                }
                FunctionDecl | TaskDecl => {
                    if let Some(method) = self.method(m, m, false, c, &env, ids) {
                        class.methods.push(method);
                    }
                }
                MethodPrototype => {
                    let own = self.own_tokens(m);
                    let pure = own.contains(&"pure");
                    let body =
                        self.name_of(m).and_then(|(n, _)| self.bodies.get(&(self.classes[c].name.clone(), n)).copied());
                    let body = if pure { Some(m) } else { body };
                    if let Some(b) = body {
                        if let Some(method) = self.method(m, b, true, c, &env, ids) {
                            class.methods.push(method);
                        }
                    }
                }
                ConstraintDecl | ConstraintPrototype => {
                    if let Some((n, t)) = self.name_of(m) {
                        let loc = self.loc(m.tree, t);
                        class.constraints.push(Constraint { name: n, loc });
                    }
                }
                TypedefDecl => {
                    if let Some((n, t)) = self.name_of(m) {
                        let loc = self.loc(m.tree, t);
                        class.typedefs.push(Typedef { name: n, loc });
                    }
                }
                _ => {}
            }
        }
        add_builtins(&mut class.methods, is_interface);
        class
    }

    /// Top-level macro uses that start inside the class's text (same file).
    pub(crate) fn macros_in(&mut self, r: NodeRef) -> Vec<MacroUse> {
        let t = self.tree(r);
        let Some((first, last)) = t.token_bounds(r.node) else {
            return Vec::new();
        };
        let (a, b) = (&t.tokens[first as usize], &t.tokens[last as usize]);
        // A class written by a macro has no text of its own to search.
        if a.from_macro || b.from_macro || a.origin.file != b.origin.file {
            return Vec::new();
        }
        let (file, start, end) = (a.origin.file, a.origin.offset, b.origin.offset + b.text.len() as u32);
        let uses: Vec<_> = t
            .macro_uses
            .iter()
            .filter(|u| u.origin.file == file && u.origin.offset >= start && u.origin.offset < end)
            .cloned()
            .collect();
        uses.into_iter()
            .map(|u| {
                let (f, line, column) = self.position(r.tree, u.origin);
                MacroUse { name: u.name.to_string(), loc: Loc { file: f, line, column, expansion: None } }
            })
            .collect()
    }

    pub(crate) fn class_id(&self, r: Resolved, ids: &[ClassId]) -> Option<ClassId> {
        match r {
            Resolved::Class(c) => Some(ids[c]),
            _ => None,
        }
    }

    pub(crate) fn properties(&mut self, d: NodeRef, scope: usize, env: &Env, ids: &[ClassId], out: &mut Vec<Property>) {
        let own = self.own_tokens(d);
        let visibility = visibility(&own);
        let (is_static, is_const) = (own.contains(&"static"), own.contains(&"const"));
        let is_rand = own.contains(&"rand") || own.contains(&"randc");
        let info = self.child(d, DataType).map(|dt| self.resolve_env(dt, scope, env, 0));
        let resolved = info.as_ref().map_or(Resolved::Other, |i| i.resolved);
        let array_type = info.as_ref().is_some_and(|i| i.shape != TypeShape::Other);
        for decl in self.children(d) {
            if self.kind(decl) != Declarator {
                continue;
            }
            let Some((name, t)) = self.name_of(decl) else {
                continue;
            };
            let loc = self.loc(decl.tree, t);
            // An array of class handles is not a class.
            let array = array_type || self.child(decl, Dim).is_some();
            let ty = self.type_string(self.child(d, DataType), Some(decl), scope, env, false);
            out.push(Property {
                name,
                ty,
                type_class: if array { None } else { self.class_id(resolved, ids) },
                visibility,
                is_static,
                is_const,
                is_rand,
                is_virtual_interface: resolved == Resolved::Vif,
                loc,
            });
        }
    }

    /// A method from its declaration `decl` (qualifiers) and `body`
    /// (name, ports, locals); the same node unless the body is out of block.
    pub(crate) fn method(
        &mut self,
        decl: NodeRef,
        body: NodeRef,
        is_extern: bool,
        c: usize,
        env: &Env,
        ids: &[ClassId],
    ) -> Option<Method> {
        let own = self.own_tokens(decl);
        let kw = own.iter().position(|t| *t == "function" || *t == "task")?;
        let is_task = own[kw] == "task";
        let (name, t) = self.name_of(body)?;
        let loc = self.loc(body.tree, t);
        let span = self.node_span(body);
        let declared_virtual = own.contains(&"virtual");
        let is_pure = own.contains(&"pure");
        let is_static = own[..kw].contains(&"static");
        let scope = self.classes[c].scope;
        let returns_void = is_task
            || self
                .child(body, ReturnType)
                .is_some_and(|r| self.tokens(r).iter().map(|&t| self.text(r.tree, t)).collect::<Vec<_>>() == ["void"])
            || name == "new";
        let overrides = name != "new" && self.overrides_virtual(c, &name);
        let is_virtual = name != "new" && (declared_virtual || overrides);
        // An out-of-block body that overrides a virtual method is marked
        // virtual like its base (slang sets the flag when it joins them).
        let declared_virtual = declared_virtual || (is_extern && !is_pure && overrides);
        let return_type = if is_task || name == "new" {
            "void".to_string()
        } else {
            let dt = self.child(body, ReturnType).and_then(|r| self.child(r, DataType));
            self.type_string(dt, None, scope, env, false)
        };
        let arguments = self.arguments(body, scope, env, ids);
        let locals = self.locals(body, scope, env);
        let facts = self.body_facts(decl, body, c, env, &name);
        Some(Method {
            name,
            visibility: visibility(&own),
            is_task,
            is_virtual,
            is_pure,
            is_static,
            declared_virtual,
            is_builtin: false,
            is_extern,
            return_type,
            returns_void,
            loc,
            span,
            arguments,
            locals,
            calls: facts.calls,
            assignments: facts.assignments,
            timing_controls: facts.timing,
            calls_super_new: facts.calls_super_new || facts.super_new.is_some(),
            super_new: facts.super_new,
        })
    }

    pub(crate) fn arguments(&mut self, body: NodeRef, scope: usize, env: &Env, ids: &[ClassId]) -> Vec<Argument> {
        let mut out = Vec::new();
        let Some(pl) = self.child(body, PortList) else {
            return out;
        };
        let mut dir = Direction::In;
        let mut ty: Option<NodeRef> = None;
        for p in self.children(pl) {
            if self.kind(p) != Port {
                continue;
            }
            let own = self.own_tokens(p);
            let explicit_dir = own.iter().find_map(|t| match *t {
                "input" => Some(Direction::In),
                "output" => Some(Direction::Out),
                "inout" => Some(Direction::InOut),
                "ref" => Some(Direction::Ref),
                _ => None,
            });
            let dt = self.child(p, DataType);
            match (explicit_dir, dt) {
                (_, Some(d)) => ty = Some(d),
                // A direction without a type means logic.
                (Some(_), None) => ty = None,
                // Neither: both carry over from the previous port.
                (None, None) => {}
            }
            if let Some(d) = explicit_dir {
                dir = d;
            }
            let Some(decl) = self.child(p, Declarator) else {
                continue;
            };
            let Some((name, t)) = self.name_of(decl) else {
                continue;
            };
            let loc = self.loc(decl.tree, t);
            let info = ty.map(|d| self.resolve_env(d, scope, env, 0));
            let mut shape = info.as_ref().map_or(TypeShape::Other, |i| i.shape);
            if let Some(d) = self.children(decl).into_iter().find(|c| self.kind(*c) == Dim) {
                shape = self.dim_shape(d, scope, 0);
            }
            let type_class =
                if shape == TypeShape::Other { info.and_then(|i| self.class_id(i.resolved, ids)) } else { None };
            out.push(Argument {
                name,
                ty: self.type_string(ty, Some(decl), scope, env, false),
                canonical_type: self.type_string(ty, Some(decl), scope, env, true),
                type_class,
                direction: dir,
                shape,
                loc,
            });
        }
        out
    }

    pub(crate) fn locals(&mut self, body: NodeRef, scope: usize, env: &Env) -> Vec<Local> {
        let mut out = Vec::new();
        let Some(b) = self.child(body, Body) else {
            return out;
        };
        for d in self.children(b) {
            if self.kind(d) != DataDecl {
                continue;
            }
            let vif =
                self.child(d, DataType).is_some_and(|dt| self.resolve_env(dt, scope, env, 0).resolved == Resolved::Vif);
            for decl in self.children(d) {
                if self.kind(decl) != Declarator {
                    continue;
                }
                if let Some((name, t)) = self.name_of(decl) {
                    let loc = self.loc(decl.tree, t);
                    let ty = self.type_string(self.child(d, DataType), Some(decl), scope, env, false);
                    out.push(Local { name, ty, is_virtual_interface: vif, loc });
                }
            }
        }
        out
    }
}

pub(crate) fn visibility(own: &[&str]) -> Visibility {
    if own.contains(&"local") {
        Visibility::Local
    } else if own.contains(&"protected") {
        Visibility::Protected
    } else {
        Visibility::Public
    }
}

/// The methods every class has (randomize and friends), after its own
/// members, unless the class declares one itself.
/// Built-in class methods (IEEE 1800 18.5-18.13). Interface classes get
/// all but rand_mode and constraint_mode, as in Slang.
pub(crate) fn add_builtins(methods: &mut Vec<Method>, is_interface: bool) {
    let arg_ty = |a: &str| match a {
        "seed" => "int",
        "state" => "string",
        _ => "bit",
    };
    let builtin = |name: &str, virt: bool, void: bool, arg: Option<&str>| Method {
        name: name.to_string(),
        visibility: Visibility::Public,
        is_task: false,
        is_virtual: virt,
        is_pure: false,
        is_static: false,
        declared_virtual: virt,
        is_builtin: true,
        is_extern: false,
        return_type: match name {
            "randomize" => "int",
            "get_randstate" => "string",
            _ => "void",
        }
        .to_string(),
        returns_void: void,
        loc: Loc::default(),
        span: SourceSpan::default(),
        arguments: arg
            .map(|a| Argument {
                name: a.to_string(),
                ty: arg_ty(a).to_string(),
                canonical_type: arg_ty(a).to_string(),
                type_class: None,
                direction: Direction::In,
                shape: TypeShape::Other,
                loc: Loc::default(),
            })
            .into_iter()
            .collect(),
        locals: Vec::new(),
        calls: Vec::new(),
        assignments: Vec::new(),
        timing_controls: Vec::new(),
        calls_super_new: false,
        super_new: None,
    };
    for (name, virt, void, arg) in [
        ("randomize", true, false, None),
        ("pre_randomize", false, true, None),
        ("post_randomize", false, true, None),
        ("get_randstate", false, false, None),
        ("set_randstate", false, true, Some("state")),
        ("srandom", false, true, Some("seed")),
        ("rand_mode", false, true, Some("on_ff")),
        ("constraint_mode", false, true, Some("on_ff")),
    ] {
        if is_interface && name.ends_with("_mode") {
            continue;
        }
        if !methods.iter().any(|m| m.name == name) {
            methods.push(builtin(name, virt, void, arg));
        }
    }
}
