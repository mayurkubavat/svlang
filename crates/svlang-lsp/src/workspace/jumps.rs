//! Go-to-definition, named port/parameter connection lookup, special jump
//! targets (`` `include ``, macros, `bind`), and qualified-chain tokenization.

use crate::index::{FileIndex, SymKind};
use crate::text::{is_ident_byte, word_at};

use super::{JumpSpan, SymRef, Workspace};

impl Workspace {
    /// The declarations the name at `offset` may refer to, best first.
    pub fn definitions(&self, f: usize, offset: u32) -> Vec<SymRef> {
        let file = self.file(f);
        let Some((s, e)) = word_at(&file.text, offset) else {
            return Vec::new();
        };
        let word = &file.text[s..e];
        if let Some(m) = word.strip_prefix('`') {
            let mut macros: Vec<SymRef> =
                self.named(m).iter().copied().filter(|&r| self.sym(r).kind == SymKind::Macro).collect();
            macros.sort_by_key(|&r| self.proximity(f, r.0));
            return macros;
        }
        // On a declaration's own name: that declaration, plus the other
        // half of an extern/out-of-block method pair.
        if let Some(i) = file.symbols.iter().position(|sy| sy.sel_start as usize == s && sy.sel_end as usize == e) {
            let me = (f, i as u32);
            let sy = self.sym(me);
            let mut out = vec![me];
            if let Some(c) = &sy.scope_class {
                for cl in self.scopes_named_near(f, c, &[SymKind::Class]).into_iter().take(2) {
                    out.extend(
                        self.members(cl).into_iter().filter(|&r| {
                            self.sym(r).name == sy.name && r.0 == cl.0 && self.sym(r).parent == Some(cl.1)
                        }),
                    );
                }
            } else if let Some(p) = self.parent_of(me).filter(|&p| self.sym(p).kind == SymKind::Class) {
                out.extend(self.bodies_of_near(f, &self.sym(p).name, &sy.name));
            }
            return out;
        }

        let chain = chain_before(&file.text, s);
        let sep = chain_sep(&file.text, s);
        if chain.is_empty() && sep == Sep::Dot {
            let pin_hits = self.resolve_named_pin(f, offset, s, word);
            if !pin_hits.is_empty() {
                return pin_hits;
            }
        }
        let chain_start = chain_start_offset(&file.text, s);
        let in_type_clause = is_type_clause_before(&file.text, chain_start);
        let self_cls = if in_type_clause { enclosing_header_class(file, f, s) } else { None };

        if !chain.is_empty() {
            if let Some(scope) = self.resolve_chain(f, offset, &chain, sep) {
                // `my_drv::type_id::create(...)` -> jump directly to `my_drv::new` (if declared) and `class my_drv`.
                if word == "create"
                    && chain.last().is_some_and(|(_, n)| n == "type_id")
                    && self.sym(scope).kind == SymKind::Class
                {
                    let mut out: Vec<SymRef> =
                        self.members(scope).into_iter().filter(|&r| self.sym(r).name == "new").take(1).collect();
                    if !out.contains(&scope) {
                        out.push(scope);
                    }
                    return out;
                }
                let mut hits: Vec<SymRef> = self
                    .members(scope)
                    .into_iter()
                    .filter(|&r| {
                        self.sym(r).name == word && (!in_type_clause || self.valid_type_clause_target(r, self_cls))
                    })
                    .collect();
                let extra: Vec<SymRef> = hits
                    .iter()
                    .filter_map(|&r| self.parent_of(r).map(|p| (p, self.sym(r).name.clone())))
                    .flat_map(|(p, n)| self.bodies_of_near(f, &self.sym(p).name.clone(), &n))
                    .collect();
                hits.extend(extra);
                if !hits.is_empty() {
                    // For hierarchical XMR instance segments (`tb_top.u_dut.u_core.sig`), when clicking `u_core`,
                    // include both the `Instance` declaration AND its target `Module`/`Interface` definition.
                    let inst_targets: Vec<SymRef> = hits
                        .iter()
                        .copied()
                        .filter(|&r| self.sym(r).kind == SymKind::Instance)
                        .filter_map(|r| self.target_of(r))
                        .filter(|t| !hits.contains(t))
                        .collect();
                    hits.extend(inst_targets);
                    return hits;
                }
            }
            // Unresolved receiver: any class/scope member of that name (or top-level type for `pkg::B`).
            let mut members: Vec<SymRef> = self
                .named(word)
                .iter()
                .copied()
                .filter(|&r| {
                    if in_type_clause && !self.valid_type_clause_target(r, self_cls) {
                        return false;
                    }
                    self.parent_of(r).is_some_and(|p| self.sym(p).kind.is_scope())
                        || self.sym(r).scope_class.is_some()
                        || (sep == Sep::Scope && self.sym(r).kind.is_type())
                })
                .collect();
            members.sort_by_key(|&r| self.proximity(f, r.0));
            if !members.is_empty() {
                return members;
            }
        }

        let vis: Vec<SymRef> = self
            .visible(f, offset)
            .into_iter()
            .filter(|&r| self.sym(r).name == word && (!in_type_clause || self.valid_type_clause_target(r, self_cls)))
            .collect();
        if let Some(&first) = vis.first() {
            let mut out = vec![first];
            if let Some(p) = self.parent_of(first).filter(|&p| self.sym(p).kind == SymKind::Class) {
                out.extend(self.bodies_of_near(f, &self.sym(p).name, word));
            }
            if in_type_clause && self.sym(first).kind == SymKind::Parameter {
                if let Some(def_ty) = &self.sym(first).type_name {
                    out.extend(
                        self.scopes_named_near(f, def_ty, &[SymKind::Class, SymKind::Interface, SymKind::Typedef])
                            .into_iter()
                            .take(1),
                    );
                }
            }
            return out;
        }

        // `bind <target_mod_or_path> <chk> <u_chk>(.port(target_internal_sig))`:
        // Expressions inside a `bind` argument list evaluate in the bound target module's scope!
        if chain.is_empty() && sep == Sep::None {
            if let Some(bind) = file.binds.iter().find(|b| b.start <= offset && offset <= b.end) {
                if bind.target_chain.len() == 1 && bind.target_chain[0] == word {
                    let mods =
                        self.scopes_named_near(f, word, &[SymKind::Module, SymKind::Interface, SymKind::Program]);
                    if !mods.is_empty() {
                        return mods;
                    }
                }
                let target_scopes: Vec<SymRef> = if bind.target_chain.len() == 1 {
                    self.scopes_named_near(
                        f,
                        &bind.target_chain[0],
                        &[SymKind::Module, SymKind::Interface, SymKind::Program],
                    )
                } else {
                    crate::collaterals::resolve_hier_path_in_ws(self, &bind.target_chain.join("."))
                        .into_iter()
                        .filter_map(|r| self.target_of(r))
                        .collect()
                };
                let mut bind_hits = Vec::new();
                for tsc in target_scopes.into_iter().take(2) {
                    for m in self.members(tsc) {
                        if self.sym(m).name == word {
                            bind_hits.push(m);
                        }
                    }
                }
                if !bind_hits.is_empty() {
                    return bind_hits;
                }
            }
        }

        // Anything else of that name; types and units in the closest repo/dir first.
        let mut all: Vec<SymRef> = self
            .named(word)
            .iter()
            .copied()
            .filter(|&r| !in_type_clause || self.valid_type_clause_target(r, self_cls))
            .collect();
        if all.is_empty() && in_type_clause {
            all = self.named(word).iter().copied().filter(|&r| Some(r) != self_cls).collect();
        }
        all.sort_by_key(|&r| {
            let s = self.sym(r);
            (
                !s.kind.is_type(),
                s.parent.is_some() && !matches!(self.parent_of(r).map(|p| self.sym(p).kind), Some(SymKind::Package)),
                self.proximity(f, r.0),
            )
        });
        all
    }

