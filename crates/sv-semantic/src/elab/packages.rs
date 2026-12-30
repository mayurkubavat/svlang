//! Package and compilation-unit scope population, typedef/enum/import/modport
//! recording, and IEEE 1800-2023 timescale resolution.
//!
//! # Responsibilities
//!
//! - Collecting package and `$unit` parameters, typedefs, enums, and subroutines.
//! - Recording per-instance typedefs, enum constants, wildcard/explicit imports,
//!   and interface modport port directions.
//! - Resolving design-element `timeunit`/`timeprecision` and `` `timescale `` metadata.

use super::*;

impl<'b, 't> Elab<'b, 't> {
    pub(super) fn record_typedef(&mut self, td: NodeRef, tname: &str, scope: usize, vals: &Vals) {
        if self.uninst > 0 {
            return;
        }
        let Some(&inst_id) = self.design_stack.last() else { return };
        let b = self.b;
        let Some(dt) = b.child(td, DataType) else { return };
        let env = self.env();
        let (resolved, pbounds) = {
            let _inst = b.replace_inst(vals.clone());
            let udims: Vec<NodeRef> = b.children(td).into_iter().filter(|c| b.kind(*c) == Dim).collect();
            let resolved = if udims.is_empty() {
                b.rtl_data_type(dt, scope, &env, Some(tname.to_string()), 0)
            } else {
                b.rtl_type(Some(dt), Some(td), scope, &env, 0)
            };
            let pbounds = b.packed_1d_bounds(Some(dt), scope, &env, 0);
            (resolved, pbounds)
        };
        let prefix = self.cur_gen_prefix();
        if let Some(pb) = pbounds {
            self.design.instances[inst_id.0 as usize].typedef_bounds.push((prefix.clone(), tname.to_string(), pb));
        }
        self.design.instances[inst_id.0 as usize].typedefs.push((prefix, tname.to_string(), resolved));
    }

    pub(super) fn record_import(&mut self, imp: NodeRef) {
        if self.uninst > 0 {
            return;
        }
        let Some(&inst_id) = self.design_stack.last() else { return };
        let toks = self.b.toks_of(imp);
        let prefix = self.cur_gen_prefix();
        let mut i = 1;
        while i + 2 < toks.len() {
            if toks[i + 1] == "::" {
                let item = if toks[i + 2] == "*" { None } else { Some(toks[i + 2].to_string()) };
                self.design.instances[inst_id.0 as usize].imports.push((prefix.clone(), toks[i].to_string(), item));
                i += 3;
            } else {
                i += 1;
            }
            if i < toks.len() && toks[i] == "," {
                i += 1;
            }
        }
    }

    pub(super) fn parse_timeunit_decl(&self, node: NodeRef) -> (Option<i32>, Option<i32>) {
        let toks = self.b.toks_of(node);
        let Some(&kw) = toks.first() else { return (None, None) };
        if kw == "timeunit" {
            let u = toks.get(1).and_then(|s| sv_syntax::parse_time_unit_exp(s));
            let p = if toks.get(2) == Some(&"/") {
                toks.get(3).and_then(|s| sv_syntax::parse_time_unit_exp(s))
            } else {
                None
            };
            (u, p)
        } else if kw == "timeprecision" {
            let p = toks.get(1).and_then(|s| sv_syntax::parse_time_unit_exp(s));
            (None, p)
        } else {
            (None, None)
        }
    }

    pub(super) fn record_global_precision(&mut self, prec: i32) {
        self.design.global_time_precision = Some(match self.design.global_time_precision {
            Some(cur) => cur.min(prec),
            None => prec,
        });
    }

