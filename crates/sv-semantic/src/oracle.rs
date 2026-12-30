//! Declared types for expression typing (builder phase N6): the type a
//! declaration, data type or untyped parameter has, as slang prints it
//! (`Type::toString`) and as its integral shape (width, signedness, four
//! states), seen from where it is written. Rules type expressions on top
//! of this; see `svlang-lint`'s expression typer and tools/oracles/exprdump.cpp.

use super::types::INT_TYPES;
use super::*;

pub use sv_ir::TypeInfo;

/// A [`TypeOracle::decl_type`] query: (tree, data type, declarator).
type DeclKey = (usize, Option<sv_syntax::NodeId>, Option<sv_syntax::NodeId>);

/// A constant expression's value, width and signedness.
type ConstValue = (i128, u32, bool);

/// The builder's scopes and constant evaluation, read-only.
pub struct TypeOracle<'t> {
    b: Builder<'t>,
    regions: Vec<crate::ScopeMap>,
    /// Answers already given (constant functions make some slow).
    decls: std::cell::RefCell<HashMap<DeclKey, TypeInfo>>,
    values: std::cell::RefCell<HashMap<(usize, sv_syntax::NodeId), TypeInfo>>,
    consts: std::cell::RefCell<HashMap<(usize, sv_syntax::NodeId), Option<ConstValue>>>,
    /// Enum members and package members by (scope, package, name).
    members: std::cell::RefCell<HashMap<(usize, String, String), Option<TypeInfo>>>,
    /// The specialization of a generic class to type its body in (see
    /// [`Self::set_spec`]); otherwise its representative.
    spec: std::cell::RefCell<Option<(usize, Env)>>,
    /// An enum typedef's type, by (tree, typedef, scope), where no
    /// specialization applies.
    enum_types: std::cell::RefCell<HashMap<(usize, sv_syntax::NodeId, usize), Option<TypeInfo>>>,
    /// The instances [`Self::elaborate`] found, and the one being typed
    /// (see [`Self::set_instance`]): its definition's scope.
    instances: Vec<crate::elab::InstLog>,
    inst: std::cell::Cell<Option<(usize, usize)>>,
}

impl<'t> TypeOracle<'t> {
    /// Builds the scopes and constant evaluation for `trees` once; every query
    /// after that is read-only (answers are cached).
    pub fn new(trees: &'t [Tree]) -> Self {
        let mut b = Builder::new(trees).with_collect_config(CollectConfig::designs_and_block_consts());
        b.collect_names();
        b.collect();
        let regions = (0..trees.len()).map(|t| b.scope_map(t)).collect();
        TypeOracle {
            b,
            regions,
            decls: Default::default(),
            values: Default::default(),
            consts: Default::default(),
            members: Default::default(),
            spec: Default::default(),
            enum_types: Default::default(),
            instances: Vec::new(),
            inst: Default::default(),
        }
    }

    /// Elaborates the design from `tops` (as `-top` names them; empty:
    /// every module nothing instantiates), so that module bodies can be
    /// typed per instance ([`Self::set_instance`]).
    pub fn elaborate(&mut self, tops: &[String]) {
        let mut e = crate::elab::Elab::new(&self.b);
        e.top = tops.to_vec();
        e.run();
        self.instances = std::mem::take(&mut e.inst_log);
        *self.b.eval.inst.borrow_mut() = Default::default();
    }

    /// How many instances [`Self::elaborate`] found.
    pub fn instance_count(&self) -> usize {
        self.instances.len()
    }

    /// Instance `i`'s definition (its module, interface or program).
    pub fn instance_decl(&self, i: usize) -> (usize, sv_syntax::NodeId) {
        let d = self.instances[i].decl;
        (d.tree, d.node)
    }

    /// How many copies slang builds of a body or generate item in instance
    /// `i` (generate loops unrolled, branches no condition takes included).
    pub fn instance_copies(&self, i: usize, tree: usize, n: sv_syntax::NodeId) -> usize {
        self.instances[i].copies.get(&NodeRef { tree, node: n }).copied().unwrap_or(0)
    }