    /// Resolves named port connections (`.clk(sys_clk)`), parameter overrides (`#(.WIDTH(64))`),
    /// and named subroutine call arguments (`my_func(.arg(val))`).
    fn resolve_named_pin(&self, f: usize, offset: u32, word_start: usize, word: &str) -> Vec<SymRef> {
        let file = self.file(f);
        let text = &file.text;
        let b = text.as_bytes();

        // 1. Direct CST Instance containment: `.port_name(expr)` inside `mod_t #(...) u_inst ( ... )`.
        if let Some(inst_sym) =
            file.symbols.iter().find(|sy| sy.kind == SymKind::Instance && sy.start <= offset && offset <= sy.end)
        {
            if let Some(ty) = &inst_sym.type_name {
                let mut out = Vec::new();
                for target in self.resolve_scoped_type(
                    f,
                    inst_sym.type_scope.as_deref(),
                    ty,
                    &[SymKind::Module, SymKind::Interface, SymKind::Program, SymKind::Checker],
                ) {
                    for m in self.members(target) {
                        let ms = self.sym(m);
                        if ms.name == word && matches!(ms.kind, SymKind::Port | SymKind::Variable | SymKind::Modport) {
                            out.push(m);
                        }
                    }
                }
                if !out.is_empty() {
                    return out;
                }
            }
        }

        // 2. Walk back to unmatched `(` enclosing `.word` for `#(.PARAM(val))` or `func(.arg(val))`.
        let mut dot_pos = word_start;
        while dot_pos > 0 && matches!(b[dot_pos - 1], b' ' | b'\t') {
            dot_pos -= 1;
        }
        if dot_pos == 0 || b[dot_pos - 1] != b'.' {
            return Vec::new();
        }
        let mut i = dot_pos - 1;
        let mut paren_depth = 0i32;
        let mut open_paren = None;
        while i > 0 {
            i -= 1;
            match b[i] {
                b')' | b']' | b'}' => paren_depth += 1,
                b'(' | b'[' | b'{' => {
                    if paren_depth == 0 {
                        if b[i] == b'(' {
                            open_paren = Some(i);
                        }
                        break;
                    }
                    paren_depth -= 1;
                }
                _ => {}
            }
        }
        let Some(open_p) = open_paren else {
            return Vec::new();
        };
        let mut k = open_p;
        while k > 0 && b[k - 1].is_ascii_whitespace() {
            k -= 1;
        }
        if k > 0 && b[k - 1] == b'#' {
            // `#(.PARAM(val))` -> read `[pkg::]target_type` before `#`.
            let mut t_end = k - 1;
            while t_end > 0 && b[t_end - 1].is_ascii_whitespace() {
                t_end -= 1;
            }
            let mut t_start = t_end;
            while t_start > 0 && (is_ident_byte(b[t_start - 1]) || b[t_start - 1] == b':') {
                t_start -= 1;
            }
            if t_start < t_end {
                let raw = &text[t_start..t_end];
                let (sc, nm) = match raw.rsplit_once("::") {
                    Some((a, c)) => (Some(a.trim()), c.trim()),
                    None => (None, raw.trim()),
                };
                let mut out = Vec::new();
                for target in self.resolve_scoped_type(
                    f,
                    sc,
                    nm,
                    &[
                        SymKind::Module,
                        SymKind::Interface,
                        SymKind::Class,
                        SymKind::Program,
                        SymKind::Checker,
                        SymKind::Typedef,
                    ],
                ) {
                    for m in self.members(target) {
                        if self.sym(m).name == word && self.sym(m).kind == SymKind::Parameter {
                            out.push(m);
                        }
                    }
                }
                if !out.is_empty() {
                    return out;
                }
            }
        } else if k > 0 && is_ident_byte(b[k - 1]) {
            // `my_func(.arg(val))` -> resolve callee right before `(`.
            let mut c_start = k;
            while c_start > 0 && is_ident_byte(b[c_start - 1]) {
                c_start -= 1;
            }
            let mut out = Vec::new();
            for callee in self.definitions(f, c_start as u32) {
                if matches!(self.sym(callee).kind, SymKind::Function | SymKind::Task) {
                    for (ci, cs) in self.file(callee.0).children(Some(callee.1)) {
                        if cs.kind == SymKind::Port && cs.name == word {
                            out.push((callee.0, ci));
                        }
                    }
                }
            }
            if !out.is_empty() {
                return out;
            }
        }
        Vec::new()
    }