    pub(super) fn resolve_design_timescale(&mut self, decl: NodeRef) -> Option<Timescale> {
        let b = self.b;
        let t = &b.trees[decl.tree];
        let mut local_u = None;
        let mut local_p = None;
        let scan = |parent: NodeRef, lu: &mut Option<i32>, lp: &mut Option<i32>| {
            for c in b.children(parent) {
                if b.kind(c) == TimeunitDecl {
                    let (u, p) = self.parse_timeunit_decl(c);
                    if u.is_some() && lu.is_none() {
                        *lu = u;
                    }
                    if p.is_some() && lp.is_none() {
                        *lp = p;
                    }
                }
            }
        };
        scan(decl, &mut local_u, &mut local_p);
        if let Some(body) = b.child(decl, Body) {
            scan(body, &mut local_u, &mut local_p);
        }
        let mut unit_u = None;
        let mut unit_p = None;
        let root = NodeRef { tree: decl.tree, node: t.root };
        scan(root, &mut unit_u, &mut unit_p);

        let at = t.token_bounds(decl.node).map_or(0, |x| x.0);
        let pp_ts = t.timescale_specs.iter().take_while(|(idx, _)| *idx <= at).last().and_then(|x| x.1);

        let eff_u = local_u.or(unit_u).or(pp_ts.map(|(u, _)| u));
        let eff_p = local_p.or(unit_p).or(pp_ts.map(|(_, p)| p)).or(eff_u);
        let ts = match (eff_u, eff_p) {
            (Some(u), Some(p)) => Some(Timescale { unit: u, precision: p }),
            (None, Some(p)) => Some(Timescale { unit: sv_syntax::DEFAULT_TIME_UNIT.max(p), precision: p }),
            _ => None,
        };
        if let Some(ts) = ts {
            self.record_global_precision(ts.precision);
        }
        ts
    }

    pub(super) fn collect_packages_and_unit(&mut self) {
        let pkg_entries: Vec<(String, usize)> = self.b.packages.iter().map(|(k, &v)| (k.clone(), v)).collect();
        for (pkg_name, scope_idx) in pkg_entries {
            let pscope = self.build_package_scope(&pkg_name, scope_idx, None);
            self.design.packages.insert(pkg_name, pscope);
        }
        let any_isolated = self.b.trees.iter().any(|t| t.isolated_unit);
        if any_isolated {
            for ti in 0..self.b.trees.len() {
                let sc = self.b.unit_for(ti);
                let ps = self.build_package_scope("$unit", sc, Some(ti));
                self.design.unit_scopes.push(ps);
            }
            if let Some(first) = self.design.unit_scopes.first().cloned() {
                self.design.unit_scope = first;
            }
        } else {
            let unit_scope = self.build_package_scope("$unit", self.b.unit, None);
            self.design.unit_scope = unit_scope;
        }
        // Record any compilation-unit / package-level `timeprecision` or `` `timescale `` in global precision.
        for (ti, t) in self.b.trees.iter().enumerate() {
            for &(_, spec) in &t.timescale_specs {
                if let Some((_, p)) = spec {
                    self.record_global_precision(p);
                }
            }
            let root = NodeRef { tree: ti, node: t.root };
            for c in self.b.children(root) {
                if self.b.kind(c) == TimeunitDecl {
                    let (u, p) = self.parse_timeunit_decl(c);
                    if let Some(p) = p.or(u) {
                        self.record_global_precision(p);
                    }
                } else if self.b.kind(c) == PackageDecl {
                    for pc in self.b.children(c) {
                        if self.b.kind(pc) == TimeunitDecl {
                            let (u, p) = self.parse_timeunit_decl(pc);
                            if let Some(p) = p.or(u) {
                                self.record_global_precision(p);
                            }
                        }
                    }
                }
            }
        }
    }

    pub(super) fn build_package_scope(
        &mut self,
        name: &str,
        scope_idx: usize,
        only_tree: Option<usize>,
    ) -> PackageScope {
        let b = self.b;
        let empty: Env = Rc::new(HashMap::default());
        let mut out = PackageScope {
            name: name.to_string(),
            imports: b.scopes[scope_idx].imports.clone(),
            params: Vec::new(),
            param_bounds: Vec::new(),
            enum_consts: Vec::new(),
            typedefs: Vec::new(),
            typedef_bounds: Vec::new(),
            subroutines: Vec::new(),
            array_params: Vec::new(),
        };
        for (ti, t) in b.trees.iter().enumerate() {
            if let Some(want) = only_tree {
                if ti != want {
                    continue;
                }
            }
            let root = NodeRef { tree: ti, node: t.root };
            for c in b.children(root) {
                match b.kind(c) {
                    PackageDecl if name != "$unit" => {
                        if b.name_of(c).is_some_and(|(n, _)| n == name) {
                            for item in b.children(c) {
                                self.populate_pkg_item(&mut out, item, scope_idx, &empty);
                            }
                        }
                    }
                    ParamDecl | TypedefDecl | DataDecl | FunctionDecl | TaskDecl | DpiImport | LetDecl
                    | SequenceDecl | PropertyDecl
                        if name == "$unit" =>
                    {
                        self.populate_pkg_item(&mut out, c, scope_idx, &empty);
                    }
                    _ => {}
                }
            }
        }
        out
    }

