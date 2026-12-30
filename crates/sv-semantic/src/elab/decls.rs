//! Instance declarations: ANSI/non-ANSI ports, data declarations, value/type
//! parameters, and IEEE 1800-2023 §6.5 whole-variable driver checks.
//!
//! # Responsibilities
//!
//! - Collecting ANSI and non-ANSI header ports and finalizing port symbol kinds.
//! - Recording data declarations, type parameters, and value parameter bindings.
//! - Checking whole-variable single-driver rules across continuous and procedural items.

use super::*;

impl<'b, 't> Elab<'b, 't> {
    /// IEEE 1800 section 6.5: a variable takes one continuous assignment, or procedural
    /// assignments, never both and never two continuous ones. Checked on the elaborated
    /// items of the instance being closed, for assignments to the whole variable (a
    /// select of it is left to the bit-level driver check of netlist lowering).
    pub(super) fn check_variable_drivers(&mut self) {
        let Some(&inst_id) = self.design_stack.last() else { return };
        let b = self.b;
        let inst = &self.design.instances[inst_id.0 as usize];
        // Whole-variable targets: symbol -> (node of the first continuous assignment, any procedural one).
        let mut continuous: HashMap<SymbolId, NodeRef> = HashMap::default();
        let mut procedural: HashMap<SymbolId, NodeRef> = HashMap::default();
        let mut found: Vec<(NodeRef, String)> = Vec::new();
        let is_variable = |sid: SymbolId| {
            let sym = &self.design.symbols[sid.0 as usize];
            matches!(sym.kind, SymbolKind::Var | SymbolKind::Port { is_net: false, .. })
        };
        let target = |assign: NodeRef, prefix: &str| -> Option<(SymbolId, NodeRef)> {
            let lhs = *b.children(assign).first()?;
            if b.kind(lhs) != NameExpr {
                return None;
            }
            let toks = b.toks_of(lhs);
            let [name] = toks.as_slice() else { return None };
            let sid = inst.resolve_lexical(prefix, name.strip_prefix('\\').unwrap_or(name))?;
            is_variable(sid).then_some((sid, lhs))
        };
        for item in &inst.items {
            let root = NodeRef { tree: item.tree, node: item.node };
            match item.kind {
                ElabItemKind::ContinuousAssign => {
                    for a in b.children(root) {
                        if b.kind(a) != BinaryExpr || b.own_tokens(a).first() != Some(&"=") {
                            continue;
                        }
                        let Some((sid, lhs)) = target(a, &item.scope_prefix) else { continue };
                        if continuous.insert(sid, lhs).is_some() {
                            let name = &self.design.symbols[sid.0 as usize].name;
                            found.push((
                                lhs,
                                format!("cannot have multiple continuous assignments to variable '{name}'"),
                            ));
                        }
                    }
                }
                ElabItemKind::ProceduralBlock => {
                    let t = &b.trees[item.tree];
                    let mut nodes = vec![item.node];
                    let mut at = 0;
                    while at < nodes.len() {
                        nodes.extend(t.children(nodes[at]));
                        at += 1;
                    }
                    // A name the block declares itself is its own variable, not the module's.
                    let local: HashSet<String> = nodes
                        .iter()
                        .filter(|&&n| t.kind(n) == Declarator)
                        .filter_map(|&n| t.child(n, Name).map(|nm| t.bare_text(nm).trim().to_string()))
                        .collect();
                    for &n in &nodes {
                        if t.kind(n) != ExprStmt {
                            continue;
                        }
                        let stmt = NodeRef { tree: item.tree, node: n };
                        let Some(a) = b.children(stmt).into_iter().find(|c| b.kind(*c) == BinaryExpr) else { continue };
                        if !matches!(b.own_tokens(a).first(), Some(&"=") | Some(&"<=")) {
                            continue;
                        }
                        let Some((sid, lhs)) = target(a, &item.scope_prefix) else { continue };
                        if !local.contains(&self.design.symbols[sid.0 as usize].name) {
                            procedural.entry(sid).or_insert(lhs);
                        }
                    }
                }
                _ => {}
            }
        }
        for (sid, lhs) in &procedural {
            if continuous.contains_key(sid) {
                let name = &self.design.symbols[sid.0 as usize].name;
                found.push((*lhs, format!("cannot mix continuous and procedural assignments to variable '{name}'")));
            }
        }
        found.sort_by_key(|(n, _)| (n.tree, n.node.0));
        for (n, message) in found {
            if self.checked.insert(n) {
                self.diags.push(crate::names::Diag { tree: n.tree, node: n.node, message });
            }
        }
    }

