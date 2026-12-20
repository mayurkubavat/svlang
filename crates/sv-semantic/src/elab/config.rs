//! IEEE 1800-2023 Clause 33 configuration (`config ... endconfig`) parsing,
//! validation, and cell/instance library-binding resolution.
//!
//! # Responsibilities
//!
//! - Parsing `design`, `default liblist`, `instance ... use/liblist`, and
//!   `cell ... use/liblist` clauses into [`ConfigSpec`].
//! - Validating referenced cells/libraries and resolving configured definition
//!   overrides during hierarchy elaboration.

use super::*;

impl<'b, 't> Elab<'b, 't> {
    pub(super) fn parse_config_decl(b: &Builder<'t>, cfg_node: NodeRef) -> Option<ConfigSpec> {
        let (name, _) = b.name_of(cfg_node)?;
        let mut spec = ConfigSpec {
            name,
            decl: cfg_node,
            design_tops: Vec::new(),
            default_liblist: Vec::new(),
            inst_uses: HashMap::default(),
            inst_liblists: HashMap::default(),
            cell_uses: HashMap::default(),
            cell_liblists: HashMap::default(),
        };
        for r in b.children(cfg_node) {
            if b.kind(r) != ConfigRule {
                continue;
            }
            let toks: Vec<&str> = b.toks_of(r).into_iter().filter(|&t| t != ";").collect();
            match toks.first().copied() {
                Some("design") => {
                    let mut i = 1;
                    while i < toks.len() {
                        if i + 2 < toks.len() && toks[i + 1] == "." {
                            spec.design_tops.push((Some(toks[i].to_string()), toks[i + 2].to_string(), r));
                            i += 3;
                        } else {
                            spec.design_tops.push((None, toks[i].to_string(), r));
                            i += 1;
                        }
                    }
                }
                Some("default") => {
                    if let Some(ll_pos) = toks.iter().position(|&t| t == "liblist") {
                        spec.default_liblist = toks[ll_pos + 1..].iter().map(|s| (*s).to_string()).collect();
                    }
                }
                Some("instance") => {
                    if let Some(use_pos) = toks.iter().position(|&t| t == "use") {
                        let inst_path = toks[1..use_pos].concat();
                        if let Some((lib_opt, bound_cell)) = Self::extract_config_use_target(&toks[use_pos + 1..]) {
                            spec.inst_uses.insert(inst_path, (lib_opt, bound_cell, r));
                        }
                    } else if let Some(ll_pos) = toks.iter().position(|&t| t == "liblist") {
                        let inst_path = toks[1..ll_pos].concat();
                        let libs: Vec<String> = toks[ll_pos + 1..].iter().map(|s| (*s).to_string()).collect();
                        spec.inst_liblists.insert(inst_path, (libs, r));
                    }
                }
                Some("cell") => {
                    if let Some(use_pos) = toks.iter().position(|&t| t == "use") {
                        let cell_toks = &toks[1..use_pos];
                        if let Some((src_lib, src_cell)) = Self::extract_config_lib_cell(cell_toks) {
                            if let Some((lib_opt, bound_cell)) = Self::extract_config_use_target(&toks[use_pos + 1..]) {
                                spec.cell_uses.insert((src_lib, src_cell), (lib_opt, bound_cell, r));
                            }
                        }
                    } else if let Some(ll_pos) = toks.iter().position(|&t| t == "liblist") {
                        let cell_toks = &toks[1..ll_pos];
                        if let Some((src_lib, src_cell)) = Self::extract_config_lib_cell(cell_toks) {
                            let libs: Vec<String> = toks[ll_pos + 1..].iter().map(|s| (*s).to_string()).collect();
                            spec.cell_liblists.insert((src_lib, src_cell), (libs, r));
                        }
                    }
                }
                _ => {}
            }
        }
        Some(spec)
    }