    pub(super) fn populate_pkg_item(&mut self, out: &mut PackageScope, item: NodeRef, scope_idx: usize, empty: &Env) {
        let b = self.b;
        match b.kind(item) {
            ParamDecl if !b.own_tokens(item).contains(&"type") && !b.own_tokens(item).contains(&"defparam") => {
                let dt = b.child(item, DataType);
                let shape = dt.and_then(|t| b.int_shape(t, scope_idx, empty, 0));
                let two = dt.is_some_and(|t| b.two_state(t));
                for d in b.children(item).into_iter().filter(|d| b.kind(*d) == Declarator) {
                    let Some((pname, _)) = b.name_of(d) else { continue };
                    let Some(vnode) = b.children(d).into_iter().find(|k| !matches!(b.kind(*k), Name | Dim)) else {
                        continue;
                    };
                    // A table: kept as its initializer, bound against the type where it is read.
                    if dt.is_some() && b.child(d, Dim).is_some() {
                        let pty = b.rtl_type(dt, Some(d), scope_idx, empty, 0);
                        if !pty.is_packed() && !matches!(pty, RtlType::NonSynthesizable(_)) {
                            out.array_params.push((pname, pty, vnode.tree, vnode.node));
                            continue;
                        }
                    }
                    let val = match dt {
                        Some(t) if b.kind(vnode) == AssignPattern => {
                            b.eval_typed(vnode, Ty::of(t, scope_idx), scope_idx, empty, 0)
                        }
                        _ => b.eval_xz(vnode, scope_idx, empty, two).map(|c| match shape {
                            Some((w, s)) if c.w < w => {
                                let x = b.eval_ctx(vnode, w, s, scope_idx, empty, 0).unwrap_or_else(|| c.cast(w, s));
                                if two {
                                    x.two_state()
                                } else {
                                    x
                                }
                            }
                            Some((w, s)) => c.cast(w, s),
                            None => c,
                        }),
                    };
                    if let Some(cv) = val {
                        let pty = match dt {
                            Some(_) => b.rtl_type(dt, Some(d), scope_idx, empty, 0),
                            None => RtlType::Integral { width: cv.w.max(1), signed: cv.s, four_state: !cv.known() },
                        };
                        if let Some(pb) = b.packed_1d_bounds(dt, scope_idx, empty, 0) {
                            out.param_bounds.push((pname.clone(), pb));
                        }
                        let loc = self.loc_of(d);
                        out.params.push((pname, cv, pty, loc));
                    }
                }
            }
            TypedefDecl | NetTypeDecl => {
                let alias = b.name_of(item).map(|x| x.0);
                if let Some(dt) = b.child(item, DataType) {
                    let rty = b.rtl_type(Some(dt), Some(item), scope_idx, empty, 0);
                    if let RtlType::Enum { variants, .. } = &rty {
                        for (vn, vc) in variants {
                            out.enum_consts.push((vn.clone(), vc.clone(), rty.clone()));
                        }
                    }
                    if let Some(tname) = alias {
                        if let Some(pb) = b.packed_1d_bounds(Some(dt), scope_idx, empty, 0) {
                            out.typedef_bounds.push((tname.clone(), pb));
                        }
                        out.typedefs.push((tname, rty));
                    }
                }
            }
            DataDecl => {
                if let Some(dt) = b.child(item, DataType) {
                    if b.own_tokens(dt).first() == Some(&"enum") {
                        let rty = b.rtl_data_type(dt, scope_idx, empty, None, 0);
                        if let RtlType::Enum { variants, .. } = &rty {
                            for (vn, vc) in variants {
                                out.enum_consts.push((vn.clone(), vc.clone(), rty.clone()));
                            }
                        }
                    }
                }
            }
            FunctionDecl | TaskDecl | DpiImport | LetDecl | SequenceDecl | PropertyDecl => {
                if let Some(n) = b.child(item, Name) {
                    let toks = b.toks_of(n);
                    if !toks.contains(&"::") {
                        if let Some(&last) = toks.last() {
                            let clean = last.strip_prefix('\\').unwrap_or(last);
                            let kind = match b.kind(item) {
                                FunctionDecl => ElabItemKind::FunctionDecl,
                                TaskDecl => ElabItemKind::TaskDecl,
                                DpiImport => ElabItemKind::DpiImport,
                                LetDecl => ElabItemKind::LetDecl,
                                SequenceDecl => ElabItemKind::SequenceDecl,
                                _ => ElabItemKind::PropertyDecl,
                            };
                            let loc = self.loc_of(item);
                            out.subroutines.push((clean.to_string(), kind, item.tree, item.node, loc));
                        }
                    }
                }
            }
            _ => {}
        }
    }