    pub(super) fn record_type_params(&mut self, p: NodeRef, scope: usize, vals: &Vals) {
        if self.uninst > 0 {
            return;
        }
        let Some(&inst_id) = self.design_stack.last() else { return };
        let b = self.b;
        let env = self.env();
        let _inst = b.replace_inst(vals.clone());
        // `parameter type T = logic` names its one type on the declaration itself;
        // `parameter type T = logic, U = int` has a declarator for each.
        let mut decls: Vec<NodeRef> = b.children(p).into_iter().filter(|d| b.kind(*d) == Declarator).collect();
        if decls.is_empty() {
            decls.push(p);
        }
        for d in decls {
            let Some((name, _)) = b.name_of(d) else { continue };
            let (actual_dt, actual_scope, actual_env) = if let Some(bd) = env.get(&name) {
                (Some((bd.node, bd.scope, bd.env.clone())), bd.scope, bd.env.clone())
            } else if let Some(def_dt) = b.child(d, DataType).or_else(|| b.child(p, DataType)) {
                (Some((def_dt, scope, env.clone())), scope, env.clone())
            } else {
                (None, scope, env.clone())
            };
            let bound_vals = env.get(&name).and_then(|bd| bd.vals.clone());
            let (rty, tp_pbounds) = match &actual_dt {
                Some((dt_node, dt_scope, dt_env)) => {
                    let _bound_inst = b.maybe_replace_inst(bound_vals);
                    let r = b.rtl_data_type(*dt_node, *dt_scope, dt_env, Some(name.clone()), 0);
                    let pb = b.packed_1d_bounds(Some(*dt_node), *dt_scope, dt_env, 0);
                    (r, pb)
                }
                None => {
                    if self.checked.insert(d) {
                        self.diags.push(crate::names::Diag {
                            tree: d.tree,
                            node: d.node,
                            message: format!("type parameter '{name}' has no type assigned"),
                        });
                    }
                    (RtlType::Integral { width: 1, signed: false, four_state: true }, None)
                }
            };
            // IEEE 1800-2023 §6.20.3: enforce type parameter restriction (`type enum/struct/union/class/interface class`).
            let d_own = b.own_tokens(d);
            let p_own = b.own_tokens(p);
            let restr = ["interface", "enum", "struct", "union", "class"].into_iter().find(|k| {
                d_own.contains(k)
                    || (d == p && p_own.contains(k))
                    || (!d_own.iter().any(|x| ["enum", "struct", "union", "class", "interface"].contains(x))
                        && p_own.contains(k))
            });
            if let (Some(rk), Some((dt_node, _, _))) = (restr, &actual_dt) {
                let ts_str = b.ts(*dt_node, actual_scope, &actual_env, true, 0);
                let is_iface_cls = rk == "interface" && (d_own.contains(&"class") || p_own.contains(&"class"));
                let ok = match rk {
                    "enum" => matches!(rty, RtlType::Enum { .. }) || ts_str.starts_with("enum"),
                    "struct" => {
                        matches!(rty, RtlType::PackedStruct { .. } | RtlType::UnpackedStruct { .. })
                            || ts_str.starts_with("struct")
                    }
                    "union" => {
                        matches!(rty, RtlType::PackedUnion { .. } | RtlType::TaggedUnion { .. })
                            || ts_str.starts_with("union")
                    }
                    "interface" if is_iface_cls => {
                        !matches!(
                            rty,
                            RtlType::Integral { .. }
                                | RtlType::Enum { .. }
                                | RtlType::PackedStruct { .. }
                                | RtlType::PackedUnion { .. }
                                | RtlType::TaggedUnion { .. }
                                | RtlType::PackedArray { .. }
                                | RtlType::UnpackedStruct { .. }
                                | RtlType::UnpackedArray { .. }
                        ) && !matches!(
                            ts_str.as_str(),
                            "int"
                                | "integer"
                                | "logic"
                                | "bit"
                                | "reg"
                                | "byte"
                                | "shortint"
                                | "longint"
                                | "string"
                                | "real"
                                | "shortreal"
                                | "realtime"
                                | "time"
                                | "void"
                        )
                    }
                    "class" => {
                        !matches!(
                            rty,
                            RtlType::Integral { .. }
                                | RtlType::Enum { .. }
                                | RtlType::PackedStruct { .. }
                                | RtlType::PackedUnion { .. }
                                | RtlType::TaggedUnion { .. }
                                | RtlType::PackedArray { .. }
                                | RtlType::UnpackedStruct { .. }
                                | RtlType::UnpackedArray { .. }
                        ) && !matches!(
                            ts_str.as_str(),
                            "int"
                                | "integer"
                                | "logic"
                                | "bit"
                                | "reg"
                                | "byte"
                                | "shortint"
                                | "longint"
                                | "string"
                                | "real"
                                | "shortreal"
                                | "realtime"
                                | "time"
                                | "void"
                        )
                    }
                    _ => true,
                };
                if !ok && self.checked.insert(d) {
                    let label = if is_iface_cls { "interface class" } else { rk };
                    self.diags.push(crate::names::Diag {
                        tree: d.tree,
                        node: d.node,
                        message: format!("type parameter '{name}' requires a {label} type"),
                    });
                }
            }
            if let Some(pb) = tp_pbounds {
                self.design.instances[inst_id.0 as usize].typedef_bounds.push((String::new(), name.clone(), pb));
            }
            self.design.instances[inst_id.0 as usize].type_params.push((name, rty));
        }
    }