    /// Resolves non-identifier cross-file hyperlink targets at `offset`:
    /// 1. `` `include "path/to/file.svh" `` directives -> target header file
    /// 2. `uvm_config_db#(...)::set/get(..., "key", ...)` string keys -> matching `set`/`get` sites
    /// 3. UVM factory / `run_test("my_test")` / `+UVM_TESTNAME=my_test` strings -> target `class`/`module`
    pub fn resolve_special_jumps(&self, f: usize, offset: u32) -> Vec<JumpSpan> {
        let file = self.file(f);
        let text = &file.text;
        let off = (offset as usize).min(text.len());
        let line_start = text[..off].rfind('\n').map(|i| i + 1).unwrap_or(0);
        let line_end = text[off..].find('\n').map(|i| off + i).unwrap_or(text.len());
        let line_str = &text[line_start..line_end];

        // Ignore positions inside trailing `//` line comments.
        if let Some(cmt_rel) = find_line_comment_outside_quotes(line_str) {
            if off >= line_start + cmt_rel {
                return Vec::new();
            }
        }

        // 1. `` `include "hdr.svh" `` or `` `include <hdr.svh> ``
        let trimmed = line_str.trim_start();
        if let Some(rest) = trimmed.strip_prefix("`include") {
            let r = rest.trim_start();
            let inc_target = if let Some(q) = r.strip_prefix('"') {
                q.split('"').next()
            } else if let Some(q) = r.strip_prefix('<') {
                q.split('>').next()
            } else {
                None
            };
            if let Some(inc) = inc_target.map(str::trim).filter(|s| !s.is_empty()) {
                if let Some(target_f) = self.resolve_include_file(f, inc) {
                    return vec![(self.file(target_f).path.clone(), (0, 0), (0, 0))];
                }
            }
        }

        // 2. Enclosing double-quoted string literal `"..."` on this line.
        let Some((q_open, q_close)) = enclosing_quoted_string(line_str, off - line_start) else {
            return Vec::new();
        };
        let lit = &line_str[q_open + 1..q_close];
        if lit.is_empty() {
            return Vec::new();
        }

        // Context window back to the previous `;` (within 3 lines) for multi-line `uvm_config_db` calls.
        let raw_ctx_start = text[..line_start].rmatch_indices('\n').nth(1).map(|(i, _)| i + 1).unwrap_or(0);
        let ctx_start =
            text[raw_ctx_start..line_start].rfind(';').map(|i| raw_ctx_start + i + 1).unwrap_or(raw_ctx_start);
        let ctx_window = &text[ctx_start..line_end];

        if ctx_window.contains("uvm_config_db") {
            let cur_is_set = ctx_window.contains("::set");
            let cur_is_get = ctx_window.contains("::get");
            let needle = format!("\"{lit}\"");
            type RankedJump = ((u8, (u8, usize, u8), u32), JumpSpan);
            let mut hits: Vec<RankedJump> = Vec::new();

            for (fi, fx_opt) in self.files.iter().enumerate() {
                let Some(fx) = fx_opt else { continue };
                if !fx.text.contains("uvm_config_db") || !fx.text.contains(&needle) {
                    continue;
                }
                for (m_off, _) in fx.text.match_indices(&needle) {
                    let ls = fx.text[..m_off].rfind('\n').map(|i| i + 1).unwrap_or(0);
                    let le = fx.text[m_off..].find('\n').map(|i| m_off + i).unwrap_or(fx.text.len());
                    if let Some(c_rel) = find_line_comment_outside_quotes(&fx.text[ls..le]) {
                        if m_off >= ls + c_rel {
                            continue;
                        }
                    }
                    let raw_cs = fx.text[..ls].rmatch_indices('\n').nth(1).map(|(i, _)| i + 1).unwrap_or(0);
                    let cs = fx.text[raw_cs..ls].rfind(';').map(|i| raw_cs + i + 1).unwrap_or(raw_cs);
                    let win = &fx.text[cs..le];
                    if !win.contains("uvm_config_db") {
                        continue;
                    }
                    let hit_is_set = win.contains("::set");
                    let hit_is_get = win.contains("::get");
                    let is_self = fi == f && m_off == line_start + q_open;
                    let dir_rank = if is_self {
                        2
                    } else if (cur_is_get && hit_is_set) || (cur_is_set && hit_is_get) {
                        0
                    } else {
                        1
                    };
                    let p0 = fx.position((m_off + 1) as u32);
                    let p1 = fx.position((m_off + 1 + lit.len()) as u32);
                    hits.push(((dir_rank, self.proximity(f, fi), p0.0), (fx.path.clone(), p0, p1)));
                }
            }
            hits.sort_by_key(|h| h.0);
            if !hits.is_empty() {
                return hits.into_iter().map(|(_, jump)| jump).collect();
            }
        }

        // 3. Dotted / slash-separated HDL XMR paths in strings (`uvm_hdl_read("tb_top.u_dut.u_core.reg_q", ...)`).
        if (lit.contains('.') || lit.contains('/')) && !lit.contains(' ') {
            // Slice up to the segment containing the cursor so clicking `u_dut` inside `"tb_top.u_dut.sig"` jumps to `u_dut`.
            let rel_in_lit = (off - line_start).saturating_sub(q_open + 1).min(lit.len());
            let seg_end = lit[rel_in_lit..].find(['.', '/']).map(|i| rel_in_lit + i).unwrap_or(lit.len());
            let prefix_path = &lit[..seg_end];
            let valid_hier = prefix_path.split(['.', '/']).filter(|s| !s.is_empty() && *s != "$root").all(|seg| {
                let base = seg.split('[').next().unwrap_or(seg);
                !base.is_empty() && base.bytes().all(is_ident_byte) && !base.bytes().next().unwrap().is_ascii_digit()
            });
            if valid_hier {
                let xmr_hits = crate::collaterals::resolve_hier_path_in_ws(self, prefix_path);
                if !xmr_hits.is_empty() {
                    return xmr_hits
                        .into_iter()
                        .take(16)
                        .map(|r| {
                            let s = self.sym(r);
                            let tf = self.file(r.0);
                            (tf.path.clone(), tf.position(s.sel_start), tf.position(s.sel_end))
                        })
                        .collect();
                }
            }
        }

        // 4. UVM factory type strings / `run_test("axi_test")` / `+UVM_TESTNAME=axi_test`.
        let cand_ident = lit.strip_prefix("+UVM_TESTNAME=").unwrap_or(lit).trim();
        let valid_ident = !cand_ident.is_empty()
            && cand_ident.bytes().all(is_ident_byte)
            && !cand_ident.bytes().next().unwrap().is_ascii_digit();
        if valid_ident {
            let targets = self.scopes_named_near(
                f,
                cand_ident,
                &[SymKind::Class, SymKind::Module, SymKind::Interface, SymKind::Program],
            );
            if !targets.is_empty() {
                return targets
                    .into_iter()
                    .take(16)
                    .map(|r| {
                        let s = self.sym(r);
                        let tf = self.file(r.0);
                        (tf.path.clone(), tf.position(s.sel_start), tf.position(s.sel_end))
                    })
                    .collect();
            }
        }
        Vec::new()
    }
}