    /// What instance `i`'s body is typed with: its parameter values and type
    /// parameters. Instances with equal keys type alike.
    pub fn instance_key(&self, i: usize) -> u64 {
        use std::hash::{Hash, Hasher};
        let x = &self.instances[i];
        let mut h = std::collections::hash_map::DefaultHasher::new();
        (x.decl.tree, x.decl.node.0).hash(&mut h);
        let mut vals = x.vals.pairs();
        vals.sort();
        vals.hash(&mut h);
        let mut env: Vec<String> = x
            .env
            .iter()
            .map(|(k, b)| format!("{k}={}:{}@{}#{}", b.node.tree, b.node.node.0, b.scope, b.env.len()))
            .collect();
        env.sort();
        env.hash(&mut h);
        h.finish()
    }

    /// Types module bodies as instance `i` sees them (its parameter values
    /// and type parameters), or with their defaults with `None`. Answers
    /// already given are dropped.
    pub fn set_instance(&self, i: Option<usize>) {
        let at = i.and_then(|i| Some((i, *self.b.node_scope.get(&self.instances.get(i)?.decl)?)));
        self.inst.set(at);
        *self.b.eval.inst.borrow_mut() = match at {
            Some((i, _)) => self.instances[i].vals.clone(),
            None => Default::default(),
        };
        *self.b.eval.sig_scopes.borrow_mut() = match at {
            Some((i, _)) => vec![self.instances[i].sig_scope.clone()],
            None => Vec::new(),
        };
        self.b.cache.const_cache.borrow_mut().clear();
        self.decls.borrow_mut().clear();
        self.values.borrow_mut().clear();
        self.consts.borrow_mut().clear();
        self.members.borrow_mut().clear();
        self.enum_types.borrow_mut().clear();
    }

    fn scope_of(&self, tree: usize, n: sv_syntax::NodeId) -> usize {
        match self.b.trees[tree].token_bounds(n).map(|b| b.0) {
            Some(tok) => Builder::scope_at(&self.regions[tree], tok, self.b.unit),
            None => self.b.unit,
        }
    }

    /// The generic class around a node and how many specializations slang
    /// elaborates of it (`None` outside a generic class).
    pub fn specs_at(&self, tree: usize, n: sv_syntax::NodeId) -> Option<(usize, usize)> {
        let g = self.b.generic_owner(self.scope_of(tree, n))?;
        Some((g, self.b.spec_sets.get(&g).map_or(0, |m| m.len())))
    }

    /// Types generic class `g`'s body in its `i`th specialization (as
    /// [`Self::specs_at`] counts them), or as before with `None`. Answers
    /// already given are dropped.
    pub fn set_spec(&self, spec: Option<(usize, usize)>) {
        let env = spec.and_then(|(g, i)| Some((g, self.b.spec_sets.get(&g)?.values().nth(i)?.1.clone())));
        *self.spec.borrow_mut() = env;
        self.decls.borrow_mut().clear();
        self.values.borrow_mut().clear();
        self.consts.borrow_mut().clear();
        self.members.borrow_mut().clear();
    }

    /// The scope's environment: a class's type parameters at their defaults
    /// (or as the specialization being typed binds them).
    fn env_of(&self, scope: usize) -> Env {
        let mut cur = Some(scope);
        let inst = self.inst.get();
        while let Some(s) = cur {
            if let Some((i, _)) = inst.filter(|x| x.1 == s) {
                return self.instances[i].env.clone();
            }
            if let ScopeKind::Class(c) = self.b.scopes[s].kind {
                if let Some(env) = self.spec.borrow().as_ref().filter(|x| x.0 == c).map(|x| x.1.clone()) {
                    return env;
                }
                return self.b.rep_env.get(&c).cloned().unwrap_or_default();
            }
            cur = self.b.scopes[s].parent;
        }
        Env::default()
    }

    /// A declaration's type: its data type (`None` for an implicit one)
    /// and the declarator (for unpacked dimensions).
    pub fn decl_type(&self, tree: usize, dt: Option<sv_syntax::NodeId>, item: Option<sv_syntax::NodeId>) -> TypeInfo {
        if let Some(t) = self.decls.borrow().get(&(tree, dt, item)) {
            return t.clone();
        }
        let t = self.decl_type_uncached(tree, dt, item);
        self.decls.borrow_mut().insert((tree, dt, item), t.clone());
        t
    }

