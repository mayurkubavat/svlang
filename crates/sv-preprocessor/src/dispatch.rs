//! Main preprocessor token dispatch loop, built-in directive tables, and design-element tracking.

use std::sync::Arc;

use sv_lexer::Kind;

use crate::{Cond, CondEvent, CondKind, MacroUse, Origin, Preprocessor, PrevKeyword, T};

pub(crate) const STANDARD_MACROS: &[(&str, &str)] = &[
    ("SV_COV_START", "0"),
    ("SV_COV_STOP", "1"),
    ("SV_COV_RESET", "2"),
    ("SV_COV_CHECK", "3"),
    ("SV_COV_MODULE", "10"),
    ("SV_COV_HIER", "11"),
    ("SV_COV_ASSERTION", "20"),
    ("SV_COV_FSM_STATE", "21"),
    ("SV_COV_STATEMENT", "22"),
    ("SV_COV_TOGGLE", "23"),
    ("SV_COV_OVERFLOW", "-2"),
    ("SV_COV_ERROR", "-1"),
    ("SV_COV_NOCOV", "0"),
    ("SV_COV_OK", "1"),
    ("SV_COV_PARTIAL", "2"),
];

/// Directives that take the rest of their line and leave nothing behind.
const LINE_DIRECTIVES: &[&str] = &[
    "timescale",
    "default_nettype",
    "resetall",
    "celldefine",
    "endcelldefine",
    "unconnected_drive",
    "nounconnected_drive",
    "pragma",
    "line",
    "default_decay_time",
    "default_trireg_strength",
    "delay_mode_distributed",
    "delay_mode_path",
    "delay_mode_unit",
    "delay_mode_zero",
    "protect",
    "endprotect",
    "protected",
    "endprotected",
    "suppress_faults",
    "nosuppress_faults",
    "enable_portfaults",
    "disable_portfaults",
    "accelerate",
    "noaccelerate",
    "expand_vectornets",
    "noexpand_vectornets",
    "autoexpand_vectornets",
    "uselib",
];

pub(crate) fn is_directive_name(s: &str) -> bool {
    matches!(
        s,
        "define"
            | "undef"
            | "undefineall"
            | "ifdef"
            | "ifndef"
            | "elsif"
            | "else"
            | "endif"
            | "include"
            | "begin_keywords"
            | "end_keywords"
            | "__FILE__"
            | "__LINE__"
    ) || LINE_DIRECTIVES.contains(&s)
}

impl Preprocessor {
    // ---- main loop --------------------------------------------------------

