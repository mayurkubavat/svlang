//! `bind` directive resolution, `defparam` collection and application, gate/alias
//! recording, constant select checking, and `specify` block extraction.
//!
//! # Responsibilities
//!
//! - Evaluating `bind` targets and tracking active/matched bind directives.
//! - Collecting and applying hierarchical `defparam` overrides and parameter orderings.
//! - Recording built-in gate instantiations, `alias` statements, and `specify` timing blocks.

use super::*;

impl<'b, 't> Elab<'b, 't> {
    pub(super) fn check_selects(&mut self, decl: NodeRef, scope: usize, vals: &Vals) {
        let b = self.b;
        let mut stack = b.children(decl);
        while let Some(n) = stack.pop() {
            match b.kind(n) {
                FunctionDecl | TaskDecl | ClassDecl | GenerateBlock | LoopGenerate | IfGenerate | CaseGenerate
                | ModuleDecl | InterfaceDecl | ProgramDecl | CovergroupDecl => continue,
                SelectExpr if !self.checked.contains(&n) => {
                    let own = b.own_tokens(n);
                    if own.iter().any(|t| matches!(*t, "+:" | "-:")) {
                        if let Some(&w) = b.children(n).last() {
                            if let Some(v) = self.eval(w, scope, vals) {
                                let bad = !v.known() || v.v.is_zero() || (v.s && v.v.is_neg());
                                if bad {
                                    self.checked.insert(n);
                                    self.diags.push(crate::names::Diag {
                                        tree: n.tree,
                                        node: w.node,
                                        message: format!(
                                            "indexed part-select width must be positive, not {}",
                                            v.show()
                                        ),
                                    });
                                }
                            }
                        }
                    }
                }
                _ => {}
            }
            stack.extend(b.children(n));
        }
    }

    pub(super) fn eval_bind_path(&self, e: NodeRef, scope: usize, vals: &Vals) -> String {
        let b = self.b;
        match b.kind(e) {
            MemberExpr => {
                let kids = b.children(e);
                let own = b.own_tokens(e);
                if let (Some(&base), Some(&field)) = (kids.first(), own.get(1)) {
                    return format!("{}.{field}", self.eval_bind_path(base, scope, vals));
                }
                b.toks_of(e).concat()
            }
            SelectExpr => {
                let kids = b.children(e);
                if kids.len() == 2 {
                    let base = self.eval_bind_path(kids[0], scope, vals);
                    let idx_s = self
                        .eval(kids[1], scope, vals)
                        .map(|cv| cv.i().to_string())
                        .unwrap_or_else(|| b.toks_of(kids[1]).concat());
                    return format!("{base}[{idx_s}]");
                }
                b.toks_of(e).concat()
            }
            _ => b.toks_of(e).concat(),
        }
    }

    pub(super) fn record_active_bind(&mut self, c: NodeRef, scope: usize, vals: &Vals) {
        let b = self.b;
        let container = self.design_stack.last().map(|&id| {
            let inst = &self.design.instances[id.0 as usize];
            NodeRef { tree: inst.def_node.0, node: inst.def_node.1 }
        });
        let kids: Vec<NodeRef> = b.children(c).into_iter().filter(|k| b.kind(*k) != Attribute).collect();
        let Some(&target_node) = kids.first() else { return };
        if b.kind(target_node) == DataType {
            return;
        }
        let target = self.eval_bind_path(target_node, scope, vals);
        let list = b.own_tokens(c).contains(&":").then(|| {
            kids.iter()
                .skip(1)
                .take_while(|k| b.kind(**k) != DataType)
                .map(|k| self.eval_bind_path(*k, scope, vals))
                .collect()
        });
        self.discovered_binds.push(BindEntry {
            target,
            list,
            node: c,
            container,
            gen_prefix: self.cur_gen_prefix(),
            vals: Some(vals.clone()),
        });
    }