    fn decl_type_uncached(
        &self,
        tree: usize,
        dt: Option<sv_syntax::NodeId>,
        item: Option<sv_syntax::NodeId>,
    ) -> TypeInfo {
        let at = item.or(dt).unwrap_or(self.b.trees[tree].root);
        let scope = self.scope_of(tree, at);
        let env = self.env_of(scope);
        let r = |n| NodeRef { tree, node: n };
        if let Some(d) = dt {
            let toks = self.b.toks_of(r(d));
            let unpacked =
                item.is_some_and(|i| self.b.trees[tree].children(i).any(|c| self.b.trees[tree].kind(c) == Dim));
            if !unpacked {
                if let ["type", "(", ident, ")"] = toks.as_slice() {
                    if let Some(resolved) = self.type_operator_target(scope, ident) {
                        return resolved;
                    }
                } else if toks.first() == Some(&"type") {
                    if let Some(inner) = self.b.trees[tree].children(d).find(|&c| self.b.trees[tree].kind(c) != Dim) {
                        if let Some(resolved) = self.type_operator_expr(tree, scope, inner) {
                            return resolved;
                        }
                    }
                } else if let [ident] = toks.as_slice() {
                    for (ti, tr) in self.b.trees.iter().enumerate() {
                        for n in tr.preorder() {
                            if tr.kind(n) == sv_syntax::SyntaxKind::NetTypeDecl
                                && tr.child(n, sv_syntax::SyntaxKind::Name).is_some_and(|nm| tr.bare_text(nm) == *ident)
                            {
                                if let Some(ndt) = tr.child(n, sv_syntax::SyntaxKind::DataType) {
                                    let mut resolved = self.decl_type(ti, Some(ndt), None);
                                    if resolved.src.is_some() {
                                        resolved.text = self.b.type_string(
                                            Some(NodeRef { tree: ti, node: ndt }),
                                            None,
                                            self.scope_of(ti, n),
                                            &Env::default(),
                                            true,
                                        );
                                    }
                                    return resolved;
                                }
                            }
                        }
                    }
                }
            }
        }
        let text = self.b.type_string(dt.map(r), item.map(r), scope, &env, false);
        let unpacked = item.is_some_and(|i| self.b.trees[tree].children(i).any(|c| self.b.trees[tree].kind(c) == Dim));
        let integral = match (dt, unpacked) {
            (_, true) => None,
            (Some(d), _) => self.shape(r(d), scope, &env),
            (None, _) => Some((1, false, true)),
        };
        let four_state = integral.map_or_else(|| dt.is_none_or(|d| self.four_state(r(d), scope, &env, 0)), |x| x.2);
        let aggregate = dt.is_some_and(|d| self.aggregate(r(d), 0));
        TypeInfo { text, integral, four_state, src: dt.filter(|_| !unpacked).map(|d| (tree, d)), aggregate }
    }

    fn type_operator_target(&self, scope: usize, ident: &str) -> Option<TypeInfo> {
        let b = &self.b;
        let mut cur = Some(scope);
        while let Some(s) = cur {
            let sc = &b.scopes[s];
            if let Some(Member::Var { decl, item }) = sc.values.get(ident) {
                return Some(self.decl_type(item.tree, b.child(*decl, DataType).map(|d| d.node), Some(item.node)));
            }
            if let Some(&(dt, v)) = sc.consts.get(ident) {
                let item = v.and_then(|vn| b.parent_node(vn).filter(|&p| b.trees[vn.tree].kind(p) == Declarator));
                return match (dt, v) {
                    (Some(d), _) => Some(self.decl_type(d.tree, Some(d.node), item)),
                    (None, Some(vn)) => Some(self.value_type(vn.tree, vn.node)),
                    _ => None,
                };
            }
            if let Some(&td) = sc.typedefs.get(ident) {
                return Some(self.decl_type(td.tree, Some(td.node), None));
            }
            cur = sc.parent;
        }
        None
    }

    fn type_operator_expr(&self, tree: usize, scope: usize, e: sv_syntax::NodeId) -> Option<TypeInfo> {
        let t = &self.b.trees[tree];
        match t.kind(e) {
            NameExpr => self.type_operator_target(scope, &t.bare_text(e)),
            ParenExpr => t.children(e).next().and_then(|c| self.type_operator_expr(tree, scope, c)),
            BinaryExpr => {
                let mut kids = t.children(e);
                let (l, r) = (kids.next()?, kids.next()?);
                let lt = self.type_operator_expr(tree, scope, l)?;
                let rt = self.type_operator_expr(tree, scope, r)?;
                if matches!(lt.text.as_str(), "real" | "realtime") || matches!(rt.text.as_str(), "real" | "realtime") {
                    return Some(TypeInfo {
                        text: "real".into(),
                        integral: None,
                        four_state: false,
                        src: None,
                        aggregate: false,
                    });
                }
                if lt.text == "shortreal" && (rt.text == "shortreal" || rt.integral.is_some())
                    || rt.text == "shortreal" && lt.integral.is_some()
                {
                    return Some(TypeInfo {
                        text: "shortreal".into(),
                        integral: None,
                        four_state: false,
                        src: None,
                        aggregate: false,
                    });
                }
                crate::expr_types::binary_type(&lt, &rt, false)
            }
            _ => None,
        }
    }