    fn extract_config_lib_cell(slice: &[&str]) -> Option<(Option<String>, String)> {
        match slice {
            [cell] => Some((None, (*cell).to_string())),
            [lib, ".", cell] => Some((Some((*lib).to_string()), (*cell).to_string())),
            _ => None,
        }
    }

    fn extract_config_use_target(after_use: &[&str]) -> Option<(Option<String>, String)> {
        let end = after_use.iter().position(|&t| matches!(t, ":" | "#")).unwrap_or(after_use.len());
        Self::extract_config_lib_cell(&after_use[..end])
    }

    pub(super) fn lookup_def(&self, lib: Option<&str>, cell: &str) -> Option<&Def> {
        if let Some(l) = lib {
            if let Some(d) = self.lib_defs.get(&(l.to_string(), cell.to_string())) {
                return Some(d);
            }
            if l == "work" {
                return self.defs.get(cell);
            }
            return None;
        }
        if let Some(ll) = self.liblist_stack.last() {
            for l in ll {
                if let Some(d) = self.lib_defs.get(&(l.clone(), cell.to_string())) {
                    return Some(d);
                }
            }
        }
        self.defs.get(cell)
    }

    pub(super) fn validate_configs(&mut self) {
        let cfgs: Vec<ConfigSpec> = self.configs.values().cloned().collect();
        for cfg in cfgs {
            if cfg.design_tops.is_empty() && self.checked.insert(cfg.decl) {
                self.diags.push(crate::names::Diag {
                    tree: cfg.decl.tree,
                    node: cfg.decl.node,
                    message: format!("config '{}' is missing a 'design' statement", cfg.name),
                });
            }
            for (lib_opt, cell, r) in &cfg.design_tops {
                let exists = match lib_opt {
                    Some(l) => {
                        self.lib_defs.contains_key(&(l.clone(), cell.clone()))
                            || (l == "work" && self.defs.contains_key(cell))
                    }
                    None => self.defs.contains_key(cell),
                };
                if !exists && self.checked.insert(*r) {
                    self.diags.push(crate::names::Diag {
                        tree: r.tree,
                        node: r.node,
                        message: format!("unknown design unit '{cell}' in config '{}'", cfg.name),
                    });
                }
            }
            for (ipath, (lib_opt, bound_cell, r)) in &cfg.inst_uses {
                let exists = match lib_opt {
                    Some(l) => {
                        self.lib_defs.contains_key(&(l.clone(), bound_cell.clone()))
                            || (l == "work" && self.defs.contains_key(bound_cell))
                    }
                    None => self.defs.contains_key(bound_cell),
                };
                if !exists && self.checked.insert(*r) {
                    self.diags.push(crate::names::Diag {
                        tree: r.tree,
                        node: r.node,
                        message: format!("unknown cell '{bound_cell}' in config '{}'", cfg.name),
                    });
                    continue;
                }
                if !cfg.design_tops.is_empty() {
                    let root = ipath.split('.').next().unwrap_or("");
                    if !cfg.design_tops.iter().any(|(_, c, _)| c == root) && self.checked.insert(*r) {
                        self.diags.push(crate::names::Diag {
                            tree: r.tree,
                            node: r.node,
                            message: format!(
                                "instance path '{ipath}' in config '{}' does not start at a configured design top",
                                cfg.name
                            ),
                        });
                    }
                }
            }
            for (lib_opt, bound_cell, r) in cfg.cell_uses.values() {
                let exists = match lib_opt {
                    Some(l) => {
                        self.lib_defs.contains_key(&(l.clone(), bound_cell.clone()))
                            || (l == "work" && self.defs.contains_key(bound_cell))
                    }
                    None => self.defs.contains_key(bound_cell),
                };
                if !exists && self.checked.insert(*r) {
                    self.diags.push(crate::names::Diag {
                        tree: r.tree,
                        node: r.node,
                        message: format!("unknown cell '{bound_cell}' in config '{}'", cfg.name),
                    });
                }
            }
        }
    }

