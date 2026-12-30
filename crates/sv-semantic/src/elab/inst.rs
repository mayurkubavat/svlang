//! Module, interface, and program instantiation, port-connection extraction,
//! black-box stub elaboration, and IEEE 1800-2023 port validation.
//!
//! # Responsibilities
//!
//! - Parsing positional, named, implicit-named, and `.*` port connections.
//! - Expanding instance arrays, resolving parameter overrides, and elaborating child instances.
//! - Validating port names, directions, widths, and array-of-instance slice mappings.

use super::*;

impl<'b, 't> Elab<'b, 't> {
    pub(super) fn extract_port_conns(&mut self, inst_node: NodeRef, vals: &Vals) -> Vec<PortConn> {
        let b = self.b;
        let Some(al) = b.child(inst_node, ArgList) else { return Vec::new() };
        let scope_prefix = self.cur_gen_prefix();
        let gen_consts = vals.active_consts();
        let inst_loc = self.loc_of(al);
        let t = b.tree(al);
        let mut out = Vec::new();
        let mut need_arg = true;
        let mut saw_comma = false;
        for ch in &t.node(al.node).children {
            match *ch {
                sv_syntax::Child::Token(ti) => match &*t.tokens[ti as usize].text {
                    "(" => need_arg = true,
                    "," => {
                        saw_comma = true;
                        if need_arg {
                            let idx = out.len();
                            out.push(PortConn {
                                port_name: None,
                                arg_index: idx,
                                expr: None,
                                implicit_named: false,
                                wildcard: false,
                                scope_prefix: scope_prefix.clone(),
                                gen_consts: gen_consts.clone(),
                                loc: inst_loc,
                            });
                        }
                        need_arg = true;
                    }
                    ")" => {
                        if need_arg && saw_comma {
                            let idx = out.len();
                            out.push(PortConn {
                                port_name: None,
                                arg_index: idx,
                                expr: None,
                                implicit_named: false,
                                wildcard: false,
                                scope_prefix: scope_prefix.clone(),
                                gen_consts: gen_consts.clone(),
                                loc: inst_loc,
                            });
                        }
                        need_arg = false;
                    }
                    _ => {}
                },
                sv_syntax::Child::Node(n) if t.kind(n) == Arg => {
                    need_arg = false;
                    let a = NodeRef { tree: al.tree, node: n };
                    let idx = out.len();
                    let own = b.own_tokens(a);
                    let expr = b.children(a).into_iter().find(|x| b.kind(*x) != Attribute).map(|x| (x.tree, x.node));
                    let loc = self.loc_of(a);
                    if own.starts_with(&[".", "*"]) {
                        out.push(PortConn {
                            port_name: None,
                            arg_index: idx,
                            expr: None,
                            implicit_named: false,
                            wildcard: true,
                            scope_prefix: scope_prefix.clone(),
                            gen_consts: gen_consts.clone(),
                            loc,
                        });
                    } else if own.first() == Some(&".") {
                        let pname = own.get(1).map(|s| s.strip_prefix('\\').unwrap_or(s).to_string());
                        let has_parens = own.contains(&"(");
                        out.push(PortConn {
                            port_name: pname,
                            arg_index: idx,
                            expr,
                            implicit_named: !has_parens && expr.is_none(),
                            wildcard: false,
                            scope_prefix: scope_prefix.clone(),
                            gen_consts: gen_consts.clone(),
                            loc,
                        });
                    } else {
                        out.push(PortConn {
                            port_name: None,
                            arg_index: idx,
                            expr,
                            implicit_named: false,
                            wildcard: false,
                            scope_prefix: scope_prefix.clone(),
                            gen_consts: gen_consts.clone(),
                            loc,
                        });
                    }
                }
                _ => {}
            }
        }
        out
    }