    pub(super) fn record_enums_in(&mut self, n: NodeRef, scope: usize, vals: &Vals, alias: Option<String>) {
        if self.uninst > 0 {
            return;
        }
        let Some(&inst_id) = self.design_stack.last() else { return };
        let b = self.b;
        let env = self.env();
        let _inst = b.replace_inst(vals.clone());
        let mut stack: Vec<(NodeRef, Option<String>)> =
            b.children(n).into_iter().filter(|c| b.kind(*c) == DataType).map(|c| (c, alias.clone())).collect();
        for c in b.children(n).into_iter().filter(|c| b.kind(*c) == Declarator) {
            stack.extend(b.children(c).into_iter().filter(|d| b.kind(*d) == DataType).map(|d| (d, None)));
        }
        let prefix = self.cur_gen_prefix();
        while let Some((dt, al)) = stack.pop() {
            match b.own_tokens(dt).first().copied() {
                Some("enum") => {
                    let ety = b.rtl_data_type(dt, scope, &env, al, 0);
                    if let RtlType::Enum { variants, .. } = &ety {
                        for (vname, cval) in variants {
                            self.design.instances[inst_id.0 as usize].enum_consts.push((
                                prefix.clone(),
                                vname.clone(),
                                cval.clone(),
                                ety.clone(),
                            ));
                        }
                    }
                }
                Some("struct" | "union") => {}
                _ => {
                    stack.extend(b.children(dt).into_iter().filter(|c| b.kind(*c) == DataType).map(|c| (c, None)));
                }
            }
        }
    }

    pub(super) fn record_modport(&mut self, n: NodeRef) {
        if self.uninst > 0 {
            return;
        }
        let Some(&inst_id) = self.design_stack.last() else { return };
        let b = self.b;
        let t = b.tree(n);
        for d in b.children(n).into_iter().filter(|c| b.kind(*c) == Declarator) {
            let Some((mp_name, _)) = b.name_of(d) else { continue };
            let mut ports = Vec::new();
            let mut dir = PortDir::Inout;
            let mut in_parens = false;
            let mut skip_depth = 0usize;
            for &ti in &t.token_range(d.node) {
                let txt = &*t.tokens[ti as usize].text;
                if txt == "(" {
                    if in_parens {
                        skip_depth += 1;
                    } else {
                        in_parens = true;
                    }
                    continue;
                }
                if txt == ")" {
                    if skip_depth > 0 {
                        skip_depth -= 1;
                    } else {
                        in_parens = false;
                    }
                    continue;
                }
                if !in_parens || skip_depth > 0 {
                    continue;
                }
                match txt {
                    "input" => dir = PortDir::Input,
                    "output" => dir = PortDir::Output,
                    "inout" => dir = PortDir::Inout,
                    "ref" => dir = PortDir::Ref,
                    "," | "." | "clocking" | "import" | "export" | "function" | "task" => {}
                    ident => {
                        let clean = ident.strip_prefix('\\').unwrap_or(ident);
                        if !clean.is_empty()
                            && clean.chars().next().is_some_and(|c| c.is_ascii_alphabetic() || c == '_')
                        {
                            ports.push((clean.to_string(), dir));
                        }
                    }
                }
            }
            self.design.instances[inst_id.0 as usize].modports.push((mp_name, ports));
        }
    }
}