    /// A data type written in an expression (`T'(x)`, a type parameter).
    pub fn data_type(&self, tree: usize, dt: sv_syntax::NodeId) -> TypeInfo {
        self.decl_type(tree, Some(dt), None)
    }

    /// Formats a `DataType` or specialization node canonically, matching `sv::sema`
    /// canonical formatting semantics.
    pub fn format_type(&self, tree: usize, dt: sv_syntax::NodeId) -> String {
        let info = self.decl_type(tree, Some(dt), None);
        crate::model::format_type(&info.text)
    }

    /// The type of an untyped parameter's value.
    pub fn value_type(&self, tree: usize, v: sv_syntax::NodeId) -> TypeInfo {
        if let Some(t) = self.values.borrow().get(&(tree, v)) {
            return t.clone();
        }
        let t = self.value_type_uncached(tree, v);
        self.values.borrow_mut().insert((tree, v), t.clone());
        t
    }

    fn value_type_uncached(&self, tree: usize, v: sv_syntax::NodeId) -> TypeInfo {
        let scope = self.scope_of(tree, v);
        let env = self.env_of(scope);
        let r = NodeRef { tree, node: v };
        let text = self.b.value_type(r, scope, &env);
        let integral = self.b.eval(r, scope, &env, 0).map(|c| (c.w.max(1), c.s, true));
        let four_state = integral.is_some_and(|x| x.2);
        TypeInfo { text, integral, four_state, src: None, aggregate: false }
    }

    /// The type of an enum member named at `at`: the enum, printed whole.
    pub fn enum_member(&self, tree: usize, at: sv_syntax::NodeId, name: &str) -> Option<TypeInfo> {
        let scope = self.scope_of(tree, at);
        let key = (scope, String::new(), name.to_string());
        if let Some(t) = self.members.borrow().get(&key) {
            return t.clone();
        }
        let t = self.enum_member_in(scope, name);
        self.members.borrow_mut().insert(key, t.clone());
        t
    }

    fn enum_member_in(&self, scope: usize, name: &str) -> Option<TypeInfo> {
        let env = self.env_of(scope);
        let (t, s) = self.b.enum_typedef(name, scope)?;
        if !env.is_empty() {
            return self.enum_type(t, s, &env);
        }
        let key = (t.tree, t.node, s);
        if let Some(v) = self.enum_types.borrow().get(&key) {
            return v.clone();
        }
        let v = self.enum_type(t, s, &env);
        self.enum_types.borrow_mut().insert(key, v.clone());
        v
    }

    fn enum_type(&self, t: crate::NodeRef, s: usize, env: &Env) -> Option<TypeInfo> {
        let text = self.b.typedef_target(t, s, env);
        let dt = self.b.child(t, DataType)?;
        let integral = self.shape(dt, s, env);
        let four_state = integral.is_some_and(|x| x.2);
        Some(TypeInfo { text, integral, four_state, src: Some((dt.tree, dt.node)), aggregate: true })
    }

    /// The type of `pkg::name`: a package variable, parameter or enum member.
    pub fn package_member(&self, pkg: &str, name: &str) -> Option<TypeInfo> {
        let key = (usize::MAX, pkg.to_string(), name.to_string());
        if let Some(t) = self.members.borrow().get(&key) {
            return t.clone();
        }
        let t = self.package_member_uncached(pkg, name);
        self.members.borrow_mut().insert(key, t.clone());
        t
    }