    /// `m #(...) a(...), b[0:1](...);`
    pub(super) fn instantiation(&mut self, c: NodeRef, path: &str, scope: usize, vals: &Vals, depth: usize) {
        if self.uninst > 0 {
            return;
        }
        let b = self.b;
        let Some(dt) = b.child(c, DataType) else { return };
        let def_lookup: String = b.toks_of(dt).into_iter().take_while(|&t| t != "#" && t != "(").collect();
        if def_lookup.is_empty() {
            return;
        }
        if self.design.udps.contains_key(&def_lookup) {
            self.instantiate_udp(c, &def_lookup, vals);
            return;
        }
        // IEEE 1800 23.3.2: only gate and UDP instances may have no name.
        for inst in b.children(c) {
            if b.kind(inst) == Instance && b.name_of(inst).is_none() && self.checked.insert(inst) {
                self.diags.push(crate::names::Diag {
                    tree: inst.tree,
                    node: inst.node,
                    message: format!(
                        "instance of '{def_lookup}' has no instance name; only gate and UDP instances may omit it"
                    ),
                });
            }
        }
        if let Some((chk_key, chk_decl, chk_scope)) = self.resolve_checker(&def_lookup, scope) {
            self.instantiate_checker(
                c,
                CheckerTarget { key: &chk_key, decl: chk_decl, scope: chk_scope, path, parent_scope: scope, depth },
                vals,
            );
            return;
        }
        let (def, cell_def_opt, _) = self.resolve_configured_def(path, "", &def_lookup);
        let Some(d) = cell_def_opt.or_else(|| self.defs.get(&def).cloned()) else {
            if self.black_box_modules.contains(&def_lookup) || self.black_box_modules.contains(&def) {
                self.instantiate_blackbox_stub(c, dt, &def, path, scope, vals);
                return;
            }
            // Nothing is elaborated for the instance, so say so: a design that silently
            // loses an instance is not the design that was read.
            if self.checked.insert(c) {
                self.diags.push(crate::names::Diag {
                    tree: c.tree,
                    node: dt.node,
                    message: format!("unknown module '{def_lookup}'"),
                });
            }
            return;
        };
        let child = d.decl;
        let mut over = Overrides::default();
        let mut types: HashMap<String, Bound> = HashMap::default();
        let shared = vals.clone();
        if let Some(pl) = b.child(dt, ParamList) {
            let args: Vec<NodeRef> = match b.child(pl, ArgList) {
                Some(al) => b.children(al).into_iter().filter(|a| b.kind(*a) == Arg).collect(),
                None => b.children(pl),
            };
            let order = self.param_order(child);
            for (k, a) in args.iter().enumerate() {
                let (name, e) = if b.kind(*a) == Arg {
                    let own = b.own_tokens(*a);
                    let e = b.children(*a).into_iter().find(|x| b.kind(*x) != Attribute);
                    if own.first() == Some(&".") {
                        // An override names a parameter the module has.
                        if let Some(nm) = own.get(1).map(|s| s.strip_prefix('\\').unwrap_or(s)) {
                            if self.uninst == 0 && !order.iter().any(|(n, _)| n == nm) && self.checked.insert(*a) {
                                self.diags.push(crate::names::Diag {
                                    tree: a.tree,
                                    node: a.node,
                                    message: format!("parameter '{nm}' does not exist in '{def}'"),
                                });
                            }
                        }
                        (own.get(1).map(|s| s.to_string()), e)
                    } else {
                        (order.get(k).map(|o| o.0.clone()), e)
                    }
                } else {
                    (order.get(k).map(|o| o.0.clone()), Some(*a))
                };
                let (Some(name), Some(e)) = (name, e) else { continue };
                let is_type = order.iter().any(|(n, t)| *t && *n == name);
                if b.kind(e) == DataType || is_type {
                    if is_type
                        && matches!(
                            b.kind(e),
                            Literal
                                | BinaryExpr
                                | PrefixExpr
                                | PostfixExpr
                                | CondExpr
                                | ConcatExpr
                                | AssignPattern
                                | CallExpr
                        )
                    {
                        if self.checked.insert(e) {
                            self.diags.push(crate::names::Diag {
                                tree: e.tree,
                                node: e.node,
                                message: format!("argument for type parameter '{name}' must be a data type"),
                            });
                        }
                        continue;
                    }
                    types.insert(name, Bound { node: e, scope, env: self.env(), vals: Some(shared.clone()) });
                    continue;
                }
                let val = self.eval(e, scope, vals);
                over.insert(
                    name,
                    Over {
                        val,
                        node: e,
                        scope,
                        vals: shared.clone(),
                        env: self.env(),
                        cli_raw: None,
                        cli_indices: Vec::new(),
                    },
                );
            }
        }
        for inst in b.children(c) {
            if b.kind(inst) != Instance {
                continue;
            }
            let Some((name, _)) = b.name_of(inst) else { continue };
            let dims: Vec<NodeRef> = b.children(inst).into_iter().filter(|k| b.kind(*k) == Dim).collect();
            let mut entries: Vec<(String, u32)> = vec![(name.clone(), 0)];
            for dim in dims {
                let Some((l, r)) = ({
                    let _inst = b.replace_inst(vals.clone());
                    b.dim_range(dim, scope, &self.env())
                }) else {
                    return;
                };
                if l.abs_diff(r) > MAX_ITER as u128 {
                    if self.checked.insert(dim) {
                        self.diags.push(crate::names::Diag {
                            tree: dim.tree,
                            node: dim.node,
                            message: format!("instance array '{name}' exceeds maximum size"),
                        });
                    }
                    return;
                }
                let dim_len = (l.abs_diff(r) + 1) as u32;
                let idx: Vec<i128> = if l >= r { (r..=l).collect() } else { (l..=r).collect() };
                entries = entries
                    .iter()
                    .flat_map(|(n, prev_pos)| {
                        idx.iter().map(move |&i| {
                            // IEEE §23.3.3.5: rightmost index `r` gets LSB slice (pos_from_right = 0).
                            let pos_in_dim = if l >= r { (i - r) as u32 } else { (r - i) as u32 };
                            (format!("{n}[{i}]"), prev_pos * dim_len + pos_in_dim)
                        })
                    })
                    .collect();
            }
            let array_len = entries.len();
            let port_conns = self.extract_port_conns(inst, vals);
            let loc = self.loc_of(inst);
            let cur_gen = self.cur_gen_prefix();
            for (n, pos_from_right) in entries {
                if self.bound > 0 {
                    if let Some(&pid) = self.design_stack.last() {
                        let pinst = &self.design.instances[pid.0 as usize];
                        let dup = pinst.sym_by_rel.contains_key(&n)
                            || pinst.children.iter().any(|&cid| self.design.instances[cid.0 as usize].rel_path == n);
                        if dup && self.checked.insert(inst) {
                            self.diags.push(crate::names::Diag {
                                tree: inst.tree,
                                node: inst.node,
                                message: format!("redefinition of '{n}' via bind in '{path}'"),
                            });
                            continue;
                        }
                    }
                }
                let env = Rc::new(types.clone());
                let child_path = format!("{path}.{n}");
                let (actual_def, resolved_def, child_liblist) =
                    self.resolve_configured_def(path, &child_path, &def_lookup);
                self.out.push(format!("{path} instance {n} : {actual_def}"));
                let mut over = over.clone();
                let mut pend = Vec::new();
                for (segs, v) in self.defparams.last().into_iter().flatten() {
                    let matched_rest = if segs.first() == Some(&n) {
                        Some(&segs[1..])
                    } else if !cur_gen.is_empty() {
                        let gen_segs: Vec<&str> = cur_gen.split('.').collect();
                        if segs.len() > gen_segs.len()
                            && segs.iter().zip(&gen_segs).all(|(a, b)| a == b)
                            && segs.get(gen_segs.len()) == Some(&n)
                        {
                            Some(&segs[gen_segs.len() + 1..])
                        } else {
                            None
                        }
                    } else {
                        None
                    };
                    if let Some(after) = matched_rest {
                        match after {
                            [p] => {
                                let mut next = v.clone();
                                if let Some(prev) = over.remove(p) {
                                    next.cli_indices.extend(prev.cli_indices);
                                }
                                over.insert(p.clone(), next);
                            }
                            rest if !rest.is_empty() => pend.push((rest.to_vec(), v.clone())),
                            _ => {}
                        }
                    }
                }
                if let Some(ll) = child_liblist.as_ref() {
                    self.liblist_stack.push(ll.clone());
                }
                self.instance_with_def(
                    InstSpec {
                        def: &actual_def,
                        leaf_name: &n,
                        path: &child_path,
                        over: &over,
                        port_conns: port_conns.clone(),
                        loc,
                        depth: depth + 1,
                    },
                    resolved_def,
                    pend,
                    env,
                );
                if child_liblist.is_some() {
                    self.liblist_stack.pop();
                }
                self.check_port_names(inst, &actual_def, &child_path, &port_conns);
                let arr_meta = (array_len > 1).then_some((pos_from_right, array_len));
                self.validate_port_connections(inst, &child_path, &port_conns, arr_meta);
            }
        }
    }