fn find_line_comment_outside_quotes(line: &str) -> Option<usize> {
    let b = line.as_bytes();
    let mut i = 0;
    let mut in_q = false;
    while i < b.len() {
        if in_q {
            if b[i] == b'\\' && i + 1 < b.len() {
                i += 2;
                continue;
            }
            if b[i] == b'"' {
                in_q = false;
            }
        } else if b[i] == b'"' {
            in_q = true;
        } else if i + 1 < b.len() && b[i] == b'/' && b[i + 1] == b'/' {
            return Some(i);
        }
        i += 1;
    }
    None
}

fn enclosing_quoted_string(line: &str, rel_off: usize) -> Option<(usize, usize)> {
    let b = line.as_bytes();
    let mut i = 0;
    while i < b.len() {
        if b[i] == b'"' {
            let open = i;
            i += 1;
            while i < b.len() {
                if b[i] == b'\\' && i + 1 < b.len() {
                    i += 2;
                    continue;
                }
                if b[i] == b'"' {
                    let close = i;
                    if open <= rel_off && rel_off <= close {
                        return Some((open, close));
                    }
                    break;
                }
                i += 1;
            }
        }
        i += 1;
    }
    None
}

fn chain_start_offset(text: &str, s: usize) -> usize {
    let b = text.as_bytes();
    let skip_ws = |mut j: usize| {
        while j > 0 && matches!(b[j - 1], b' ' | b'\t') {
            j -= 1;
        }
        j
    };
    let mut i = s;
    loop {
        let mut j = skip_ws(i);
        if j >= 2 && &b[j - 2..j] == b"::" {
            j -= 2;
        } else if j >= 1 && b[j - 1] == b'.' {
            j -= 1;
        } else {
            break;
        }
        let mut k = skip_ws(j);
        while k > 0 && matches!(b[k - 1], b')' | b']') {
            let (open, close) = if b[k - 1] == b')' { (b'(', b')') } else { (b'[', b']') };
            let mut depth = 0i32;
            let mut m = k;
            while m > 0 {
                m -= 1;
                if b[m] == close {
                    depth += 1;
                } else if b[m] == open {
                    depth -= 1;
                    if depth == 0 {
                        break;
                    }
                }
            }
            k = skip_ws(m);
            if k > 0 && b[k - 1] == b'#' {
                k = skip_ws(k - 1);
            }
        }
        let end = k;
        while k > 0 && is_ident_byte(b[k - 1]) {
            k -= 1;
        }
        if k == end {
            break;
        }
        i = k;
    }
    i
}