    fn package_member_uncached(&self, pkg: &str, name: &str) -> Option<TypeInfo> {
        let b = &self.b;
        let &p = b.packages.get(pkg)?;
        let sc = &b.scopes[p];
        if let Some(Member::Var { decl, item }) = sc.values.get(name) {
            return Some(self.decl_type(item.tree, b.child(*decl, DataType).map(|d| d.node), Some(item.node)));
        }
        if let Some(&(dt, v)) = sc.consts.get(name) {
            let typed = dt.is_some_and(|d| {
                !b.toks_of(d).iter().all(|t| matches!(*t, "signed" | "unsigned")) || b.child(d, Dim).is_some()
            });
            let item = v.and_then(|vn| b.parent_node(vn).filter(|&p| b.trees[vn.tree].kind(p) == Declarator));
            return match (typed, dt, v) {
                (true, Some(d), _) => Some(self.decl_type(d.tree, Some(d.node), item)),
                (_, _, Some(v)) => Some(self.value_type(v.tree, v.node)),
                _ => None,
            };
        }
        let (t, s) = b.enum_typedef(name, p)?;
        let env = Env::default();
        let text = b.typedef_target(t, s, &env);
        let dt = b.child(t, DataType)?;
        let integral = self.shape(dt, s, &env);
        let four_state = integral.is_some_and(|x| x.2);
        Some(TypeInfo { text, integral, four_state, src: Some((dt.tree, dt.node)), aggregate: true })
    }

    /// The type with its typedefs resolved, for matching (IEEE 1800 6.22.1):
    /// an enum, struct or union by its declaration's name, `reg` as `logic`,
    /// `realtime` as `real`.
    pub fn canonical(&self, t: &TypeInfo) -> String {
        let norm = |s: &str| match s {
            "reg" => "logic".to_string(),
            "realtime" => "real".to_string(),
            _ => s.replace("reg[", "logic[").replace("reg signed", "logic signed"),
        };
        if t.aggregate {
            return t.text.rsplit_once('}').map_or(t.text.clone(), |(_, n)| n.to_string());
        }
        let Some((tree, node)) = t.src else { return norm(&t.text) };
        let b = &self.b;
        let mut dt = NodeRef { tree, node };
        for _ in 0..16 {
            let scope = self.scope_of(dt.tree, dt.node);
            match b.lookup_type(dt, scope) {
                Some(Found::Typedef(td, _)) if b.children(td).into_iter().all(|c| b.kind(c) != Dim) => {
                    match b.child(td, DataType) {
                        Some(i) => dt = i,
                        None => break,
                    }
                }
                Some(Found::Param(..)) => {
                    let name = b.toks_of(dt).concat();
                    match self.env_of(scope).get(&name) {
                        Some(bd) => dt = bd.node,
                        None => break,
                    }
                }
                _ => break,
            }
        }
        let r = self.decl_type(dt.tree, Some(dt.node), None);
        if r.aggregate {
            return t.text.rsplit_once('}').map_or(t.text.clone(), |(_, n)| n.to_string());
        }
        norm(&r.text)
    }

    /// The class declaration (tree, node) a declared type names, through
    /// typedefs and specializations.
    pub fn class_decl(&self, tree: usize, dt: sv_syntax::NodeId) -> Option<(usize, sv_syntax::NodeId)> {
        let b = &self.b;
        let scope = self.scope_of(tree, dt);
        let env = self.env_of(scope);
        match b.resolve_env(NodeRef { tree, node: dt }, scope, &env, 0).resolved {
            crate::Resolved::Class(c) => Some((b.classes[c].node.tree, b.classes[c].node.node)),
            _ => None,
        }
    }

    /// For a name standing for a class type (`uvm_config_db#(int)`, or a
    /// typedef of one): the class's name and the type its parameter
    /// `param` is bound to.
    pub fn class_arg(&self, tree: usize, n: sv_syntax::NodeId, param: &str) -> Option<(String, Option<TypeInfo>)> {
        let b = &self.b;
        let scope = self.scope_of(tree, n);
        let env = self.env_of(scope);
        let ti = b.resolve_env(NodeRef { tree, node: n }, scope, &env, 0);
        let crate::Resolved::Class(c) = ti.resolved else { return None };
        let arg = ti.args.get(param).map(|bd| {
            if bd.env.is_empty() && bd.scope == self.scope_of(bd.node.tree, bd.node.node) {
                self.decl_type(bd.node.tree, Some(bd.node.node), None)
            } else {
                let text = b.type_string(Some(bd.node), None, bd.scope, &bd.env, false);
                let integral = self.shape(bd.node, bd.scope, &bd.env);
                let four_state = integral.map_or_else(|| self.four_state(bd.node, bd.scope, &bd.env, 0), |x| x.2);
                let aggregate = self.aggregate(bd.node, 0);
                TypeInfo { text, integral, four_state, src: Some((bd.node.tree, bd.node.node)), aggregate }
            }
        });
        Some((b.classes[c].name.clone(), arg))
    }