    pub(super) fn instantiate_blackbox_stub(
        &mut self,
        c: NodeRef,
        dt: NodeRef,
        def: &str,
        path: &str,
        scope: usize,
        vals: &Vals,
    ) {
        let b = self.b;
        for inst in b.children(c) {
            if b.kind(inst) != Instance {
                continue;
            }
            let Some((name, _)) = b.name_of(inst) else { continue };
            let dims: Vec<NodeRef> = b.children(inst).into_iter().filter(|k| b.kind(*k) == Dim).collect();
            let mut names = vec![name.clone()];
            for dim in dims {
                let Some((l, r)) = ({
                    let _inst = b.replace_inst(vals.clone());
                    b.dim_range(dim, scope, &self.env())
                }) else {
                    return;
                };
                if l.abs_diff(r) > MAX_ITER as u128 {
                    if self.checked.insert(dim) {
                        self.diags.push(crate::names::Diag {
                            tree: dim.tree,
                            node: dim.node,
                            message: format!("instance array '{name}' exceeds maximum size"),
                        });
                    }
                    return;
                }
                let idx: Vec<i128> = if l >= r { (r..=l).collect() } else { (l..=r).collect() };
                names = names.iter().flat_map(|n| idx.iter().map(move |i| format!("{n}[{i}]"))).collect();
            }
            let port_conns = self.extract_port_conns(inst, vals);
            let loc = self.loc_of(inst);
            for n in names {
                let child_path = format!("{path}.{n}");
                let actual_def = self.resolve_configured_instance(&child_path, def);
                self.out.push(format!("{path} instance {n} : {actual_def}"));
                if self.uninst == 0 {
                    let parent = self.design_stack.last().copied();
                    let rel_path = match parent {
                        Some(pid) => {
                            let ppath = &self.design.instances[pid.0 as usize].path;
                            child_path.strip_prefix(&format!("{ppath}.")).unwrap_or(&n).to_string()
                        }
                        None => n.clone(),
                    };
                    let inst_id = InstanceId(self.design.instances.len() as u32);
                    self.design.instances.push(DesignInstance {
                        id: inst_id,
                        parent,
                        name: n.clone(),
                        rel_path,
                        path: child_path.clone(),
                        definition: actual_def,
                        library: "work".to_string(),
                        is_cell: false,
                        is_interface: false,
                        is_checker: false,
                        is_bound: self.bound > 0,
                        is_blackbox_stub: true,
                        checker_events: Vec::new(),
                        checker_untyped: Vec::new(),
                        def_node: (c.tree, dt.node),
                        timescale: None,
                        params: Vec::new(),
                        type_params: Vec::new(),
                        typedefs: Vec::new(),
                        typedef_bounds: Vec::new(),
                        array_meta: None,
                        imports: Vec::new(),
                        ports: Vec::new(),
                        port_conns: port_conns.clone(),
                        symbols: Vec::new(),
                        enum_consts: Vec::new(),
                        modports: Vec::new(),
                        items: Vec::new(),
                        subroutines: Vec::new(),
                        children: Vec::new(),
                        net_strengths: HashMap::default(),
                        charge_strengths: HashMap::default(),
                        gate_insts: Vec::new(),
                        net_aliases: Vec::new(),
                        specify_blocks: Vec::new(),
                        loc,
                        sym_by_rel: HashMap::default(),
                    });
                    self.design.inst_by_path.insert(child_path, inst_id);
                    match parent {
                        Some(pid) => self.design.instances[pid.0 as usize].children.push(inst_id),
                        None => self.design.tops.push(inst_id),
                    }
                }
            }
        }
    }