    pub(super) fn defparams_of(
        &mut self,
        body: &[NodeRef],
        path: &str,
        scope: usize,
        over: &mut Overrides,
        body_params: bool,
        vals: &Vals,
    ) {
        let b = self.b;
        let mut items = Vec::new();
        let mut stack: Vec<NodeRef> = body.iter().rev().copied().collect();
        while let Some(x) = stack.pop() {
            match b.kind(x) {
                GenerateRegion => stack.extend(b.children(x).into_iter().rev()),
                ParamDecl => items.push(x),
                _ => {}
            }
        }
        if !items.iter().any(|p| b.own_tokens(*p).contains(&"defparam")) {
            return;
        }
        let mut v = vals.child();
        let saved = std::mem::take(&mut self.out);
        for &p in &items {
            let own = b.own_tokens(p);
            if !own.contains(&"defparam") && !own.contains(&"type") {
                let overridable = body_params && own.contains(&"parameter");
                let pctx = WalkScope { path: "", scope, over, body_params: overridable, depth: 0 };
                self.params(p, b.child(p, DataType), pctx, &mut v);
            }
        }
        self.out = saved;
        for &p in &items {
            if b.own_tokens(p).contains(&"defparam") {
                self.defparam(p, path, scope, over, &v);
            }
        }
    }

    pub(super) fn defparam(&mut self, c: NodeRef, cur_path: &str, scope: usize, cur_over: &mut Overrides, vals: &Vals) {
        let b = self.b;
        let kids: Vec<NodeRef> = b.children(c).into_iter().filter(|k| b.kind(*k) != Attribute).collect();
        let cur_gen = self.cur_gen_prefix();
        for pair in kids.chunks_exact(2) {
            let (target, e) = (pair[0], pair[1]);
            let eval_target = self.eval_bind_path(target, scope, vals);
            let segs: Vec<String> = eval_target.split('.').map(str::to_string).collect();
            if segs.len() < 2 {
                continue;
            }
            let val = self.eval(e, scope, vals);
            let o = Over {
                val,
                node: e,
                scope,
                vals: vals.clone(),
                env: self.env(),
                cli_raw: None,
                cli_indices: Vec::new(),
            };
            // Check upward / self module-name or instance-path `defparam` (`top.a = 1`, `o.bar = 1`):
            let mut matched_upward = false;
            if segs.len() == 2 {
                for &anc_id in self.design_stack.iter().rev() {
                    let anc = &self.design.instances[anc_id.0 as usize];
                    if anc.definition == segs[0] || anc.rel_path == segs[0] || anc.path == segs[0] {
                        let anc_path = anc.path.clone();
                        let pname = segs[1].clone();
                        if anc_path == cur_path {
                            cur_over.insert(pname.clone(), o.clone());
                        }
                        self.upward_defparams.insert((anc_path, pname), o.clone());
                        matched_upward = true;
                        break;
                    }
                }
            }
            if matched_upward {
                continue;
            }
            // Search from `cur_gen` outward through enclosing generate scopes to module scope
            // for an already-elaborated target instance (handling `defparam u_lane.BASE = 7`
            // placed inside a nested child generate block after `u_lane` in an enclosing block).
            let inst_target = segs[..segs.len() - 1].join(".");
            let pname = segs[segs.len() - 1].clone();
            let mut resolved_existing = false;
            if let Some(&pid) = self.design_stack.last() {
                let ppath = self.design.instances[pid.0 as usize].path.clone();
                let mut gp = cur_gen.as_str();
                loop {
                    let cand = if gp.is_empty() {
                        format!("{ppath}.{inst_target}")
                    } else {
                        format!("{ppath}.{gp}.{inst_target}")
                    };
                    if self.design.inst_by_path.contains_key(&cand) {
                        self.upward_defparams.insert((cand, pname.clone()), o.clone());
                        resolved_existing = true;
                        break;
                    }
                    if gp.is_empty() {
                        break;
                    }
                    gp = match gp.rfind('.') {
                        Some(i) => &gp[..i],
                        None => "",
                    };
                }
            }
            if !resolved_existing && self.design.inst_by_path.contains_key(&inst_target) {
                self.upward_defparams.insert((inst_target.clone(), pname.clone()), o.clone());
                resolved_existing = true;
            }
            if resolved_existing {
                continue;
            }
            // For targets elaborated later, enqueue relative to enclosing generate scopes
            // (outermost first, innermost last so the nearest scope wins).
            let mut candidates: Vec<Vec<String>> = Vec::new();
            if !cur_gen.is_empty() && !eval_target.starts_with(&format!("{cur_gen}.")) {
                let mut gp = cur_gen.as_str();
                loop {
                    if gp.is_empty() {
                        candidates.push(segs.clone());
                        break;
                    }
                    let mut prefixed: Vec<String> = gp.split('.').map(str::to_string).collect();
                    prefixed.extend(segs.iter().cloned());
                    candidates.push(prefixed);
                    gp = match gp.rfind('.') {
                        Some(i) => &gp[..i],
                        None => "",
                    };
                }
                candidates.reverse();
            } else {
                candidates.push(segs);
            }
            if let Some(d) = self.defparams.last_mut() {
                for cand in candidates {
                    d.push((cand, o.clone()));
                }
            }
        }
    }