    pub(super) fn next(&mut self) -> Option<T> {
        loop {
            let mut t = self.raw_next()?;
            if t.kind != Kind::Directive {
                if t.kind == Kind::Keyword {
                    let active_ver =
                        self.keyword_versions.last().copied().unwrap_or(self.opts.edition_policy.default_edition);
                    if !self.opts.edition_policy.is_keyword(active_ver, &t.text) {
                        // Not reserved under the active keyword edition.
                        t.kind = Kind::Identifier;
                    }
                }
                if t.kind == Kind::Keyword {
                    self.track_design_element(&t);
                } else {
                    self.prev_keyword = PrevKeyword::None;
                }
                return Some(t);
            }
            let name = &t.text[1..];
            match name {
                "define" => self.directive_define(&t),
                "undef" => {
                    if let Some(n) = self.line_next() {
                        let builtin = STANDARD_MACROS.iter().any(|(k, _)| *k == &*n.text);
                        if self.macros.remove(&*n.text).is_some() && !builtin && self.top_level(&t) {
                            let end = Origin { file: n.origin.file, offset: n.origin.offset + n.text.len() as u32 };
                            self.out.macro_uses.push(MacroUse {
                                name: n.text.clone(),
                                origin: t.origin,
                                function_like: false,
                                call_end_origin: Some(end),
                                args: Vec::new(),
                                defined: true,
                            });
                        }
                    }
                }
                "undefineall" => self.reset_macros(),
                "ifdef" | "ifndef" => {
                    let cond = self.condition(&t);
                    let take = if name == "ifdef" { cond } else { !cond };
                    self.out.conditionals.push(CondEvent {
                        origin: t.origin,
                        kind: if name == "ifdef" { CondKind::Ifdef } else { CondKind::Ifndef },
                        taken: take,
                    });
                    self.conds.push(Cond { taken: take });
                    if !take {
                        self.skip_branch(t.origin);
                    }
                }
                "elsif" | "else" => {
                    // We were in a taken branch: skip to `endif.
                    if name == "elsif" {
                        self.condition(&t);
                    }
                    self.out.conditionals.push(CondEvent {
                        origin: t.origin,
                        kind: if name == "elsif" { CondKind::Elsif } else { CondKind::Else },
                        taken: false,
                    });
                    if self.conds.is_empty() {
                        self.diag(t.origin, format!("`{name} without `ifdef"));
                    } else {
                        self.skip_to_endif(t.origin);
                    }
                }
                "endif" => {
                    self.out.conditionals.push(CondEvent { origin: t.origin, kind: CondKind::Endif, taken: true });
                    if self.conds.pop().is_none() {
                        self.diag(t.origin, "`endif without `ifdef".into());
                    }
                }
                "include" => self.directive_include(&t),
                "__FILE__" => {
                    let overridden = self
                        .frames
                        .iter()
                        .rev()
                        .find(|f| f.file.is_some())
                        .and_then(|f| f.line_override.as_ref().map(|(_, fname, _)| fname.to_string()));
                    let file = overridden
                        .or_else(|| self.current_file().map(|f| self.paths[f as usize].to_string_lossy().into_owned()));
                    let text = format!("\"{}\"", file.unwrap_or_default());
                    self.prev_keyword = PrevKeyword::None;
                    return Some(T { kind: Kind::StringLiteral, text: Arc::from(text), from_macro: true, ..t });
                }
                "__LINE__" => {
                    let phys = self.line_of(t.origin);
                    let line = self
                        .frames
                        .iter()
                        .rev()
                        .find(|f| f.file.is_some())
                        .and_then(|f| f.line_override.as_ref())
                        .and_then(|&(dir_phys, _, target)| (phys > dir_phys).then_some(target + (phys - dir_phys - 1)))
                        .unwrap_or(phys);
                    self.prev_keyword = PrevKeyword::None;
                    return Some(T {
                        kind: Kind::IntegerLiteral,
                        text: Arc::from(line.to_string()),
                        from_macro: true,
                        ..t
                    });
                }
                "begin_keywords" => {
                    let spec = self.line_next();
                    let v =
                        spec.as_ref().and_then(|s| sv_lexer::KeywordVersion::from_specifier(s.text.trim_matches('"')));
                    match v {
                        Some(v) if self.opts.edition_policy.is_edition_enabled(v) => {
                            self.keyword_versions.push(v);
                        }
                        Some(v) => {
                            self.diag(t.origin, format!("{} is disabled by the active EditionPolicy", v.specifier()));
                        }
                        None => self.diag(t.origin, "unknown `begin_keywords version".into()),
                    }
                    self.rest_of_line();
                }
                "end_keywords" => {
                    if self.keyword_versions.pop().is_none() {
                        self.diag(t.origin, "`end_keywords without `begin_keywords".into());
                    }
                    self.rest_of_line();
                }
                "resetall" | "nounconnected_drive" | "default_nettype" | "unconnected_drive"
                    if self.design_element_depth > 0 =>
                {
                    self.diag(t.origin, format!("`{name} inside a design element"));
                    self.directive_args(&t, name);
                }
                _ if LINE_DIRECTIVES.contains(&name) => self.directive_args(&t, name),
                _ => {
                    if let Some(m) = self.macros.get(name).cloned() {
                        let is_top = self.top_level(&t);
                        let (call_end_origin, args) = self.expand(&t, name, &m, is_top);
                        if is_top {
                            self.out.macro_uses.push(MacroUse {
                                name: Arc::from(name),
                                origin: t.origin,
                                function_like: m.params.is_some(),
                                call_end_origin,
                                args,
                                defined: true,
                            });
                        }
                    } else {
                        self.diag(t.origin, format!("unknown macro or directive `{name}"));
                        let record = self.opts.record_unknown_macro_uses && self.top_level(&t);
                        // Like Slang: a parenthesis next means a function-like
                        // use, so its argument list is skipped too.
                        if self.raw_peek().is_some_and(|n| &*n.text == "(") {
                            let parsed = self.actual_args(&t, name);
                            if record {
                                let (call_end_origin, args) = match parsed {
                                    Some(ref p) => (Some(p.end_origin), self.build_macro_args(p)),
                                    None => (None, Vec::new()),
                                };
                                self.out.macro_uses.push(MacroUse {
                                    name: Arc::from(name),
                                    origin: t.origin,
                                    function_like: true,
                                    call_end_origin,
                                    args,
                                    defined: false,
                                });
                            }
                        } else if record {
                            let end = Origin { file: t.origin.file, offset: t.origin.offset + t.text.len() as u32 };
                            self.out.macro_uses.push(MacroUse {
                                name: Arc::from(name),
                                origin: t.origin,
                                function_like: false,
                                call_end_origin: Some(end),
                                args: Vec::new(),
                                defined: false,
                            });
                        }
                    }
                }
            }
        }
    }

    /// Module, interface, program and package bodies, tracking nesting depth
    /// so closing an inner nested module does not re-enable file-level directives.
    ///
    /// Called strictly after `begin_keywords` demotion and only when
    /// `t.kind == Kind::Keyword`.
    fn track_design_element(&mut self, t: &T) {
        let prev = std::mem::take(&mut self.prev_keyword);
        match &*t.text {
            "extern" | "virtual" | "type" => {
                self.prev_keyword = PrevKeyword::DesignElementModifier;
            }
            "module" | "macromodule" | "program" | "package" if prev != PrevKeyword::DesignElementModifier => {
                self.design_element_depth += 1;
            }
            "interface" if prev != PrevKeyword::DesignElementModifier => {
                self.design_element_depth += 1;
                self.prev_keyword = PrevKeyword::OpenedInterface;
            }
            "class" if prev == PrevKeyword::OpenedInterface => {
                self.design_element_depth = self.design_element_depth.saturating_sub(1);
            }
            "endmodule" | "endprogram" | "endpackage" | "endinterface" => {
                self.design_element_depth = self.design_element_depth.saturating_sub(1);
            }
            _ => {}
        }
    }
}