    pub(super) fn collect_header_ports(&mut self, decl: NodeRef, scope: usize, vals: &Vals) {
        let b = self.b;
        let Some(pl) = b.child(decl, Header).and_then(|h| b.child(h, PortList)) else { return };
        let ports: Vec<NodeRef> = b.children(pl).into_iter().filter(|p| b.kind(*p) == Port).collect();
        if ports.is_empty() {
            return;
        }
        let is_ansi = {
            let p0 = ports[0];
            let kids = b.children(p0);
            let own = b.own_tokens(p0);
            let bare = own.is_empty()
                && kids.len() == 1
                && b.kind(kids[0]) == Declarator
                && b.children(kids[0]).len() == 1
                && b.child(kids[0], Name).is_some();
            let lead = b.toks_of(p0).first().copied();
            !(bare || lead == Some(".") || lead == Some("{"))
        };
        if !is_ansi {
            if let Some(na) = self.non_ansi_stack.last_mut() {
                na.active = true;
                for p in ports {
                    let own = b.own_tokens(p);
                    if own.first() == Some(&".") {
                        if let Some((pname, _)) = b.name_of(p) {
                            na.ordered.push((pname, p));
                        }
                    } else if let Some(d) = b.child(p, Declarator) {
                        if let Some((pname, _)) = b.name_of(d) {
                            na.ordered.push((pname, d));
                        }
                    }
                }
            }
            return;
        }
        let env = self.env();
        let mut dir = PortDir::Inout;
        let mut cur_dt: Option<NodeRef> = None;
        let mut cur_iface: Option<RtlType> = None;
        let mut explicit_net = false;
        let mut cur_net_kw: Option<&str> = None;
        let mut explicit_var = false;
        for p in ports {
            self.record_enums_in(p, scope, vals, None);
            let own = b.own_tokens(p);
            let dt = b.child(p, DataType);
            let Some(d) = b.child(p, Declarator) else { continue };
            let Some((pname, _)) = b.name_of(d) else { continue };
            // Interface port (`interface p`, `bus.master p`, `bus p`, or comma-chained `bus p1, p2`).
            let is_iface_name = |nm: &str| self.defs.get(nm).is_some_and(|x| b.kind(x.decl) == InterfaceDecl);
            if own.first() == Some(&"interface") {
                let mp = (own.get(1) == Some(&".")).then(|| own.get(2).map(|s| s.to_string())).flatten();
                let ty = RtlType::Interface { def: "interface".into(), modport: mp };
                cur_iface = Some(ty.clone());
                cur_dt = None;
                if let Some(sid) = self.add_symbol(SymbolSpec {
                    raw_name: &pname,
                    gen_prefix: "",
                    kind: SymbolKind::Port { dir: PortDir::Inout, is_net: false },
                    ty,
                    packed_bounds: None,
                    decl: d,
                    init_node: None,
                    cval: None,
                }) {
                    if let Some(&inst_id) = self.design_stack.last() {
                        self.design.instances[inst_id.0 as usize].ports.push(sid);
                    }
                }
                continue;
            }
            if dt.is_none() && own.get(1) == Some(&".") && own.first().is_some_and(|n| is_iface_name(n)) {
                let ty = RtlType::Interface { def: own[0].to_string(), modport: own.get(2).map(|s| s.to_string()) };
                cur_iface = Some(ty.clone());
                cur_dt = None;
                if let Some(sid) = self.add_symbol(SymbolSpec {
                    raw_name: &pname,
                    gen_prefix: "",
                    kind: SymbolKind::Port { dir: PortDir::Inout, is_net: false },
                    ty,
                    packed_bounds: None,
                    decl: d,
                    init_node: None,
                    cval: None,
                }) {
                    if let Some(&inst_id) = self.design_stack.last() {
                        self.design.instances[inst_id.0 as usize].ports.push(sid);
                    }
                }
                continue;
            }
            if !own.iter().any(|x| DIR_KEYWORDS.contains(x)) {
                if let Some(dnode) = dt {
                    let dtoks = b.toks_of(dnode);
                    if dtoks.len() == 1 && is_iface_name(dtoks[0]) {
                        let ty = RtlType::Interface { def: dtoks[0].to_string(), modport: None };
                        cur_iface = Some(ty.clone());
                        cur_dt = None;
                        if let Some(sid) = self.add_symbol(SymbolSpec {
                            raw_name: &pname,
                            gen_prefix: "",
                            kind: SymbolKind::Port { dir: PortDir::Inout, is_net: false },
                            ty,
                            packed_bounds: None,
                            decl: d,
                            init_node: None,
                            cval: None,
                        }) {
                            if let Some(&inst_id) = self.design_stack.last() {
                                self.design.instances[inst_id.0 as usize].ports.push(sid);
                            }
                        }
                        continue;
                    }
                }
            }
            let new_dir = own.iter().find_map(|&t| parse_port_dir(t));
            let port_net_kw = own.iter().find(|t| NET_KEYWORDS.contains(t)).copied();
            let has_net = port_net_kw.is_some();
            let has_var = own.contains(&"var");
            if new_dir.is_none() && dt.is_none() && !has_net && !has_var {
                if let Some(ty) = cur_iface.clone() {
                    if let Some(sid) = self.add_symbol(SymbolSpec {
                        raw_name: &pname,
                        gen_prefix: "",
                        kind: SymbolKind::Port { dir: PortDir::Inout, is_net: false },
                        ty,
                        packed_bounds: None,
                        decl: d,
                        init_node: None,
                        cval: None,
                    }) {
                        if let Some(&inst_id) = self.design_stack.last() {
                            self.design.instances[inst_id.0 as usize].ports.push(sid);
                        }
                    }
                    continue;
                }
            }
            if new_dir.is_some() || dt.is_some() || has_net || has_var {
                cur_iface = None;
                if let Some(nd) = new_dir {
                    dir = nd;
                }
                cur_dt = dt;
                explicit_net = has_net;
                cur_net_kw = port_net_kw;
                explicit_var = has_var;
            }
            let (ty, pbounds) = {
                let _inst = b.replace_inst(vals.clone());
                (b.rtl_type(cur_dt, Some(d), scope, &env, 0), b.packed_1d_bounds(cur_dt, scope, &env, 0))
            };
            let explicit_dt = cur_dt
                .and_then(|dn| b.toks_of(dn).first().copied())
                .is_some_and(|f| !matches!(f, "[" | "signed" | "unsigned"));
            let is_user_nettype =
                cur_dt.and_then(|dn| b.own_tokens(dn).last().copied()).is_some_and(|nm| self.nettypes.contains(nm));
            let is_net = explicit_net
                || is_user_nettype
                || !(explicit_var
                    || dir == PortDir::Ref
                    || !ty.is_packed()
                    || !ty.is_four_state()
                    || (dir != PortDir::Inout
                        && matches!(
                            ty,
                            RtlType::PackedStruct { .. }
                                | RtlType::PackedUnion { .. }
                                | RtlType::TaggedUnion { .. }
                                | RtlType::Enum { .. }
                        ))
                    || (dir == PortDir::Output && explicit_dt));
            let init = b.children(d).into_iter().find(|c| !matches!(b.kind(*c), Name | Dim));
            let cval = init.and_then(|iv| self.eval_init(iv, cur_dt, &ty, scope, vals));
            if let Some(sid) = self.add_symbol(SymbolSpec {
                raw_name: &pname,
                gen_prefix: "",
                kind: SymbolKind::Port { dir, is_net },
                ty,
                packed_bounds: pbounds,
                decl: d,
                init_node: init,
                cval,
            }) {
                if let Some(nk) = cur_net_kw {
                    self.design.port_net_types.insert(sid, nk.to_string());
                }
                if let Some(&inst_id) = self.design_stack.last() {
                    self.design.instances[inst_id.0 as usize].ports.push(sid);
                }
            }
        }
    }