    pub(super) fn active_config_for(&self, root_path: &str) -> Option<&ConfigSpec> {
        let top_root = root_path.split('.').next().unwrap_or(root_path);
        for t in &self.top {
            if let Some(cfg) = self.configs.get(t) {
                if cfg.design_tops.iter().any(|(_, c, _)| c == top_root) {
                    return Some(cfg);
                }
            }
        }
        if self.top.is_empty() && self.configs.len() == 1 {
            let cfg = self.configs.values().next()?;
            if cfg.design_tops.iter().any(|(_, c, _)| c == top_root) {
                return Some(cfg);
            }
        }
        None
    }

    /// Resolves `(actual_cell_name, resolved_def, optional_child_liblist)` according to
    /// IEEE 1800-2023 §33.4 precedence: `instance use` > `instance liblist` > `cell use`
    /// > `cell liblist` > inherited/default `liblist` > default `"work"`.
    pub(super) fn resolve_configured_def(
        &self,
        parent_path: &str,
        child_path: &str,
        cell: &str,
    ) -> (String, Option<Def>, Option<Vec<String>>) {
        let lookup_in_liblist = |libs: &[String], target_cell: &str| -> Option<Def> {
            for l in libs {
                if let Some(d) = self.lib_defs.get(&(l.clone(), target_cell.to_string())) {
                    return Some(d.clone());
                }
            }
            None
        };
        let root_ref = if child_path.is_empty() { parent_path } else { child_path };
        if let Some(cfg) = self.active_config_for(root_ref) {
            if !child_path.is_empty() {
                if let Some((lib_opt, bound_cell, _)) = cfg.inst_uses.get(child_path) {
                    if let Some(d) = self.lookup_def(lib_opt.as_deref(), bound_cell) {
                        return (bound_cell.clone(), Some(d.clone()), None);
                    }
                }
                if let Some((libs, _)) = cfg.inst_liblists.get(child_path) {
                    if let Some(d) = lookup_in_liblist(libs, cell) {
                        return (cell.to_string(), Some(d), Some(libs.clone()));
                    }
                    return (cell.to_string(), self.defs.get(cell).cloned(), Some(libs.clone()));
                }
            }
            if let Some((lib_opt, bound_cell, _)) = cfg.cell_uses.get(&(None, cell.to_string())) {
                if let Some(d) = self.lookup_def(lib_opt.as_deref(), bound_cell) {
                    return (bound_cell.clone(), Some(d.clone()), None);
                }
            }
            if let Some((libs, _)) = cfg.cell_liblists.get(&(None, cell.to_string())) {
                if let Some(d) = lookup_in_liblist(libs, cell) {
                    return (cell.to_string(), Some(d), None);
                }
            }
            // Also check library-qualified `cell lib.cell use/liblist` matching default/active liblist.
            if let Some(active_ll) = self.liblist_stack.last() {
                for l in active_ll {
                    if let Some((lib_opt, bound_cell, _)) = cfg.cell_uses.get(&(Some(l.clone()), cell.to_string())) {
                        if let Some(d) = self.lookup_def(lib_opt.as_deref(), bound_cell) {
                            return (bound_cell.clone(), Some(d.clone()), None);
                        }
                    }
                    if let Some((libs, _)) = cfg.cell_liblists.get(&(Some(l.clone()), cell.to_string())) {
                        if let Some(d) = lookup_in_liblist(libs, cell) {
                            return (cell.to_string(), Some(d), None);
                        }
                    }
                }
            }
        }
        if let Some(active_ll) = self.liblist_stack.last() {
            if let Some(d) = lookup_in_liblist(active_ll, cell) {
                return (cell.to_string(), Some(d), None);
            }
        }
        (cell.to_string(), self.defs.get(cell).cloned(), None)
    }

    pub(super) fn resolve_configured_instance(&self, child_path: &str, default_def: &str) -> String {
        if let Some(cfg) = self.active_config_for(child_path) {
            if let Some((_, bound, _)) = cfg.inst_uses.get(child_path) {
                return bound.clone();
            }
        }
        default_def.to_string()
    }
}