/// Returns true if byte `pos` sits right after `extends` or `implements` (including
/// comma-separated interface lists `implements I1, I2`).
pub(super) fn is_type_clause_before(text: &str, pos: usize) -> bool {
    let b = text.as_bytes();
    let mut i = pos.min(b.len());
    let mut expect_prior_type = false;
    loop {
        while i > 0 && matches!(b[i - 1], b' ' | b'\t' | b'\r' | b'\n') {
            i -= 1;
        }
        if expect_prior_type && i > 0 && b[i - 1] == b')' {
            let mut depth = 0i32;
            while i > 0 {
                i -= 1;
                if b[i] == b')' {
                    depth += 1;
                } else if b[i] == b'(' {
                    depth -= 1;
                    if depth == 0 {
                        break;
                    }
                }
            }
            while i > 0 && matches!(b[i - 1], b' ' | b'\t' | b'#') {
                i -= 1;
            }
        }
        let end = i;
        while i > 0 && (is_ident_byte(b[i - 1]) || b[i - 1] == b':') {
            i -= 1;
        }
        if i < end {
            let kw = &text[i..end];
            if !expect_prior_type && matches!(kw, "extends" | "implements") {
                return true;
            }
            if expect_prior_type {
                expect_prior_type = false;
                continue;
            }
        } else if !expect_prior_type && i > 0 && b[i - 1] == b',' {
            i -= 1;
            expect_prior_type = true;
            continue;
        }
        return false;
    }
}