    pub(super) fn finalize_non_ansi_ports(&mut self, scope: usize, vals: &Vals) {
        let Some(na) = self.non_ansi_stack.last() else { return };
        if !na.active {
            return;
        }
        let ordered = na.ordered.clone();
        let b = self.b;
        let env = self.env();
        for (pname, port_node) in ordered {
            let entry = self.non_ansi_stack.last().and_then(|s| s.entries.get(&pname));
            let dir = entry.map_or(PortDir::Inout, |e| e.dir);
            let dt = entry.and_then(|e| e.decl_dt.or(e.dir_dt));
            let decl_item = entry.and_then(|e| e.decl_item).unwrap_or(port_node);
            let has_net_kw = entry.is_some_and(|e| e.has_net_kw);
            let net_kw = entry.and_then(|e| e.net_kw.clone());
            let has_var_kw = entry.is_some_and(|e| e.has_var_kw);
            let init = entry.and_then(|e| e.init_node);
            let (ty, pbounds) = {
                let _inst = b.replace_inst(vals.clone());
                (b.rtl_type(dt, Some(decl_item), scope, &env, 0), b.packed_1d_bounds(dt, scope, &env, 0))
            };
            let explicit_dt = dt
                .and_then(|dn| b.toks_of(dn).first().copied())
                .is_some_and(|f| !matches!(f, "[" | "signed" | "unsigned"));
            let is_user_nettype =
                dt.and_then(|dn| b.own_tokens(dn).last().copied()).is_some_and(|nm| self.nettypes.contains(nm));
            let is_net = has_net_kw
                || is_user_nettype
                || !(has_var_kw
                    || dir == PortDir::Ref
                    || !ty.is_packed()
                    || !ty.is_four_state()
                    || (dir != PortDir::Inout && explicit_dt));
            let cval = init.and_then(|iv| self.eval_init(iv, dt, &ty, scope, vals));
            if let Some(sid) = self.add_symbol(SymbolSpec {
                raw_name: &pname,
                gen_prefix: "",
                kind: SymbolKind::Port { dir, is_net },
                ty,
                packed_bounds: pbounds,
                decl: decl_item,
                init_node: init,
                cval,
            }) {
                if let Some(nk) = net_kw {
                    self.design.port_net_types.insert(sid, nk);
                }
                if let Some(&inst_id) = self.design_stack.last() {
                    self.design.instances[inst_id.0 as usize].ports.push(sid);
                }
            }
        }
    }