    pub(super) fn param_order(&self, decl: NodeRef) -> Vec<(String, bool)> {
        let b = self.b;
        let mut out = Vec::new();
        let header = b.child(decl, Header).and_then(|h| b.child(h, ParamList));
        let decls: Vec<NodeRef> = match header {
            Some(pl) => b.children(pl),
            None => {
                let mut v = Vec::new();
                let mut stack = b.children(decl);
                stack.reverse();
                while let Some(x) = stack.pop() {
                    match b.kind(x) {
                        GenerateRegion => {
                            let mut k = b.children(x);
                            k.reverse();
                            stack.extend(k);
                        }
                        ParamDecl if b.own_tokens(x).contains(&"parameter") => v.push(x),
                        _ => {}
                    }
                }
                v
            }
        };
        let (mut local, mut ty) = (false, false);
        for p in decls {
            if b.kind(p) != ParamDecl {
                continue;
            }
            let own = b.own_tokens(p);
            if own.contains(&"localparam") {
                local = true;
            } else if own.contains(&"parameter") {
                local = false;
            }
            if own.contains(&"type") {
                ty = true;
            } else if own.iter().any(|t| matches!(*t, "parameter" | "localparam")) || b.child(p, DataType).is_some() {
                ty = false;
            }
            if local {
                continue;
            }
            if let Some(n) = b.child(p, Name) {
                if let Some(s) = b.own_tokens(n).last() {
                    out.push((s.to_string(), ty));
                }
            }
            for d in b.children(p) {
                if b.kind(d) == Declarator {
                    if let Some((n, _)) = b.name_of(d) {
                        out.push((n, ty));
                    }
                }
            }
        }
        out
    }

    pub(super) fn extract_strengths_from_toks(own: &[&str]) -> (Option<DriveStrengthPair>, Option<ChargeStrength>) {
        let mut drive: Option<DriveStrengthPair> = None;
        let mut charge: Option<ChargeStrength> = None;
        let mut i = 0;
        while i < own.len() {
            if own[i] == "(" {
                if let Some(first) = own.get(i + 1) {
                    if let Some(cs) = ChargeStrength::from_kw(first) {
                        if own.get(i + 2) == Some(&")") {
                            charge = Some(cs);
                            i += 3;
                            continue;
                        }
                    }
                    if let Some(d1) = DriveStrength::from_kw(first) {
                        let mut pair = DriveStrengthPair::default();
                        if d1.is_strength0() {
                            pair.strength0 = Some(d1);
                        } else {
                            pair.strength1 = Some(d1);
                        }
                        if own.get(i + 2) == Some(&",") {
                            if let Some(d2) = own.get(i + 3).and_then(|s| DriveStrength::from_kw(s)) {
                                if d2.is_strength0() {
                                    pair.strength0 = Some(d2);
                                } else {
                                    pair.strength1 = Some(d2);
                                }
                                drive = Some(pair);
                                i += 5;
                                continue;
                            }
                        } else if own.get(i + 2) == Some(&")") {
                            drive = Some(pair);
                            i += 3;
                            continue;
                        }
                    }
                }
            }
            i += 1;
        }
        (drive, charge)
    }

    pub(super) fn record_gate_inst(&mut self, c: NodeRef) {
        if self.uninst > 0 {
            return;
        }
        let Some(&inst_id) = self.design_stack.last() else { return };
        let b = self.b;
        let own = b.own_tokens(c);
        let Some(kind) = own.first().copied().and_then(GateKind::from_kw) else { return };
        let (strength, _) = Self::extract_strengths_from_toks(&own);
        let t = b.tree(c);
        for inst_node in b.children(c).into_iter().filter(|k| b.kind(*k) == Instance) {
            let instance_name = b.name_of(inst_node).map(|(n, _)| n);
            let terminal_count = t
                .child(inst_node.node, ArgList)
                .map(|al| t.children(al).filter(|&a| t.kind(a) != Attribute).count())
                .unwrap_or(0);
            let loc = self.loc_of(inst_node);
            self.design.instances[inst_id.0 as usize].gate_insts.push(GateInstInfo {
                kind,
                strength,
                instance_name,
                terminal_count,
                loc,
            });
        }
    }