    /// The result of a method of class declaration `class` whose return
    /// type `ret` is one of its type parameters, called on a value declared
    /// with type `recv`: the type the receiver's specialization binds it to,
    /// printed as slang prints the parameter.
    pub fn method_result(
        &self,
        tree: usize,
        recv: sv_syntax::NodeId,
        class: (usize, sv_syntax::NodeId),
        ret: sv_syntax::NodeId,
    ) -> Option<TypeInfo> {
        let b = &self.b;
        let r = NodeRef { tree, node: recv };
        let scope = self.scope_of(tree, recv);
        let env = self.env_of(scope);
        let ti = b.resolve_env(r, scope, &env, 0);
        let crate::Resolved::Class(c) = ti.resolved else { return None };
        if (b.classes[c].node.tree, b.classes[c].node.node) != class {
            return None;
        }
        let name = b.toks_of(NodeRef { tree: class.0, node: ret }).concat();
        let bd = ti.args.get(&name)?;
        let shown = self.data_type(class.0, ret);
        let actual = self.decl_type(bd.node.tree, Some(bd.node.node), None);
        Some(TypeInfo { text: shown.text, ..actual })
    }

    /// For a name or member chain whose value is a class handle (`x`,
    /// `this.x`, `a.b.c`): the class's name and its type arguments, each
    /// resolved to the type it stands for, as slang prints that type's
    /// canonical form (None for a value parameter). Unlike the printed
    /// specialization (`C#(T)`), these do not depend on which code made the
    /// specialization first. `local` is the declared type of a local
    /// variable the chain starts from.
    pub fn class_args(
        &self,
        tree: usize,
        e: sv_syntax::NodeId,
        local: Option<(usize, sv_syntax::NodeId)>,
    ) -> Option<(String, Vec<Option<String>>)> {
        let scope = self.scope_of(tree, e);
        let env = self.env_of(scope);
        let local = local.map(|(t, n)| NodeRef { tree: t, node: n });
        let (c, args) = self.b.expr_class(NodeRef { tree, node: e }, scope, &env, local, 0)?;
        Some((self.b.classes[c].name.clone(), self.b.resolved_type_args(c, &args)))
    }

    /// The type of member `name` of a struct or union typed value.
    pub fn member(&self, base: &TypeInfo, name: &str) -> Option<TypeInfo> {
        let b = &self.b;
        // A virtual interface's signal.
        let rest = base.text.strip_prefix("virtual ").unwrap_or(&base.text);
        let rest = rest.strip_prefix("interface ").unwrap_or(rest);
        let iface = rest.split(['#', '.', ' ']).next().unwrap_or("");
        if let Some(&decl) = b.interfaces.get(iface).filter(|_| base.integral.is_none()) {
            let mut todo = vec![decl];
            while let Some(n) = todo.pop() {
                for k in b.children(n) {
                    match b.kind(k) {
                        DataDecl | Port => {
                            for d in b.children(k) {
                                if b.kind(d) == Declarator && b.name_of(d).is_some_and(|x| x.0 == name) {
                                    return Some(self.decl_type(
                                        d.tree,
                                        b.child(k, DataType).map(|x| x.node),
                                        Some(d.node),
                                    ));
                                }
                            }
                        }
                        Header | PortList | Body | GenerateRegion => todo.push(k),
                        _ => {}
                    }
                }
            }
            return None;
        }
        let (tree, node) = base.src?;
        let mut dt = NodeRef { tree, node };
        let mut env = None;
        for _ in 0..16 {
            if matches!(b.own_tokens(dt).first().copied(), Some("struct" | "union")) {
                for m in b.children(dt) {
                    if b.kind(m) != DataDecl {
                        continue;
                    }
                    for d in b.children(m) {
                        if b.kind(d) == Declarator && b.name_of(d).is_some_and(|n| n.0 == name) {
                            return Some(self.decl_type(d.tree, b.child(m, DataType).map(|x| x.node), Some(d.node)));
                        }
                    }
                }
                return None;
            }
            let scope = self.scope_of(dt.tree, dt.node);
            // A type parameter, as the instance being typed binds it (and
            // its parents bind theirs).
            let e: Env = env.take().unwrap_or_else(|| self.env_of(scope));
            if let [n] = b.toks_of(dt).as_slice() {
                if let Some(bd) = e.get(*n) {
                    dt = bd.node;
                    env = Some(bd.env.clone());
                    continue;
                }
            }
            match b.lookup_type(dt, scope) {
                Some(Found::Typedef(t, _)) if b.children(t).into_iter().all(|c| b.kind(c) != Dim) => {
                    dt = b.child(t, DataType)?
                }
                // `localparam type t = struct packed {...}`
                Some(Found::Param(Some(d), _)) if b.kind(d) == DataType => dt = d,
                _ => return None,
            }
        }
        None
    }

