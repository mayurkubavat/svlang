//! Package and `$unit` 1-D packed vector bounds resolution helpers on [`ElaboratedDesign`].

use crate::elab_ir::{ElaboratedDesign, InstanceId};

impl ElaboratedDesign {
    /// 1-D packed vector bounds `(left, right)` of a constant parameter as code inside
    /// package `pkg_name` sees it (mirroring [`Self::resolve_const_in_package`] without
    /// leaking across shadowing).
    pub fn resolve_const_bounds_in_package(&self, pkg_name: &str, ident: &str) -> Option<(i128, i128)> {
        if self.resolve_scoped_const(pkg_name, ident).is_some() {
            return self.resolve_scoped_const_bounds(pkg_name, ident);
        }
        self.resolve_scoped_const_bounds("$unit", ident)
    }

    /// 1-D packed vector bounds `(left, right)` of a typedef as code inside package `pkg_name`
    /// sees it (mirroring [`Self::resolve_type_in_package`] without leaking across shadowing).
    pub fn resolve_type_bounds_in_package(&self, pkg_name: &str, name: &str) -> Option<(i128, i128)> {
        let own = |p: &'_ str| -> Option<Option<(i128, i128)>> {
            let sc = self.package_scope(p)?;
            if sc.typedefs.iter().any(|(n, _)| n == name) {
                return Some(sc.typedef_bounds.iter().find(|(n, _)| n == name).map(|(_, b)| *b));
            }
            None
        };
        if let Some(found) = own(pkg_name) {
            return found;
        }
        for (imp_pkg, item) in &self.package_scope(pkg_name)?.imports {
            if item.as_deref().is_none_or(|x| x == name) && imp_pkg != pkg_name {
                if let Some(found) = own(imp_pkg) {
                    return found;
                }
            }
        }
        own("$unit").flatten()
    }

    /// 1-D packed vector bounds `(left, right)` of `pkg::ident` (or `$unit::ident`),
    /// mirroring [`Self::resolve_scoped_const`] without leaking across shadowing.
    pub fn resolve_scoped_const_bounds(&self, pkg_name: &str, ident: &str) -> Option<(i128, i128)> {
        let p = self.package_scope(pkg_name)?;
        if p.params.iter().any(|(n, _, _, _)| n == ident) {
            return p.param_bounds.iter().find(|(n, _)| n == ident).map(|(_, b)| *b);
        }
        if p.enum_consts.iter().any(|(n, _, _)| n == ident) {
            return None;
        }
        for (imp_pkg, imp_item) in &p.imports {
            if imp_item.as_deref().is_none_or(|x| x == ident)
                && imp_pkg != pkg_name
                && self.resolve_scoped_const(imp_pkg, ident).is_some()
            {
                return self.resolve_scoped_const_bounds(imp_pkg, ident);
            }
        }
        None
    }

    /// 1-D packed vector bounds `(left, right)` of an imported or `$unit` constant `ident`,
    /// mirroring [`Self::resolve_imported_const`] without leaking across shadowing.
    pub fn resolve_imported_const_bounds(
        &self,
        inst_id: InstanceId,
        scope_prefix: &str,
        ident: &str,
    ) -> Option<(i128, i128)> {
        let inst = self.instance(inst_id);
        let mut prefix = scope_prefix;
        loop {
            for (sp, pkg, item) in &inst.imports {
                if sp == prefix
                    && item.as_deref().is_none_or(|x| x == ident)
                    && self.resolve_scoped_const(pkg, ident).is_some()
                {
                    return self.resolve_scoped_const_bounds(pkg, ident);
                }
            }
            if prefix.is_empty() {
                break;
            }
            prefix = match prefix.rfind('.') {
                Some(i) => &prefix[..i],
                None => "",
            };
        }
        let unit_sc = self.unit_scope_for(inst.def_node.0);
        if unit_sc.params.iter().any(|(n, _, _, _)| n == ident) {
            return unit_sc.param_bounds.iter().find(|(n, _)| n == ident).map(|(_, b)| *b);
        }
        if unit_sc.enum_consts.iter().any(|(n, _, _)| n == ident) {
            return None;
        }
        for (pkg, item) in &unit_sc.imports {
            if item.as_deref().is_none_or(|x| x == ident) && self.resolve_scoped_const(pkg, ident).is_some() {
                return self.resolve_scoped_const_bounds(pkg, ident);
            }
        }
        None
    }
}