    pub(super) fn record_net_alias(&mut self, c: NodeRef) {
        if self.uninst > 0 {
            return;
        }
        let Some(&inst_id) = self.design_stack.last() else { return };
        let b = self.b;
        let t = b.tree(c);
        let nets: Vec<String> = b
            .children(c)
            .into_iter()
            .filter(|k| b.kind(*k) != Attribute)
            .map(|k| t.bare_text(k.node).trim().to_string())
            .collect();
        let loc = self.loc_of(c);
        self.design.instances[inst_id.0 as usize].net_aliases.push(NetAliasInfo { nets, loc });
    }

    pub(super) fn record_specify_block(&mut self, c: NodeRef, scope: usize, vals: &Vals) {
        if self.uninst > 0 {
            return;
        }
        let Some(&inst_id) = self.design_stack.last() else { return };
        let b = self.b;
        let t = b.tree(c);
        let env = self.env();
        let mut blk = SpecifyBlockInfo {
            specparams: Vec::new(),
            paths: Vec::new(),
            pulse_styles: Vec::new(),
            timing_checks: Vec::new(),
            loc: self.loc_of(c),
        };
        for item in b.children(c) {
            match b.kind(item) {
                SpecparamDecl => {
                    for decl in b.children(item).into_iter().filter(|d| b.kind(*d) == Declarator) {
                        let Some((name, _)) = b.name_of(decl) else { continue };
                        let is_pathpulse = name.starts_with("PATHPULSE$");
                        let raw_decl = t.bare_text(decl.node);
                        let value_text =
                            raw_decl.split_once('=').map(|(_, r)| r.trim().to_string()).unwrap_or_default();
                        let val_node = b.children(decl).into_iter().find(|k| !matches!(b.kind(*k), Name | Dim));
                        let cval = if !is_pathpulse {
                            *b.inst.borrow_mut() = vals.clone();
                            let v = val_node.and_then(|vn| b.eval(vn, scope, &env, 0));
                            *b.inst.borrow_mut() = Vals::default();
                            v
                        } else {
                            None
                        };
                        blk.specparams.push(SpecparamInfo {
                            name,
                            is_pathpulse,
                            value_text,
                            cval,
                            loc: self.loc_of(decl),
                        });
                    }
                }
                PathDecl => {
                    let own = b.own_tokens(item);
                    let is_ifnone = own.first() == Some(&"ifnone");
                    let condition = if own.first() == Some(&"if") {
                        b.children(item)
                            .into_iter()
                            .find(|k| !matches!(b.kind(*k), PathSpec | PathDelays | Attribute))
                            .map(|k| t.bare_text(k.node).trim().to_string())
                    } else {
                        None
                    };
                    let mut kind = SpecifyPathKind::Parallel;
                    let mut edge = SpecifyEdge::None;
                    let mut sources = Vec::new();
                    let mut dests = Vec::new();
                    let mut polarity: Option<String> = None;
                    if let Some(ps) = b.child(item, PathSpec) {
                        let ps_own = b.own_tokens(ps);
                        if ps_own.contains(&"*>") {
                            kind = SpecifyPathKind::Full;
                        }
                        if ps_own.contains(&"posedge") {
                            edge = SpecifyEdge::Posedge;
                        } else if ps_own.contains(&"negedge") {
                            edge = SpecifyEdge::Negedge;
                        } else if ps_own.contains(&"edge") {
                            edge = SpecifyEdge::Edge;
                        }
                        let mut seen_arrow = false;
                        let mut seen_pol = false;
                        for ch in &t.node(ps.node).children {
                            match *ch {
                                sv_syntax::Child::Token(ti) => {
                                    let txt = &*t.tokens[ti as usize].text;
                                    if matches!(txt, "=>" | "*>" | ">") {
                                        seen_arrow = true;
                                    } else if seen_arrow && matches!(txt, "+:" | "-:" | ":") {
                                        seen_pol = true;
                                        polarity = Some(txt.to_string());
                                    }
                                }
                                sv_syntax::Child::Node(cn) if t.kind(cn) != Attribute => {
                                    let txt = t.bare_text(cn).trim().to_string();
                                    if !seen_arrow {
                                        sources.push(txt);
                                    } else if seen_pol {
                                        if let Some(p) = polarity.as_mut() {
                                            p.push(' ');
                                            p.push_str(&txt);
                                        }
                                    } else {
                                        dests.push(txt);
                                    }
                                }
                                _ => {}
                            }
                        }
                    }
                    let delays_text =
                        b.child(item, PathDelays).map(|d| t.bare_text(d.node).trim().to_string()).unwrap_or_default();
                    blk.paths.push(SpecifyPathInfo {
                        kind,
                        edge,
                        condition,
                        is_ifnone,
                        sources,
                        dests,
                        polarity,
                        delays_text,
                        loc: self.loc_of(item),
                    });
                }
                SpecifyOther => {
                    let toks = b.toks_of(item);
                    let pk = match toks.first().copied() {
                        Some("pulsestyle_onevent") => Some(PulseStyleKind::Onevent),
                        Some("pulsestyle_ondetect") => Some(PulseStyleKind::Ondetect),
                        Some("showcancelled") => Some(PulseStyleKind::Showcancelled),
                        Some("noshowcancelled") => Some(PulseStyleKind::Noshowcancelled),
                        _ => None,
                    };
                    if let Some(kind) = pk {
                        let outputs: Vec<String> = toks
                            .iter()
                            .skip(1)
                            .copied()
                            .filter(|&tk| !matches!(tk, "," | ";"))
                            .map(String::from)
                            .collect();
                        blk.pulse_styles.push(PulseStyleInfo { kind, outputs, loc: self.loc_of(item) });
                    }
                }
                TimingCheck => {
                    let own = b.own_tokens(item);
                    let Some(kind) = own.first().copied().and_then(TimingCheckKind::from_kw) else {
                        continue;
                    };
                    let args_text: Vec<String> = b
                        .children(item)
                        .into_iter()
                        .filter(|k| b.kind(*k) == TimingCheckArg)
                        .map(|k| t.bare_text(k.node).trim().to_string())
                        .collect();
                    let notifier_idx = match kind {
                        TimingCheckKind::Period => Some(2usize),
                        TimingCheckKind::Setup
                        | TimingCheckKind::Hold
                        | TimingCheckKind::Recovery
                        | TimingCheckKind::Removal
                        | TimingCheckKind::Width
                        | TimingCheckKind::Skew
                        | TimingCheckKind::Timeskew => Some(3usize),
                        TimingCheckKind::Setuphold | TimingCheckKind::Recrem | TimingCheckKind::Fullskew => {
                            Some(4usize)
                        }
                        TimingCheckKind::Nochange => Some(4usize),
                    };
                    let notifier = notifier_idx
                        .and_then(|idx| args_text.get(idx))
                        .map(|s| s.trim().to_string())
                        .filter(|s| !s.is_empty());
                    let limit_indices: &[usize] = match kind {
                        TimingCheckKind::Period => &[1],
                        TimingCheckKind::Width => &[1, 2],
                        TimingCheckKind::Setup
                        | TimingCheckKind::Hold
                        | TimingCheckKind::Recovery
                        | TimingCheckKind::Removal
                        | TimingCheckKind::Skew
                        | TimingCheckKind::Timeskew => &[2],
                        TimingCheckKind::Setuphold
                        | TimingCheckKind::Recrem
                        | TimingCheckKind::Fullskew
                        | TimingCheckKind::Nochange => &[2, 3],
                    };
                    let has_negative_limit = limit_indices
                        .iter()
                        .filter_map(|&idx| args_text.get(idx))
                        .any(|s| s.trim_start().starts_with('-'));
                    blk.timing_checks.push(TimingCheckInfo {
                        kind,
                        args_text,
                        notifier,
                        has_negative_limit,
                        loc: self.loc_of(item),
                    });
                }
                _ => {}
            }
        }
        self.design.instances[inst_id.0 as usize].specify_blocks.push(blk);
    }
}