    pub(super) fn record_data_decl(&mut self, c: NodeRef, scope: usize, vals: &Vals) {
        if self.uninst > 0 {
            return;
        }
        self.record_enums_in(c, scope, vals, None);
        let b = self.b;
        let own = b.own_tokens(c);
        let dt = b.child(c, DataType);
        let gen_prefix = self.cur_gen_prefix();
        let dir_kw = own.first().copied().and_then(parse_port_dir);
        let decl_net_kw = own.iter().find(|t| NET_KEYWORDS.contains(t)).copied();
        let has_net_kw = decl_net_kw.is_some();
        let has_var_kw = own.iter().any(|&t| t == "var" || t == "reg");

        // At module root, merge directional `input`/`output` declarations and matching non-ANSI port
        // redeclarations (`reg [7:0] q;`) into `NonAnsiPorts`.
        if gen_prefix.is_empty() {
            if let Some(na) = self.non_ansi_stack.last_mut().filter(|na| na.active) {
                let mut all_consumed = true;
                for d in b.children(c).into_iter().filter(|d| b.kind(*d) == Declarator) {
                    let Some((name, _)) = b.name_of(d) else { continue };
                    let is_port = dir_kw.is_some() || na.ordered.iter().any(|(pn, _)| pn == &name);
                    if is_port {
                        let e = na
                            .entries
                            .entry(name)
                            .or_insert_with(|| NonAnsiPortEntry { dir: PortDir::Inout, ..NonAnsiPortEntry::default() });
                        if let Some(dk) = dir_kw {
                            e.dir = dk;
                            if dt.is_some() {
                                e.dir_dt = dt;
                            }
                        } else if dt.is_some() {
                            e.decl_dt = dt;
                        }
                        e.decl_item = Some(d);
                        e.has_net_kw |= has_net_kw;
                        if let Some(nk) = decl_net_kw {
                            e.net_kw = Some(nk.to_string());
                        }
                        e.has_var_kw |= has_var_kw;
                        if let Some(iv) = b.children(d).into_iter().find(|k| !matches!(b.kind(*k), Name | Dim)) {
                            e.init_node = Some(iv);
                        }
                    } else {
                        all_consumed = false;
                    }
                }
                if all_consumed {
                    return;
                }
            }
        }

        let env = self.env();
        let net_kw = own.iter().find(|t| NET_KEYWORDS.contains(t)).copied();
        let user_nt = dt.and_then(|dn| b.own_tokens(dn).last().copied()).filter(|nm| self.nettypes.contains(*nm));
        let is_cg_var =
            dt.and_then(|dn| b.own_tokens(dn).last().copied()).is_some_and(|nm| self.covergroups.contains(nm));
        if is_cg_var {
            return;
        }
        let (net_drive_strength, net_charge_strength) = Self::extract_strengths_from_toks(&own);
        for d in b.children(c).into_iter().filter(|d| b.kind(*d) == Declarator) {
            let Some((name, _)) = b.name_of(d) else { continue };
            if gen_prefix.is_empty()
                && self
                    .non_ansi_stack
                    .last()
                    .is_some_and(|na| na.active && na.ordered.iter().any(|(pn, _)| pn == &name))
            {
                continue;
            }
            let (ty, pbounds) = {
                let _inst = b.replace_inst(vals.clone());
                (b.rtl_type(dt, Some(d), scope, &env, 0), b.packed_1d_bounds(dt, scope, &env, 0))
            };
            let init = b.children(d).into_iter().find(|k| !matches!(b.kind(*k), Name | Dim));
            let cval = init.and_then(|iv| self.eval_init(iv, dt, &ty, scope, vals));
            let kind = match (net_kw, user_nt) {
                (Some(nk), _) => SymbolKind::Net { net_type: nk.to_string() },
                (None, Some(unt)) => SymbolKind::Net { net_type: unt.to_string() },
                (None, None) => SymbolKind::Var,
            };
            if let Some(sid) = self.add_symbol(SymbolSpec {
                raw_name: &name,
                gen_prefix: &gen_prefix,
                kind,
                ty,
                packed_bounds: pbounds,
                decl: d,
                init_node: init,
                cval,
            }) {
                if let Some(&inst_id) = self.design_stack.last() {
                    if let Some(ds) = net_drive_strength {
                        self.design.instances[inst_id.0 as usize].net_strengths.insert(sid, ds);
                    }
                    if let Some(cs) = net_charge_strength {
                        self.design.instances[inst_id.0 as usize].charge_strengths.insert(sid, cs);
                    }
                }
            }
        }
    }