/// If byte `s` lies in the `extends`/`implements` header of an enclosing class,
/// returns that class so `class Foo extends pkg::Foo` never resolves to itself.
fn enclosing_header_class(file: &FileIndex, f: usize, s: usize) -> Option<SymRef> {
    let off = s as u32;
    for i in file.enclosing(off).into_iter().rev() {
        let sym = &file.symbols[i as usize];
        if sym.kind == SymKind::Class && s >= sym.sel_end as usize {
            let between = &file.text[sym.sel_end as usize..s.min(file.text.len())];
            let mut depth = 0i32;
            let mut seen_header_semi = false;
            for ch in between.bytes() {
                match ch {
                    b'(' => depth += 1,
                    b')' => depth -= 1,
                    b';' if depth <= 0 => {
                        seen_header_semi = true;
                        break;
                    }
                    _ => {}
                }
            }
            if !seen_header_semi {
                return Some((f, i));
            }
        }
    }
    None
}

/// Separator preceding a member/scope token in a qualified chain (`::` or `.`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Sep {
    None,
    Dot,
    Scope,
}

/// The separator right before byte `s` (skipping spaces): `.` or `::`.
pub fn chain_sep(text: &str, s: usize) -> Sep {
    let b = text.as_bytes();
    let mut i = s;
    while i > 0 && b[i - 1] == b' ' {
        i -= 1;
    }
    if i >= 2 && &b[i - 2..i] == b"::" {
        Sep::Scope
    } else if i >= 1 && b[i - 1] == b'.' {
        Sep::Dot
    } else {
        Sep::None
    }
}

