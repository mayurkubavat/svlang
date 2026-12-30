//! IEEE 1800-2023 Clause 17 `checker ... endchecker` resolution, port binding,
//! and static/procedural instantiation.
//!
//! # Responsibilities
//!
//! - Resolving `checker` declarations across lexical and imported package scopes.
//! - Elaborating static and procedural checker instantiations, binding `event`,
//!   `untyped`, `sequence`, and `property` formal ports, and resolving
//!   `$inferred_clock` / `$inferred_disable` defaults from the enclosing context.

use super::*;

impl<'b, 't> Elab<'b, 't> {
    pub(super) fn resolve_checker(&self, def_lookup: &str, scope: usize) -> Option<(String, NodeRef, usize)> {
        if let Some(d) = self.checkers.get(def_lookup) {
            return Some((def_lookup.to_string(), d.decl, d.scope));
        }
        if !def_lookup.contains("::") {
            let mut cur = Some(scope);
            while let Some(sc) = cur {
                for (pkg, item) in &self.b.scopes[sc].imports {
                    if item.as_deref() == Some(def_lookup) || item.is_none() {
                        let key = format!("{pkg}::{def_lookup}");
                        if let Some(d) = self.checkers.get(&key) {
                            return Some((key, d.decl, d.scope));
                        }
                    }
                }
                cur = self.b.scopes[sc].parent;
            }
        }
        None
    }

    pub(super) fn elaborate_procedural_checkers(
        &mut self,
        proc_node: NodeRef,
        path: &str,
        scope: usize,
        vals: &Vals,
        depth: usize,
    ) {
        if self.uninst > 0 {
            return;
        }
        let t = &self.b.trees[proc_node.tree];
        // Find outermost procedural clock (`always_ff @(posedge clk) ...`) if present.
        let mut proc_tc: Option<(usize, NodeId)> = None;
        for ch in t.children(proc_node.node) {
            if t.kind(ch) == TimedStmt {
                if let Some(tc) = t.child(ch, TimingControl) {
                    proc_tc = Some((proc_node.tree, tc));
                }
            }
        }
        let saved_tc = self.proc_clock_ctx;
        if proc_tc.is_some() {
            self.proc_clock_ctx = proc_tc;
        }
        let mut stack: Vec<NodeId> = t.children(proc_node.node).collect();
        stack.reverse();
        while let Some(n) = stack.pop() {
            if t.kind(n) == Instantiation {
                let ir = NodeRef { tree: proc_node.tree, node: n };
                if let Some(dt) = self.b.child(ir, DataType) {
                    let def_lookup: String = self.b.toks_of(dt).into_iter().take_while(|&tk| tk != "#").collect();
                    if let Some((chk_key, chk_decl, chk_scope)) = self.resolve_checker(&def_lookup, scope) {
                        self.instantiate_checker(
                            ir,
                            CheckerTarget {
                                key: &chk_key,
                                decl: chk_decl,
                                scope: chk_scope,
                                path,
                                parent_scope: scope,
                                depth,
                            },
                            vals,
                        );
                    }
                }
                continue;
            }
            let mut kids: Vec<NodeId> = t.children(n).collect();
            kids.reverse();
            stack.extend(kids);
        }
        self.proc_clock_ctx = saved_tc;
    }