    /// A constant expression's value, width and signedness.
    pub fn eval(&self, tree: usize, e: sv_syntax::NodeId) -> Option<(i128, u32, bool)> {
        if let Some(t) = self.consts.borrow().get(&(tree, e)) {
            return *t;
        }
        let t = self.eval_uncached(tree, e);
        self.consts.borrow_mut().insert((tree, e), t);
        t
    }

    fn eval_uncached(&self, tree: usize, e: sv_syntax::NodeId) -> Option<(i128, u32, bool)> {
        let scope = self.scope_of(tree, e);
        let env = self.env_of(scope);
        let c = self.b.eval(NodeRef { tree, node: e }, scope, &env, 0)?;
        c.known().then(|| (c.i(), c.w, c.s))
    }

    fn aggregate(&self, dt: NodeRef, depth: usize) -> bool {
        let b = &self.b;
        if depth > 16 {
            return false;
        }
        if matches!(b.own_tokens(dt).first().copied(), Some("enum" | "struct" | "union")) {
            return true;
        }
        let scope = self.scope_of(dt.tree, dt.node);
        match b.lookup_type(dt, scope) {
            Some(Found::Typedef(t, _)) => b.child(t, DataType).is_some_and(|i| self.aggregate(i, depth + 1)),
            _ => false,
        }
    }

    /// Width, signedness and four states of an integral data type.
    fn shape(&self, dt: NodeRef, scope: usize, env: &Env) -> Option<(u32, bool, bool)> {
        let (w, s) = self.b.int_shape(dt, scope, env, 0)?;
        Some((w, s, self.four_state(dt, scope, env, 0)))
    }

    /// The type holds x and z: logic, reg, integer, time, an implicit
    /// type, or an aggregate or enum built on one.
    fn four_state(&self, dt: NodeRef, scope: usize, env: &Env, depth: usize) -> bool {
        if depth > 24 {
            return false;
        }
        let b = &self.b;
        let own = b.own_tokens(dt);
        if let Some(k) = own.iter().find(|t| INT_TYPES.contains(t)) {
            return matches!(*k, "logic" | "reg" | "integer" | "time");
        }
        match own.first().copied() {
            Some("enum") => return b.child(dt, DataType).is_some_and(|i| self.four_state(i, scope, env, depth + 1)),
            Some("struct" | "union") => {
                return b
                    .children(dt)
                    .into_iter()
                    .filter(|m| b.kind(*m) == DataDecl)
                    .any(|m| b.child(m, DataType).is_some_and(|i| self.four_state(i, scope, env, depth + 1)))
            }
            _ => {}
        }
        let toks = b.toks_of(dt);
        // Implicit (`[7:0] x`, `signed x`): no type name before the dimensions.
        let named = toks.iter().take_while(|t| **t != "[").any(|t| {
            t.starts_with(|c: char| c.is_alphabetic() || c == '_' || c == '\\') && !matches!(*t, "signed" | "unsigned")
        });
        if !named {
            return true;
        }
        if let [name] = toks.as_slice() {
            if let Some(bd) = env.get(*name) {
                return self.four_state(bd.node, bd.scope, &bd.env, depth + 1);
            }
        }
        match b.lookup_type(dt, scope) {
            Some(Found::Typedef(t, s)) => b.child(t, DataType).is_some_and(|i| self.four_state(i, s, env, depth + 1)),
            Some(Found::Param(Some(d), s)) => self.four_state(d, s, env, depth + 1),
            _ => false,
        }
    }
}