    /// The declarators of one parameter declaration.
    /// Evaluates one `parameter`/`localparam` declaration and records its values in `vals`.
    pub(super) fn params(&mut self, p: NodeRef, dt: Option<NodeRef>, ctx: WalkScope<'_>, vals: &mut Vals) {
        let WalkScope { path, scope, over, body_params: overridable, .. } = ctx;
        self.record_enums_in(p, scope, vals, None);
        let b = self.b;
        let empty = self.env();
        let gen_prefix = self.cur_gen_prefix();
        for d in b.children(p) {
            if b.kind(d) != Declarator {
                continue;
            }
            let Some((name, _)) = b.name_of(d) else { continue };
            let (text, val) = {
                let _inst = b.replace_inst(vals.clone());
                let shape = dt.and_then(|t| b.int_shape(t, scope, &empty, 0));
                let two_state_dt = dt.is_some_and(|t| b.two_state(t));
                match over.get(&name).filter(|_| overridable) {
                    Some(o) if o.cli_raw.is_some() => {
                        if self.uninst == 0 {
                            for &ci in &o.cli_indices {
                                self.matched_cli_params.insert(ci);
                            }
                        }
                        let raw = o.cli_raw.as_deref().unwrap_or_default();
                        match eval_cli_expr(raw, shape, two_state_dt) {
                            Some((cv, txt)) => (if self.uninst == 0 { Some(txt) } else { None }, Some(cv)),
                            None => {
                                if self.uninst == 0 {
                                    self.diags.push(crate::names::Diag {
                                        tree: d.tree,
                                        node: d.node,
                                        message: format!("invalid parameter override for '{name}': '{raw}'"),
                                    });
                                }
                                (None, None)
                            }
                        }
                    }
                    Some(o) => match o.val.clone().filter(|_| shape.is_some() || dt.is_none()) {
                        Some(v) => {
                            let v = match shape {
                                Some((w, s)) => {
                                    let _o_inst = b.replace_inst(o.vals.clone());
                                    b.eval_ctx(o.node, w, s, o.scope, &o.env, 0).unwrap_or_else(|| v.cast(w, s))
                                }
                                None => v,
                            };
                            (Some(v.show()), Some(v))
                        }
                        None => {
                            let _o_inst = b.replace_inst(o.vals.clone());
                            let val = dt.and_then(|t| b.eval_typed(o.node, Ty::of(t, scope), o.scope, &o.env, 0));
                            let text = match &val {
                                _ if self.uninst > 0 => None,
                                Some(v) => Some(v.show()),
                                None => b.value_text(dt, o.node, o.scope, &o.env),
                            };
                            (text, val)
                        }
                    },
                    None => {
                        let v = b.children(d).into_iter().find(|c| !matches!(b.kind(*c), Name | Dim));
                        match v {
                            Some(v) => {
                                let text = if self.uninst == 0 { b.value_text(dt, v, scope, &empty) } else { None };
                                let two = two_state_dt;
                                let val = match dt {
                                    Some(t) if b.kind(v) == AssignPattern => {
                                        b.eval_typed(v, Ty::of(t, scope), scope, &empty, 0)
                                    }
                                    _ => b.eval_xz(v, scope, &empty, two).map(|c| match shape {
                                        Some((w, s)) if c.w < w => {
                                            let x =
                                                b.eval_ctx(v, w, s, scope, &empty, 0).unwrap_or_else(|| c.cast(w, s));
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
                                (text, val)
                            }
                            None => (None, None),
                        }
                    }
                }
            };
            if let Some(t) = text {
                if self.uninst == 0 && !path.is_empty() {
                    self.out.push(format!("{path} parameter {name} = {t}"));
                }
            }
            if self.uninst == 0 && !path.is_empty() {
                let (pty, pbounds) = {
                    let _inst = b.replace_inst(vals.clone());
                    let pty = match dt {
                        Some(_) => b.rtl_type(dt, Some(d), scope, &empty, 0),
                        None => match &val {
                            Some(cv) => RtlType::Integral { width: cv.w.max(1), signed: cv.s, four_state: !cv.known() },
                            None => RtlType::Integral { width: 32, signed: true, four_state: false },
                        },
                    };
                    let pbounds = b.packed_1d_bounds(dt, scope, &empty, 0);
                    (pty, pbounds)
                };
                // The declaration's initializer is the parameter's value only where no
                // override replaced it; an override with no folded value leaves none.
                let overridden = overridable && over.get(&name).is_some();
                let init = b
                    .children(d)
                    .into_iter()
                    .find(|c| !matches!(b.kind(*c), Name | Dim))
                    .filter(|_| !overridden || val.is_some());
                self.add_symbol(SymbolSpec {
                    raw_name: &name,
                    gen_prefix: &gen_prefix,
                    kind: SymbolKind::Param { local: !overridable },
                    ty: pty,
                    packed_bounds: pbounds,
                    decl: d,
                    init_node: init,
                    cval: val.clone(),
                });
                if gen_prefix.is_empty() {
                    if let Some(&inst_id) = self.design_stack.last() {
                        self.design.instances[inst_id.0 as usize].params.push((name.clone(), val.clone()));
                    }
                }
            }
            vals.insert(name, val);
        }
    }
}

pub(super) fn parse_port_dir(tok: &str) -> Option<PortDir> {
    match tok {
        "input" => Some(PortDir::Input),
        "output" => Some(PortDir::Output),
        "inout" => Some(PortDir::Inout),
        "ref" => Some(PortDir::Ref),
        _ => None,
    }
}