    /// Elaborates one or more instances (expanding instance arrays) of a resolved `checker`.
    pub(super) fn instantiate_checker(&mut self, c: NodeRef, target: CheckerTarget<'_>, vals: &Vals) {
        let CheckerTarget { key: chk_key, decl: chk_decl, scope: chk_scope, path, parent_scope: scope, depth } = target;
        if depth > MAX_DEPTH {
            if self.checked.insert(chk_decl) {
                self.diags.push(crate::names::Diag {
                    tree: chk_decl.tree,
                    node: chk_decl.node,
                    message: format!("maximum checker elaboration depth ({MAX_DEPTH}) exceeded in '{chk_key}'"),
                });
            }
            return;
        }
        let b = self.b;
        let def_short = chk_key.rsplit("::").next().unwrap_or(chk_key);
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
                self.checker_instance_body(
                    CheckerTarget {
                        key: def_short,
                        decl: chk_decl,
                        scope: chk_scope,
                        path: &child_path,
                        parent_scope: scope,
                        depth: depth + 1,
                    },
                    &n,
                    port_conns.clone(),
                    loc,
                );
                self.check_port_names(inst, def_short, &child_path, &port_conns);
            }
        }
    }

    /// Elaborates the body of a single `checker` instance and binds its ports.
    fn checker_instance_body(
        &mut self,
        target: CheckerTarget<'_>,
        leaf_name: &str,
        port_conns: Vec<PortConn>,
        loc: crate::Loc,
    ) {
        let CheckerTarget { key: def, decl, scope, path, depth, .. } = target;
        self.reached.insert(decl);
        let parent = self.design_stack.last().copied();
        let rel_path = match parent {
            Some(pid) => {
                let ppath = &self.design.instances[pid.0 as usize].path;
                path.strip_prefix(&format!("{ppath}.")).unwrap_or(leaf_name).to_string()
            }
            None => leaf_name.to_string(),
        };
        let mut chk_imports = Vec::new();
        {
            let dt = &self.b.trees[decl.tree];
            if let Some((first, _)) = dt.token_bounds(decl.node) {
                for p in dt.children(dt.root).filter(|&c| dt.kind(c) == PackageDecl) {
                    if dt.token_bounds(p).is_some_and(|(lo, hi)| lo <= first && first <= hi) {
                        if let Some(nm) = dt.child(p, Name) {
                            chk_imports.push((String::new(), dt.bare_text(nm).trim().to_string(), None));
                        }
                    }
                }
            }
        }
        let inst_id = InstanceId(self.design.instances.len() as u32);
        let timescale = self.resolve_design_timescale(decl);
        self.design.instances.push(DesignInstance {
            id: inst_id,
            parent,
            name: leaf_name.to_string(),
            rel_path,
            path: path.to_string(),
            definition: def.to_string(),
            library: self.b.trees[decl.tree].library_name.clone().unwrap_or_else(|| "work".to_string()),
            is_cell: self.b.trees[decl.tree].is_in_celldefine(decl.node),
            is_interface: false,
            is_checker: true,
            is_bound: self.bound > 0,
            is_blackbox_stub: false,
            checker_events: Vec::new(),
            checker_untyped: Vec::new(),
            def_node: (decl.tree, decl.node),
            timescale,
            params: Vec::new(),
            type_params: Vec::new(),
            typedefs: Vec::new(),
            typedef_bounds: Vec::new(),
            array_meta: None,
            imports: chk_imports,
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
        self.design.inst_by_path.insert(path.to_string(), inst_id);
        match parent {
            Some(pid) => self.design.instances[pid.0 as usize].children.push(inst_id),
            None => self.design.tops.push(inst_id),
        }
        self.design_stack.push(inst_id);
        self.gen_stack.push(String::new());
        let _sig_guard = self.b.push_sig_scope();
        self.non_ansi_stack.push(NonAnsiPorts::default());

        let mut vals = Vals::default();
        if let Some(pid) = parent {
            self.collect_checker_ports(decl, scope, &vals, pid, inst_id, &port_conns);
        }
        let body: Vec<NodeRef> = self.b.children(decl);
        let empty_over = Overrides::default();
        let saved_out = std::mem::take(&mut self.out);
        let body_ctx = WalkScope { path, scope, over: &empty_over, body_params: false, depth };
        self.items(&body, body_ctx, &mut vals);
        self.out = saved_out;
        self.check_selects(decl, scope, &vals);
        self.check_variable_drivers();

        self.non_ansi_stack.pop();
        self.gen_stack.pop();
        self.design_stack.pop();
    }

    fn find_parent_inferred_clock(&self, parent_id: InstanceId) -> Option<(usize, NodeId, bool)> {
        if let Some((tr, tc)) = self.proc_clock_ctx {
            return Some((tr, tc, true));
        }
        let pinst = &self.design.instances[parent_id.0 as usize];
        for item in &pinst.items {
            if item.kind == ElabItemKind::ClockingDecl {
                let t = &self.b.trees[item.tree];
                let own: Vec<&str> = t
                    .node(item.node)
                    .children
                    .iter()
                    .filter_map(|c| match *c {
                        sv_syntax::Child::Token(i) => Some(&*t.tokens[i as usize].text),
                        _ => None,
                    })
                    .collect();
                if own.contains(&"default") {
                    if let Some(tc) = t.child(item.node, TimingControl) {
                        return Some((item.tree, tc, true));
                    }
                }
            }
        }
        None
    }

    fn find_parent_inferred_disable(&self, parent_id: InstanceId) -> Option<(usize, NodeId)> {
        let pinst = &self.design.instances[parent_id.0 as usize];
        for item in &pinst.items {
            if item.kind == ElabItemKind::DefaultDisable {
                let t = &self.b.trees[item.tree];
                if let Some(e) = t.children(item.node).find(|&c| t.kind(c) != Attribute) {
                    return Some((item.tree, e));
                }
            }
        }
        None
    }

    fn collect_checker_ports(
        &mut self,
        decl: NodeRef,
        scope: usize,
        vals: &Vals,
        parent_id: InstanceId,
        inst_id: InstanceId,
        conns: &[PortConn],
    ) {
        let b = self.b;
        let Some(pl) = b.child(decl, Header).and_then(|h| b.child(h, PortList)) else { return };
        let ports: Vec<NodeRef> = b.children(pl).into_iter().filter(|p| b.kind(*p) == Port).collect();
        let env = self.env();
        let mut dir = PortDir::Input;
        let mut cur_dt: Option<NodeRef> = None;
        let mut cur_special: Option<&str> = None; // "event" | "untyped" | "sequence" | "property"
        for (port_idx, p) in ports.into_iter().enumerate() {
            self.record_enums_in(p, scope, vals, None);
            let own = b.own_tokens(p);
            let dt = b.child(p, DataType);
            let Some(d) = b.child(p, Declarator) else { continue };
            let Some((pname, _)) = b.name_of(d) else { continue };

            let new_dir = own.iter().find_map(|&t| parse_port_dir(t));
            let special_kw =
                own.iter().copied().find(|&t| matches!(t, "untyped" | "sequence" | "property" | "event")).or_else(
                    || {
                        dt.and_then(|dn| b.own_tokens(dn).first().copied())
                            .filter(|&t| matches!(t, "untyped" | "sequence" | "property" | "event"))
                    },
                );
            let bare_untyped =
                new_dir.is_none() && dt.is_none() && special_kw.is_none() && cur_dt.is_none() && cur_special.is_none();
            if new_dir.is_some() || dt.is_some() || special_kw.is_some() {
                if let Some(nd) = new_dir {
                    dir = nd;
                }
                cur_dt = dt;
                cur_special = special_kw;
            } else if bare_untyped {
                cur_special = Some("untyped");
            }

            let init = b.children(d).into_iter().find(|c| !matches!(b.kind(*c), Name | Dim));
            let conn_opt = conns
                .iter()
                .find(|c| c.port_name.as_deref() == Some(pname.as_str()))
                .or_else(|| conns.iter().find(|c| c.port_name.is_none() && !c.wildcard && c.arg_index == port_idx))
                .or_else(|| conns.iter().find(|c| c.wildcard))
                .cloned();
            let call_scope_prefix = conn_opt.as_ref().map(|c| c.scope_prefix.clone()).unwrap_or_default();
            let call_gen_consts = conn_opt.as_ref().map(|c| c.gen_consts.clone()).unwrap_or_default();

            if cur_special == Some("event") {
                if let Some(sid) = self.add_symbol(SymbolSpec {
                    raw_name: &pname,
                    gen_prefix: "",
                    kind: SymbolKind::Port { dir: PortDir::Input, is_net: false },
                    ty: RtlType::Event,
                    packed_bounds: None,
                    decl: d,
                    init_node: init,
                    cval: None,
                }) {
                    self.design.instances[inst_id.0 as usize].ports.push(sid);
                }
                let ev_target = if let Some(conn) = &conn_opt {
                    if let Some((tr, nd)) = conn.expr {
                        let txt = b.trees[tr].bare_text(nd);
                        if txt.trim() == "$inferred_clock" {
                            self.find_parent_inferred_clock(parent_id).map(|(itr, ind, itc)| CheckerEventBinding {
                                parent_inst: parent_id,
                                scope_prefix: call_scope_prefix.clone(),
                                gen_consts: call_gen_consts.clone(),
                                tree: itr,
                                node: ind,
                                is_timing_control: itc,
                            })
                        } else {
                            Some(CheckerEventBinding {
                                parent_inst: parent_id,
                                scope_prefix: call_scope_prefix.clone(),
                                gen_consts: call_gen_consts.clone(),
                                tree: tr,
                                node: nd,
                                is_timing_control: false,
                            })
                        }
                    } else {
                        None
                    }
                } else if let Some(iv) = init {
                    let txt = b.trees[iv.tree].bare_text(iv.node);
                    if txt.trim() == "$inferred_clock" {
                        self.find_parent_inferred_clock(parent_id).map(|(itr, ind, itc)| CheckerEventBinding {
                            parent_inst: parent_id,
                            scope_prefix: call_scope_prefix.clone(),
                            gen_consts: call_gen_consts.clone(),
                            tree: itr,
                            node: ind,
                            is_timing_control: itc,
                        })
                    } else {
                        Some(CheckerEventBinding {
                            parent_inst: inst_id,
                            scope_prefix: String::new(),
                            gen_consts: Vec::new(),
                            tree: iv.tree,
                            node: iv.node,
                            is_timing_control: false,
                        })
                    }
                } else {
                    None
                };
                if let Some(eb) = ev_target {
                    self.design.instances[inst_id.0 as usize].checker_events.push((pname, eb));
                }
                continue;
            }

            if matches!(cur_special, Some("untyped" | "sequence" | "property")) {
                if let Some(sid) = self.add_symbol(SymbolSpec {
                    raw_name: &pname,
                    gen_prefix: "",
                    kind: SymbolKind::Port { dir: PortDir::Input, is_net: false },
                    ty: RtlType::Event,
                    packed_bounds: None,
                    decl: d,
                    init_node: init,
                    cval: None,
                }) {
                    self.design.instances[inst_id.0 as usize].ports.push(sid);
                }
                let actual = if let Some(conn) = &conn_opt {
                    if let Some((tr, nd)) = conn.expr {
                        Some(CheckerUntypedBinding {
                            parent_inst: parent_id,
                            scope_prefix: call_scope_prefix,
                            gen_consts: call_gen_consts,
                            tree: tr,
                            node: nd,
                        })
                    } else if conn.implicit_named || conn.wildcard {
                        Some(CheckerUntypedBinding {
                            parent_inst: parent_id,
                            scope_prefix: call_scope_prefix,
                            gen_consts: call_gen_consts,
                            tree: d.tree,
                            node: b.child(d, Name).unwrap_or(d).node,
                        })
                    } else {
                        init.map(|iv| CheckerUntypedBinding {
                            parent_inst: inst_id,
                            scope_prefix: String::new(),
                            gen_consts: Vec::new(),
                            tree: iv.tree,
                            node: iv.node,
                        })
                    }
                } else {
                    init.map(|iv| CheckerUntypedBinding {
                        parent_inst: inst_id,
                        scope_prefix: String::new(),
                        gen_consts: Vec::new(),
                        tree: iv.tree,
                        node: iv.node,
                    })
                };
                if let Some(ub) = actual {
                    self.design.instances[inst_id.0 as usize].checker_untyped.push((pname, ub));
                }
                continue;
            }

            let (ty, pbounds) = {
                let _inst = b.replace_inst(vals.clone());
                (b.rtl_type(cur_dt, Some(d), scope, &env, 0), b.packed_1d_bounds(cur_dt, scope, &env, 0))
            };
            let mut eff_init = init;
            let mut eff_cval = init.and_then(|iv| self.eval_init(iv, cur_dt, &ty, scope, vals));
            if let Some(iv) = init {
                if b.trees[iv.tree].bare_text(iv.node).trim() == "$inferred_disable" {
                    if let Some((dtr, dnd)) = self.find_parent_inferred_disable(parent_id) {
                        eff_init = Some(NodeRef { tree: dtr, node: dnd });
                        eff_cval = None;
                    } else {
                        eff_init = None;
                        eff_cval = Some(CVal::new(1, false, 0));
                    }
                }
            }
            if let Some(sid) = self.add_symbol(SymbolSpec {
                raw_name: &pname,
                gen_prefix: "",
                kind: SymbolKind::Port { dir, is_net: false },
                ty,
                packed_bounds: pbounds,
                decl: d,
                init_node: eff_init,
                cval: eff_cval,
            }) {
                self.design.instances[inst_id.0 as usize].ports.push(sid);
            }
        }
    }
}