/// The receiver chain before byte `s`: for `a.b().c::d|` gives
/// `[(None,a), (Dot,b), (Dot,c)]`, each part with the separator before it
/// (the one before `s` is `chain_sep`). Empty when nothing precedes.
pub fn chain_before(text: &str, s: usize) -> Vec<(Sep, String)> {
    let b = text.as_bytes();
    let skip_ws = |mut j: usize| {
        while j > 0 && matches!(b[j - 1], b' ' | b'\t') {
            j -= 1;
        }
        j
    };
    // Parts right to left, each with the separator after it.
    let mut parts: Vec<(String, Sep)> = Vec::new();
    let mut i = s;
    loop {
        let mut j = skip_ws(i);
        let sep = if j >= 2 && &b[j - 2..j] == b"::" {
            j -= 2;
            Sep::Scope
        } else if j >= 1 && b[j - 1] == b'.' {
            j -= 1;
            Sep::Dot
        } else {
            break;
        };
        let mut k = skip_ws(j);
        // Skip a call's parentheses, an index or a parameter list.
        while k > 0 && matches!(b[k - 1], b')' | b']') {
            let (open, close) = if b[k - 1] == b')' { (b'(', b')') } else { (b'[', b']') };
            let mut depth = 0;
            let mut m = k;
            while m > 0 {
                m -= 1;
                if b[m] == close {
                    depth += 1;
                } else if b[m] == open {
                    depth -= 1;
                    if depth == 0 {
                        break;
                    }
                }
            }
            k = skip_ws(m);
            if k > 0 && b[k - 1] == b'#' {
                k = skip_ws(k - 1);
            }
        }
        let end = k;
        while k > 0 && is_ident_byte(b[k - 1]) {
            k -= 1;
        }
        if k == end {
            break;
        }
        parts.push((text[k..end].to_string(), sep));
        i = k;
    }
    parts.reverse();
    let mut out = Vec::with_capacity(parts.len());
    let mut before = Sep::None;
    for (name, after) in parts {
        out.push((before, name));
        before = after;
    }
    out
}