    /// A named connection (`.p(x)`, `.p`) names a port the module has.
    pub(super) fn check_port_names(&mut self, inst_node: NodeRef, def: &str, child_path: &str, conns: &[PortConn]) {
        if self.uninst > 0 {
            return;
        }
        let Some(&cid) = self.design.inst_by_path.get(child_path) else { return };
        let ports: HashSet<&str> = self.design.instances[cid.0 as usize]
            .ports
            .iter()
            .map(|sid| self.design.symbols[sid.0 as usize].name.as_str())
            .collect();
        let b = self.b;
        let Some(al) = b.child(inst_node, ArgList) else { return };
        let args: Vec<NodeRef> = b.children(al).into_iter().filter(|a| b.kind(*a) == Arg).collect();
        let mut found = Vec::new();
        for c in conns {
            let (Some(name), Some(&arg)) = (&c.port_name, args.get(c.arg_index)) else { continue };
            if !ports.contains(name.as_str()) && self.checked.insert(arg) {
                found.push((arg, format!("port '{name}' does not exist in '{def}'")));
            }
        }
        for (arg, message) in found {
            self.diags.push(crate::names::Diag { tree: arg.tree, node: arg.node, message });
        }
    }

    /// Validates IEEE 1800-2023 §23.3 port connection rules (`inout` collapsing, `ref` aliasing,
    /// `.name`/`.*` implicit bindings, and §23.3.3.5 instance-array port slicing/fanout) and
    /// records [`PortBinding`] metadata on [`ElaboratedDesign::port_bindings`].
    pub(super) fn validate_port_connections(
        &mut self,
        inst_node: NodeRef,
        child_path: &str,
        conns: &[PortConn],
        array_meta: Option<(u32, usize)>,
    ) {
        if self.uninst > 0 {
            return;
        }
        let Some(&cid) = self.design.inst_by_path.get(child_path) else { return };
        self.design.instances[cid.0 as usize].array_meta = array_meta;
        let Some(pid) = self.design.instances[cid.0 as usize].parent else { return };
        let child_ports: Vec<SymbolId> = self.design.instances[cid.0 as usize].ports.clone();
        if child_ports.is_empty() {
            return;
        }
        let b = self.b;
        let args: Vec<NodeRef> = b
            .child(inst_node, ArgList)
            .map(|al| b.children(al).into_iter().filter(|a| b.kind(*a) == Arg).collect())
            .unwrap_or_default();
        let mut bindings = Vec::with_capacity(child_ports.len());
        let mut new_diags: Vec<(NodeRef, String)> = Vec::new();
        for (port_idx, port_sid) in child_ports.into_iter().enumerate() {
            let psym = &self.design.symbols[port_sid.0 as usize];
            let SymbolKind::Port { dir, .. } = psym.kind else { continue };
            let port_name = psym.name.clone();
            let port_ty = psym.ty.clone();
            let conn_opt = conns
                .iter()
                .find(|c| c.port_name.as_deref() == Some(port_name.as_str()))
                .or_else(|| conns.iter().find(|c| c.port_name.is_none() && !c.wildcard && c.arg_index == port_idx))
                .or_else(|| conns.iter().find(|c| c.wildcard));
            let Some(conn) = conn_opt else { continue };
            let diag_node = args.get(conn.arg_index).copied().unwrap_or(inst_node);
            let is_implicit = conn.implicit_named || conn.wildcard;
            let parent_inst = &self.design.instances[pid.0 as usize];
            let mut parent_sym: Option<SymbolId> = None;
            let mut expr_node: Option<NodeRef> = None;
            if is_implicit {
                parent_sym = parent_inst.resolve_lexical(&conn.scope_prefix, &port_name);
                if conn.implicit_named && parent_sym.is_none() {
                    // Check if it is an interface instance in parent before diagnosing.
                    let is_iface_child = parent_inst.children.iter().any(|&ch| {
                        let ch_i = &self.design.instances[ch.0 as usize];
                        ch_i.is_interface && (ch_i.name == port_name || ch_i.rel_path == port_name)
                    });
                    if !is_iface_child && self.checked.insert(diag_node) {
                        new_diags.push((
                            diag_node,
                            format!("undeclared identifier '{port_name}' in implicit port connection"),
                        ));
                    }
                }
            } else if let Some((tr, nd)) = conn.expr {
                let nr = NodeRef { tree: tr, node: nd };
                expr_node = Some(nr);
                if b.kind(nr) == NameExpr {
                    let raw = b.tree(nr).bare_text(nr.node);
                    let clean = raw.trim().strip_prefix('\\').unwrap_or(raw.trim());
                    parent_sym = parent_inst.resolve_lexical(&conn.scope_prefix, clean);
                }
            }
            let is_non_lvalue_expr = expr_node.is_some_and(|nr| {
                matches!(
                    b.kind(nr),
                    Literal | BinaryExpr | PrefixExpr | PostfixExpr | CondExpr | CallExpr | AssignPattern
                )
            });
            let mut is_collapsed_inout = false;
            let mut is_ref_alias = false;
            match dir {
                PortDir::Inout => {
                    if is_non_lvalue_expr {
                        if self.checked.insert(diag_node) {
                            new_diags.push((
                                diag_node,
                                format!("inout port '{port_name}' cannot be connected to a non-lvalue expression"),
                            ));
                        }
                    } else if let Some(psid) = parent_sym {
                        let p = &self.design.symbols[psid.0 as usize];
                        let p_is_net = matches!(p.kind, SymbolKind::Net { .. } | SymbolKind::Port { is_net: true, .. });
                        if p_is_net {
                            is_collapsed_inout = true;
                        } else if matches!(
                            p.kind,
                            SymbolKind::Var | SymbolKind::Port { is_net: false, dir: PortDir::Input | PortDir::Output }
                        ) && p.ty.is_packed()
                            && self.checked.insert(diag_node)
                        {
                            new_diags.push((
                                diag_node,
                                format!("inout port '{port_name}' must connect to a net, not variable '{}'", p.name),
                            ));
                        }
                    }
                }
                PortDir::Ref => {
                    if is_non_lvalue_expr {
                        if self.checked.insert(diag_node) {
                            new_diags.push((
                                diag_node,
                                format!("ref port '{port_name}' must connect to a variable, not an expression"),
                            ));
                        }
                    } else if let Some(psid) = parent_sym {
                        let p = &self.design.symbols[psid.0 as usize];
                        let p_is_net = matches!(p.kind, SymbolKind::Net { .. } | SymbolKind::Port { is_net: true, .. });
                        if p_is_net {
                            if self.checked.insert(diag_node) {
                                new_diags.push((
                                    diag_node,
                                    format!("ref port '{port_name}' cannot connect to net '{}'", p.name),
                                ));
                            }
                        } else {
                            is_ref_alias = true;
                            if array_meta.is_none() {
                                if let (Some((pw, ps, _)), Some((aw, a_s, _))) =
                                    (port_ty.integral_shape(), p.ty.integral_shape())
                                {
                                    if (pw != aw || ps != a_s) && self.checked.insert(diag_node) {
                                        new_diags.push((
                                            diag_node,
                                            format!(
                                                "ref port '{port_name}' requires an equivalent data type to actual '{}'",
                                                p.name
                                            ),
                                        ));
                                    }
                                }
                            }
                        }
                    }
                }
                _ => {}
            }
            let mut array_slice = None;
            if let (Some((pos_from_right, array_len)), Some(psid)) = (array_meta, parent_sym) {
                let p = &self.design.symbols[psid.0 as usize];
                let elem_index = array_len.saturating_sub(1).saturating_sub(pos_from_right as usize);
                if let RtlType::UnpackedArray { dims, .. } = &p.ty {
                    let port_udims = match &port_ty {
                        RtlType::UnpackedArray { dims: pdims, .. } => pdims.as_slice(),
                        _ => &[],
                    };
                    if dims.len() == port_udims.len() + 1
                        && dims.first().is_some_and(|&(l, r)| (l.abs_diff(r) + 1) as usize == array_len)
                        && dims[1..]
                            .iter()
                            .zip(port_udims.iter())
                            .all(|(&(al, ar), &(pl, pr))| al.abs_diff(ar) == pl.abs_diff(pr))
                    {
                        array_slice = Some(ArrayPortSlice {
                            elem_index,
                            array_len,
                            mode: ArrayPortMode::UnpackedElement { index: elem_index },
                        });
                    } else if dims.len() == port_udims.len()
                        && dims
                            .iter()
                            .zip(port_udims.iter())
                            .all(|(&(al, ar), &(pl, pr))| al.abs_diff(ar) == pl.abs_diff(pr))
                    {
                        array_slice = Some(ArrayPortSlice { elem_index, array_len, mode: ArrayPortMode::ScalarFanout });
                    } else if self.checked.insert(diag_node) {
                        new_diags.push((
                            diag_node,
                            format!(
                                "unpacked array connection '{}' is incompatible with port '{port_name}' on {array_len}-element instance array",
                                p.name
                            ),
                        ));
                    }
                } else if matches!(p.ty, RtlType::UnpackedStruct { .. } | RtlType::TaggedUnion { packed: false, .. }) {
                    if matches!(
                        (&p.ty, &port_ty),
                        (RtlType::UnpackedStruct { .. }, RtlType::UnpackedStruct { .. })
                            | (RtlType::TaggedUnion { packed: false, .. }, RtlType::TaggedUnion { packed: false, .. })
                    ) {
                        array_slice = Some(ArrayPortSlice { elem_index, array_len, mode: ArrayPortMode::ScalarFanout });
                    } else if self.checked.insert(diag_node) {
                        new_diags.push((
                            diag_node,
                            format!(
                                "unpacked aggregate connection '{}' is incompatible with port '{port_name}' on {array_len}-element instance array",
                                p.name
                            ),
                        ));
                    }
                } else if let (Some(pw), Some(aw)) = (port_ty.bit_width(), p.ty.bit_width()) {
                    if pw > 0 && aw > 0 {
                        if aw == pw {
                            array_slice =
                                Some(ArrayPortSlice { elem_index, array_len, mode: ArrayPortMode::ScalarFanout });
                        } else if aw == (array_len as u32).saturating_mul(pw) {
                            array_slice = Some(ArrayPortSlice {
                                elem_index,
                                array_len,
                                mode: ArrayPortMode::Slice { lsb: pos_from_right * pw, width: pw },
                            });
                        } else if self.checked.insert(diag_node) {
                            new_diags.push((
                                diag_node,
                                format!(
                                    "port '{port_name}' width ({pw}) is incompatible with connection width ({aw}) on {array_len}-element instance array"
                                ),
                            ));
                        }
                    }
                } else if !matches!(port_ty, RtlType::Interface { .. })
                    && !matches!(p.ty, RtlType::Interface { .. })
                    && self.checked.insert(diag_node)
                {
                    new_diags.push((
                        diag_node,
                        format!(
                            "port '{port_name}' type is incompatible with connection '{}' on {array_len}-element instance array",
                            p.name
                        ),
                    ));
                }
            }
            bindings.push(PortBinding {
                child_port: port_sid,
                parent_sym,
                dir,
                is_collapsed_inout,
                is_ref_alias,
                is_implicit,
                array_slice,
            });
        }
        if !bindings.is_empty() {
            self.design.port_bindings.insert(cid, bindings);
        }
        for (node, message) in new_diags {
            self.diags.push(crate::names::Diag { tree: node.tree, node: node.node, message });
        }
    }
}
