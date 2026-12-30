//! `` `define `` parsing, macro argument collection, expansion, stringification, and token pasting.

use std::collections::VecDeque;
use std::rc::Rc;
use std::sync::Arc;

use sv_lexer::Kind;

use crate::{empty, is_directive_name, lex_to_t, Frame, Macro, MacroArg, MacroDef, Origin, Preprocessor, TokenWs, T};

pub(super) struct ParsedArgs {
    tokens: Vec<Vec<T>>,
    pub(super) end_origin: Origin,
    arg_delims: Vec<Origin>,
}

enum ObjectTextErr {
    NotObject,
    BudgetExceeded,
}

struct QuoteCtx<'a> {
    use_tok: &'a T,
    steps: usize,
    bytes: usize,
    prot: Option<u32>,
    active: Vec<String>,
    depth: u32,
}

impl Preprocessor {
    // ---- `define ----------------------------------------------------------

    pub(super) fn directive_define(&mut self, d: &T) {
        let Some(name) = self.line_next() else {
            self.diag(d.origin, "`define without a name".into());
            return;
        };
        if is_directive_name(&name.text) {
            self.diag(name.origin, format!("`{} is a directive and cannot be a macro name", name.text));
        }
        let mut params = None;
        if self.line_peek().is_some_and(|t| &*t.text == "(" && !t.space_before) {
            self.line_next();
            let mut list = Vec::new();
            while let Some(p) = self.line_next() {
                if &*p.text == ")" {
                    break;
                }
                if &*p.text == "," {
                    continue;
                }
                let mut default = None;
                if self.line_peek().is_some_and(|t| &*t.text == "=") {
                    self.line_next();
                    let mut toks = Vec::new();
                    let mut depth = 0i32;
                    let mut in_macro_quote = false;
                    while let Some(t) = self.line_peek() {
                        if t.kind == Kind::MacroQuote {
                            in_macro_quote = !in_macro_quote;
                        } else if !in_macro_quote {
                            let s = &*t.text;
                            if depth == 0 && (s == "," || s == ")") {
                                break;
                            }
                            if matches!(s, "(" | "[" | "{" | "'{") {
                                depth += 1;
                            } else if matches!(s, ")" | "]" | "}") {
                                depth -= 1;
                            }
                        }
                        toks.push(self.line_next().unwrap());
                    }
                    default = Some(toks);
                }
                list.push((p.text.to_string(), default));
            }
            params = Some(list);
        }
        let body = self.rest_of_line();
        // Macro text shall not split a string literal (IEEE 1800-2023 22.5.1): a string that
        // opens in the body must close in it.
        if let Some(t) = body.iter().find(|t| t.kind == Kind::Unknown && t.text.starts_with('"')) {
            self.diag(t.origin, format!("unterminated string literal in the text of macro `{}", name.text));
        }
        if self.top_level(d) {
            self.out.macro_defs.push(MacroDef {
                name: name.text.clone(),
                origin: d.origin,
                name_origin: name.origin,
                params: params.as_ref().map(|ps| ps.iter().map(|(n, _)| Arc::from(n.as_str())).collect()),
                body: body.iter().map(|t| (t.kind, t.text.clone(), t.origin)).collect(),
            });
        }
        self.macros.insert(name.text.to_string(), Rc::new(Macro { params, body }));
    }

    // ---- macro expansion --------------------------------------------------

    /// A directive written in the source text itself: not from a macro
    /// body, nor in the arguments of a macro being expanded.
    pub(super) fn top_level(&self, t: &T) -> bool {
        !t.from_macro && self.expanding == 0 && self.frames.last().is_some_and(|f| f.file.is_some())
    }

    pub(super) fn expand(
        &mut self,
        use_tok: &T,
        name: &str,
        m: &Macro,
        capture_use: bool,
    ) -> (Option<Origin>, Vec<MacroArg>) {
        self.expanding += 1;
        let res = self.expand_inner(use_tok, name, m, capture_use);
        self.expanding -= 1;
        res
    }

    fn expand_inner(
        &mut self,
        use_tok: &T,
        name: &str,
        m: &Macro,
        capture_use: bool,
    ) -> (Option<Origin>, Vec<MacroArg>) {
        if self.expansion_budget_exceeded {
            return (None, Vec::new());
        }
        if self.frames.iter().any(|f| f.macro_name.as_deref() == Some(name)) {
            self.diag(use_tok.origin, format!("recursive use of macro `{name}"));
            return (None, Vec::new());
        }
        let (call_end_origin, recorded_args, args) = match &m.params {
            None => {
                let end = capture_use.then_some(Origin {
                    file: use_tok.origin.file,
                    offset: use_tok.origin.offset + use_tok.text.len() as u32,
                });
                (end, Vec::new(), Vec::new())
            }
            Some(params) => {
                let Some(parsed) = self.actual_args(use_tok, name) else { return (None, Vec::new()) };
                let recorded = if capture_use { self.build_macro_args(&parsed) } else { Vec::new() };
                let end = Some(parsed.end_origin);
                let actuals = parsed.tokens;
                let mut out = Vec::with_capacity(params.len());
                for (k, (_, default)) in params.iter().enumerate() {
                    match actuals.get(k) {
                        Some(a) if !a.is_empty() => out.push(a.clone()),
                        _ => match default {
                            Some(d) => out.push(d.clone()),
                            None if actuals.get(k).is_some() => out.push(Vec::new()),
                            None => {
                                self.diag(use_tok.origin, format!("too few arguments to macro `{name}"));
                                out.push(Vec::new());
                            }
                        },
                    }
                }
                if actuals.len() > params.len() && !(params.is_empty() && actuals.len() == 1 && actuals[0].is_empty()) {
                    self.diag(use_tok.origin, format!("too many arguments to macro `{name}"));
                }
                (end, recorded, out)
            }
        };
        // Macros used inside an argument are expanded before substitution.
        let mut expanded_args = Vec::with_capacity(args.len());
        for a in args {
            if self.expansion_budget_exceeded {
                return (call_end_origin, recorded_args);
            }
            if a.iter().any(|t| t.kind == Kind::Directive) {
                expanded_args.push(self.expand_list(a));
            } else {
                expanded_args.push(a);
            }
        }
        if self.expansion_budget_exceeded {
            return (call_end_origin, recorded_args);
        }
        let names: Vec<&str> =
            m.params.as_ref().map(|p| p.iter().map(|(n, _)| n.as_str()).collect()).unwrap_or_default();
        let remaining = self.opts.max_expanded_tokens.saturating_sub(self.expanded_tokens);
        let Some((mut toks, quote_steps_used)) =
            self.substitute(use_tok, name, &m.body, &names, &expanded_args, remaining)
        else {
            self.trip_expansion_budget(use_tok.origin);
            return (call_end_origin, recorded_args);
        };
        let cost = toks.len().max(1).saturating_add(quote_steps_used);
        if self.expanded_tokens.saturating_add(cost) > self.opts.max_expanded_tokens {
            self.trip_expansion_budget(use_tok.origin);
            return (call_end_origin, recorded_args);
        }
        self.expanded_tokens += cost;
        // The expansion's first token takes the use's spacing when the use is
        // itself inside an expansion, none at the top level.
        let nested = use_tok.from_macro;
        if let Some(first) = toks.first_mut() {
            first.ws = if nested { use_tok.ws.clone() } else { TokenWs::Empty };
            first.space_before = nested && use_tok.space_before;
        }
        self.frames.push(Frame::new(toks, Some(Arc::from(name)), None));
        (call_end_origin, recorded_args)
    }

    fn trip_expansion_budget(&mut self, origin: Origin) {
        if !self.expansion_budget_exceeded {
            self.expansion_budget_exceeded = true;
            self.diag(
                origin,
                format!("macro expansion token budget exceeded (limit {})", self.opts.max_expanded_tokens),
            );
        }
        while self.frames.last().is_some_and(|f| f.macro_name.is_some()) {
            self.frames.pop();
        }
    }

    pub(super) fn build_macro_args(&self, parsed: &ParsedArgs) -> Vec<MacroArg> {
        if parsed.tokens.len() == 1 && parsed.tokens[0].is_empty() {
            return Vec::new();
        }
        let mut out = Vec::with_capacity(parsed.tokens.len());
        for (toks, &delim) in parsed.tokens.iter().zip(&parsed.arg_delims) {
            let Some(first) = toks.first() else {
                out.push(MacroArg { text: empty(), origin: delim, end: delim.offset });
                continue;
            };
            let last = toks.last().expect("non-empty");
            let end = last.origin.offset + last.text.len() as u32;
            let text: Arc<str> = if !first.from_macro
                && !last.from_macro
                && first.origin.file == last.origin.file
                && (first.origin.file as usize) < self.sources.len()
            {
                let src = &self.sources[first.origin.file as usize];
                let start = first.origin.offset as usize;
                let stop = end as usize;
                if start <= stop && stop <= src.len() && src.is_char_boundary(start) && src.is_char_boundary(stop) {
                    Arc::from(&src[start..stop])
                } else {
                    Arc::from(join_arg_tokens(&self.sources, toks))
                }
            } else {
                Arc::from(join_arg_tokens(&self.sources, toks))
            };
            out.push(MacroArg { text, origin: first.origin, end });
        }
        out
    }

    /// Fully expands a token list on its own (a macro argument), keeping
    /// the recursion guard of the expansions in progress. The macro whose
    /// argument this is is not one of them: an argument is text of the place
    /// that uses the macro, so `` `MAX(a, `MAX(b, c)) `` is not recursion.
    fn expand_list(&mut self, toks: Vec<T>) -> Vec<T> {
        let saved = std::mem::take(&mut self.frames);
        for f in saved.iter().filter(|f| f.macro_name.is_some()) {
            self.frames.push(Frame {
                toks: VecDeque::new(),
                macro_name: f.macro_name.clone(),
                file: None,
                line_override: None,
                protected_region: f.protected_region,
            });
        }
        let file = saved.iter().rev().find_map(|f| f.file);
        self.frames.push(Frame::new(toks, None, file));
        let mut out = Vec::new();
        while !self.expansion_budget_exceeded {
            let Some(t) = self.next() else { break };
            out.push(t);
        }
        self.frames = saved;
        out
    }

    /// Reads `( a, b, ... )` after a macro use: arguments split at top-level commas.
    pub(super) fn actual_args(&mut self, use_tok: &T, name: &str) -> Option<ParsedArgs> {
        if !self.raw_peek().is_some_and(|t| &*t.text == "(") {
            self.diag(use_tok.origin, format!("macro `{name} needs arguments"));
            return None;
        }
        self.raw_next();
        let mut args = vec![Vec::new()];
        let mut arg_delims = Vec::new();
        let mut depth = 0i32;
        let mut in_macro_quote = false;
        let rparen_origin;
        loop {
            let Some(t) = self.raw_next() else {
                self.diag(use_tok.origin, format!("unterminated arguments to macro `{name}"));
                return None;
            };
            if t.kind == Kind::MacroQuote {
                in_macro_quote = !in_macro_quote;
            } else if !in_macro_quote {
                match &*t.text {
                    ")" if depth == 0 => {
                        arg_delims.push(t.origin);
                        rparen_origin = t.origin;
                        break;
                    }
                    "," if depth == 0 => {
                        arg_delims.push(t.origin);
                        args.push(Vec::new());
                        continue;
                    }
                    "(" | "[" | "{" | "'{" => depth += 1,
                    ")" | "]" | "}" => depth -= 1,
                    _ => {}
                }
            }
            args.last_mut().unwrap().push(t);
        }
        let end_origin = Origin { file: rparen_origin.file, offset: rparen_origin.offset + 1 };
        Some(ParsedArgs { tokens: args, end_origin, arg_delims })
    }

    /// The text an object-like macro expands to, with the macros it uses
    /// expanded and pastes removed (for a use inside `" ... `"), along with any
    /// originating protected region index. Enforces `step_budget` and `byte_budget`
    /// so exponential object-macro DAGs cannot cause OOM/hang inside stringification.
    fn object_text(
        &self,
        name: &str,
        depth: u32,
        step_budget: &mut usize,
        byte_budget: &mut usize,
    ) -> Result<(String, Option<u32>), ObjectTextErr> {
        let m = self.macros.get(name).ok_or(ObjectTextErr::NotObject)?;
        if m.params.is_some() || depth > 16 {
            return Err(ObjectTextErr::NotObject);
        }
        let mut s = String::new();
        let mut prot = None;
        for (i, t) in m.body.iter().enumerate() {
            if *step_budget == 0 {
                return Err(ObjectTextErr::BudgetExceeded);
            }
            *step_budget -= 1;
            prot = self.merge_protected_region(prot, t.protected_region);
            if t.kind == Kind::MacroPaste {
                continue;
            }
            if i > 0 {
                let ws = t.ws.as_str(&self.sources);
                if *byte_budget < ws.len() {
                    return Err(ObjectTextErr::BudgetExceeded);
                }
                *byte_budget -= ws.len();
                s.push_str(ws);
            }
            match t.kind {
                Kind::MacroEscapedQuote | Kind::MacroQuote => {
                    if *byte_budget < 2 {
                        return Err(ObjectTextErr::BudgetExceeded);
                    }
                    *byte_budget -= 2;
                    s.push_str("\\\"");
                }
                Kind::TripleQuotedString if t.text.len() >= 6 => {
                    if !push_escaped_triple_quoted(&mut s, &t.text[3..t.text.len() - 3], byte_budget) {
                        return Err(ObjectTextErr::BudgetExceeded);
                    }
                }
                Kind::StringLiteral if t.text.len() >= 2 => {
                    if *byte_budget < 4 {
                        return Err(ObjectTextErr::BudgetExceeded);
                    }
                    *byte_budget -= 4;
                    s.push_str("\\\"");
                    if !push_escaped_str_body(&mut s, &t.text[1..t.text.len() - 1], byte_budget) {
                        return Err(ObjectTextErr::BudgetExceeded);
                    }
                    s.push_str("\\\"");
                }
                Kind::Directive => {
                    let (sub, sub_prot) = self.object_text(&t.text[1..], depth + 1, step_budget, byte_budget)?;
                    prot = self.merge_protected_region(prot, sub_prot);
                    s.push_str(&sub);
                }
                _ => {
                    if *byte_budget < t.text.len() {
                        return Err(ObjectTextErr::BudgetExceeded);
                    }
                    *byte_budget -= t.text.len();
                    s.push_str(&t.text);
                }
            }
        }
        Ok((s, prot))
    }

    fn substitute(
        &self,
        use_tok: &T,
        macro_name: &str,
        body: &[T],
        names: &[&str],
        args: &[Vec<T>],
        max_tokens: usize,
    ) -> Option<(Vec<T>, usize)> {
        let mut ctx = QuoteCtx {
            use_tok,
            steps: max_tokens,
            bytes: max_tokens.saturating_mul(64).max(4096),
            prot: None,
            active: vec![macro_name.to_string()],
            depth: 0,
        };
        let out = self.substitute_inner(body, names, args, max_tokens, &mut ctx)?;
        let quote_steps_used = max_tokens.saturating_sub(ctx.steps);
        Some((out, quote_steps_used))
    }

    fn bind_quote_call_arg(
        &self,
        raw_arg: &[T],
        names: &[&str],
        args: &[Vec<T>],
        ctx: &mut QuoteCtx<'_>,
    ) -> Option<Vec<T>> {
        let param = |s: &str| names.iter().position(|n| *n == s);
        let mut out = Vec::with_capacity(raw_arg.len());
        for t in raw_arg {
            if ctx.steps == 0 {
                return None;
            }
            ctx.steps -= 1;
            ctx.prot = self.merge_protected_region(ctx.prot, t.protected_region);
            if t.kind == Kind::MacroPaste {
                continue;
            }
            if matches!(t.kind, Kind::Identifier | Kind::Keyword) {
                if let Some(k) = param(&t.text) {
                    for (n, a) in args[k].iter().enumerate() {
                        if ctx.steps == 0 {
                            return None;
                        }
                        ctx.steps -= 1;
                        ctx.prot = self.merge_protected_region(ctx.prot, a.protected_region);
                        let mut c = a.clone();
                        if n == 0 {
                            c.ws = t.ws.clone();
                            c.space_before = t.space_before;
                        }
                        out.push(c);
                    }
                    continue;
                }
            }
            if (t.kind == Kind::StringLiteral && t.text.len() >= 2)
                || (t.kind == Kind::TripleQuotedString && t.text.len() >= 6)
            {
                let delim = if t.kind == Kind::TripleQuotedString { "\"\"\"" } else { "\"" };
                let inner = &t.text[delim.len()..t.text.len() - delim.len()];
                let substituted = self.bind_params_in_str_literal(inner, delim, names, args, ctx)?;
                let mut c = t.clone();
                c.text = Arc::from(substituted);
                out.push(c);
                continue;
            }
            out.push(t.clone());
        }
        Some(out)
    }

    fn bind_params_in_str_literal(
        &self,
        inner: &str,
        delim: &str,
        names: &[&str],
        args: &[Vec<T>],
        ctx: &mut QuoteCtx<'_>,
    ) -> Option<String> {
        let param = |s: &str| names.iter().position(|n| *n == s);
        let delim_bytes = delim.len() * 2;
        if ctx.bytes < delim_bytes {
            return None;
        }
        ctx.bytes -= delim_bytes;
        let mut s = String::with_capacity(inner.len() + delim_bytes);
        s.push_str(delim);
        let raw = inner.as_bytes();
        let mut p = 0;
        while p < raw.len() {
            if ctx.steps == 0 {
                return None;
            }
            ctx.steps -= 1;
            if inner[p..].starts_with("`\\`\"") {
                if ctx.bytes < 4 {
                    return None;
                }
                ctx.bytes -= 4;
                s.push_str(&inner[p..p + 4]);
                p += 4;
                continue;
            }
            if inner[p..].starts_with("`\\\"") {
                if ctx.bytes < 3 {
                    return None;
                }
                ctx.bytes -= 3;
                s.push_str(&inner[p..p + 3]);
                p += 3;
                continue;
            }
            if inner[p..].starts_with("``") {
                p += 2;
                continue;
            }
            if inner[p..].starts_with("`\"") {
                if ctx.bytes < 2 {
                    return None;
                }
                ctx.bytes -= 2;
                s.push_str("`\"");
                p += 2;
                continue;
            }
            if raw[p] == b'\\' && p + 1 < raw.len() && raw[p + 1] != b'`' {
                let next_len = inner[p + 1..].chars().next().map_or(1, char::len_utf8);
                let slice = &inner[p..p + 1 + next_len];
                if ctx.bytes < slice.len() {
                    return None;
                }
                ctx.bytes -= slice.len();
                s.push_str(slice);
                p += 1 + next_len;
                continue;
            }
            if is_ident_start_byte(raw[p]) {
                let start = p;
                while p < raw.len() && is_ident_cont_byte(raw[p]) {
                    p += 1;
                }
                let word = &inner[start..p];
                if let Some(k) = param(word) {
                    for (idx, a) in args[k].iter().enumerate() {
                        if ctx.steps == 0 {
                            return None;
                        }
                        ctx.steps -= 1;
                        ctx.prot = self.merge_protected_region(ctx.prot, a.protected_region);
                        if idx > 0 {
                            let sep = if !a.ws.is_empty() {
                                a.ws.as_str(&self.sources)
                            } else if a.space_before {
                                " "
                            } else {
                                ""
                            };
                            if ctx.bytes < sep.len() {
                                return None;
                            }
                            ctx.bytes -= sep.len();
                            s.push_str(sep);
                        }
                        if ctx.bytes < a.text.len() {
                            return None;
                        }
                        ctx.bytes -= a.text.len();
                        s.push_str(&a.text);
                    }
                } else {
                    if ctx.bytes < word.len() {
                        return None;
                    }
                    ctx.bytes -= word.len();
                    s.push_str(word);
                }
                continue;
            }
            let ch = inner[p..].chars().next().unwrap();
            let ch_len = ch.len_utf8();
            if ctx.bytes < ch_len {
                return None;
            }
            ctx.bytes -= ch_len;
            s.push(ch);
            p += ch_len;
        }
        s.push_str(delim);
        Some(s)
    }

    fn expand_nested_fn_in_quote(
        &self,
        mname: &str,
        target: &Macro,
        bound_args: Vec<Vec<T>>,
        leading_ws: &str,
        s: &mut String,
        ctx: &mut QuoteCtx<'_>,
    ) -> Result<(), ObjectTextErr> {
        let Some(params) = &target.params else {
            return Err(ObjectTextErr::NotObject);
        };
        if ctx.depth >= 32
            || ctx.active.iter().any(|a| a == mname)
            || self.frames.iter().any(|f| f.macro_name.as_deref() == Some(mname))
        {
            return Err(ObjectTextErr::NotObject);
        }
        if ctx.steps == 0 {
            return Err(ObjectTextErr::BudgetExceeded);
        }
        ctx.steps -= 1;
        let mut final_args = Vec::with_capacity(params.len());
        for (k, (_, default)) in params.iter().enumerate() {
            match bound_args.get(k) {
                Some(a) if !a.is_empty() => final_args.push(a.clone()),
                _ => match default {
                    Some(d) => final_args.push(d.clone()),
                    None => final_args.push(Vec::new()),
                },
            }
        }
        let target_names: Vec<&str> = params.iter().map(|(n, _)| n.as_str()).collect();
        ctx.active.push(mname.to_string());
        ctx.depth += 1;
        let sub = self.substitute_inner(&target.body, &target_names, &final_args, ctx.steps, ctx);
        ctx.depth -= 1;
        ctx.active.pop();
        let Some(expanded) = sub else {
            return Err(ObjectTextErr::BudgetExceeded);
        };
        if ctx.steps < expanded.len() {
            return Err(ObjectTextErr::BudgetExceeded);
        }
        ctx.steps -= expanded.len();
        if ctx.bytes < leading_ws.len() {
            return Err(ObjectTextErr::BudgetExceeded);
        }
        ctx.bytes -= leading_ws.len();
        s.push_str(leading_ws);
        ctx.depth += 1;
        let res = self.stringify_expanded_tokens(&expanded, true, s, ctx);
        ctx.depth -= 1;
        res
    }

    fn stringify_expanded_tokens(
        &self,
        tokens: &[T],
        strip_first_ws: bool,
        s: &mut String,
        ctx: &mut QuoteCtx<'_>,
    ) -> Result<(), ObjectTextErr> {
        let mut idx = 0;
        while idx < tokens.len() {
            let t = &tokens[idx];
            ctx.prot = self.merge_protected_region(ctx.prot, t.protected_region);
            let ws = if idx == 0 && strip_first_ws { "" } else { t.ws.as_str(&self.sources) };
            if t.kind == Kind::Directive {
                let mname = &t.text[1..];
                if let Some(target) = self.macros.get(mname) {
                    if target.params.is_some() {
                        if let Some((raw_args, next_idx)) = parse_body_call_args(tokens, idx) {
                            match self.expand_nested_fn_in_quote(mname, target, raw_args, ws, s, ctx) {
                                Ok(()) => {
                                    idx = next_idx;
                                    continue;
                                }
                                Err(ObjectTextErr::BudgetExceeded) => return Err(ObjectTextErr::BudgetExceeded),
                                Err(ObjectTextErr::NotObject) => {}
                            }
                        }
                    } else {
                        match self.object_text(mname, ctx.depth, &mut ctx.steps, &mut ctx.bytes) {
                            Ok((obj, obj_prot)) => {
                                ctx.prot = self.merge_protected_region(ctx.prot, obj_prot);
                                if ctx.bytes < ws.len() {
                                    return Err(ObjectTextErr::BudgetExceeded);
                                }
                                ctx.bytes -= ws.len();
                                s.push_str(ws);
                                s.push_str(&obj);
                                idx += 1;
                                continue;
                            }
                            Err(ObjectTextErr::BudgetExceeded) => return Err(ObjectTextErr::BudgetExceeded),
                            Err(ObjectTextErr::NotObject) => {}
                        }
                    }
                }
            }
            if !push_quote_token(s, ws, t, &mut ctx.steps, &mut ctx.bytes) {
                return Err(ObjectTextErr::BudgetExceeded);
            }
            idx += 1;
        }
        Ok(())
    }

    fn substitute_inner(
        &self,
        body: &[T],
        names: &[&str],
        args: &[Vec<T>],
        max_tokens: usize,
        ctx: &mut QuoteCtx<'_>,
    ) -> Option<Vec<T>> {
        let use_tok = ctx.use_tok;
        let origin = use_tok.origin;
        let mark = |t: &T, space: bool| T {
            origin,
            from_macro: true,
            space_before: space,
            newline_before: false,
            from_arg: false,
            protected_region: self.merge_protected_region(use_tok.protected_region, t.protected_region),
            ..t.clone()
        };
        let param = |s: &str| names.iter().position(|n| *n == s);
        let mut out: Vec<T> = Vec::new();
        let mut i = 0;
        let mut carry: Option<(bool, TokenWs)> = None;
        // `/``* ... *``/`: a comment made by pasting, from where it starts.
        let mut comment_at: Option<usize> = None;
        while i < body.len() {
            if out.len() > max_tokens {
                return None;
            }
            let t = &body[i];
            let before = out.len();
            let mut pending: Option<(bool, TokenWs)> = None;
            match t.kind {
                Kind::MacroQuote => {
                    // `" ... `": one string literal, arguments substituted.
                    // Like Slang, each token brings its own raw whitespace,
                    // and a substituted argument's first token takes the
                    // formal parameter's whitespace.
                    if max_tokens == 0 {
                        return None;
                    }
                    let mut s = String::from("\"");
                    let saved_prot = ctx.prot;
                    ctx.prot = self.merge_protected_region(use_tok.protected_region, t.protected_region);
                    let push_arg = |s: &mut String, first_ws: &str, arg_toks: &[T], ctx: &mut QuoteCtx<'_>| -> bool {
                        if arg_toks.is_empty() {
                            if ctx.bytes < first_ws.len() {
                                return false;
                            }
                            ctx.bytes -= first_ws.len();
                            s.push_str(first_ws);
                            return true;
                        }
                        for (n, a) in arg_toks.iter().enumerate() {
                            ctx.prot = self.merge_protected_region(ctx.prot, a.protected_region);
                            if a.kind == Kind::MacroPaste {
                                if ctx.steps == 0 {
                                    return false;
                                }
                                ctx.steps -= 1;
                                if n == 0 && !first_ws.is_empty() {
                                    if ctx.bytes < first_ws.len() {
                                        return false;
                                    }
                                    ctx.bytes -= first_ws.len();
                                    s.push_str(first_ws);
                                }
                                continue;
                            }
                            let ws_str = if n == 0 { first_ws } else { a.ws.as_str(&self.sources) };
                            if !push_quote_token(s, ws_str, a, &mut ctx.steps, &mut ctx.bytes) {
                                return false;
                            }
                        }
                        true
                    };
                    let push_embedded_str =
                        |s: &mut String, ws: &str, inner: &str, delim: &str, ctx: &mut QuoteCtx<'_>| -> bool {
                            let header = ws.len() + delim.len() * 2;
                            if ctx.bytes < header {
                                return false;
                            }
                            ctx.bytes -= header;
                            s.push_str(ws);
                            s.push_str(delim);
                            let raw = inner.as_bytes();
                            let mut p = 0;
                            while p < raw.len() {
                                if ctx.steps == 0 {
                                    return false;
                                }
                                ctx.steps -= 1;
                                if inner[p..].starts_with("`\\`\"") {
                                    if ctx.bytes < 2 {
                                        return false;
                                    }
                                    ctx.bytes -= 2;
                                    s.push_str("\\\"");
                                    p += 4;
                                    continue;
                                }
                                if inner[p..].starts_with("`\\\"") {
                                    if ctx.bytes < 2 {
                                        return false;
                                    }
                                    ctx.bytes -= 2;
                                    s.push_str("\\\"");
                                    p += 3;
                                    continue;
                                }
                                if inner[p..].starts_with("``") {
                                    p += 2;
                                    continue;
                                }
                                if inner[p..].starts_with("`\"") {
                                    if ctx.bytes < 2 {
                                        return false;
                                    }
                                    ctx.bytes -= 2;
                                    s.push_str("\\\"");
                                    p += 2;
                                    continue;
                                }
                                if raw[p] == b'`' && p + 1 < raw.len() && is_ident_start_byte(raw[p + 1]) {
                                    let mut mpos = p + 1;
                                    while mpos < raw.len() && is_ident_cont_byte(raw[mpos]) {
                                        mpos += 1;
                                    }
                                    let mname = &inner[p + 1..mpos];
                                    if let Some(target) = self.macros.get(mname) {
                                        if target.params.is_some() {
                                            if let Some(after_call) = scan_embedded_macro_call_end(inner, mpos) {
                                                let call_toks = lex_to_t(
                                                    &inner[p..after_call],
                                                    origin.file,
                                                    true,
                                                    Some(origin),
                                                    self.lex_opts(),
                                                );
                                                if let Some((raw_args, _)) = parse_body_call_args(&call_toks, 0) {
                                                    let mut bound_args = Vec::with_capacity(raw_args.len());
                                                    for ra in &raw_args {
                                                        let Some(ba) = self.bind_quote_call_arg(ra, names, args, ctx)
                                                        else {
                                                            return false;
                                                        };
                                                        bound_args.push(ba);
                                                    }
                                                    match self.expand_nested_fn_in_quote(
                                                        mname, target, bound_args, "", s, ctx,
                                                    ) {
                                                        Ok(()) => {
                                                            p = after_call;
                                                            continue;
                                                        }
                                                        Err(ObjectTextErr::BudgetExceeded) => return false,
                                                        Err(ObjectTextErr::NotObject) => {}
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    match self.object_text(mname, ctx.depth, &mut ctx.steps, &mut ctx.bytes) {
                                        Ok((obj, obj_prot)) => {
                                            ctx.prot = self.merge_protected_region(ctx.prot, obj_prot);
                                            s.push_str(&obj);
                                        }
                                        Err(ObjectTextErr::BudgetExceeded) => return false,
                                        Err(ObjectTextErr::NotObject) => {
                                            let slice = &inner[p..mpos];
                                            if ctx.bytes < slice.len() {
                                                return false;
                                            }
                                            ctx.bytes -= slice.len();
                                            s.push_str(slice);
                                        }
                                    }
                                    p = mpos;
                                    continue;
                                }
                                if raw[p] == b'"' {
                                    if ctx.bytes < 2 {
                                        return false;
                                    }
                                    ctx.bytes -= 2;
                                    s.push_str("\\\"");
                                    p += 1;
                                    continue;
                                }
                                if raw[p] == b'\\' && p + 1 < raw.len() {
                                    let next_len = inner[p + 1..].chars().next().map_or(1, char::len_utf8);
                                    let slice = &inner[p..p + 1 + next_len];
                                    if ctx.bytes < slice.len() {
                                        return false;
                                    }
                                    ctx.bytes -= slice.len();
                                    s.push_str(slice);
                                    p += 1 + next_len;
                                    continue;
                                }
                                if is_ident_start_byte(raw[p]) {
                                    let start = p;
                                    while p < raw.len() && is_ident_cont_byte(raw[p]) {
                                        p += 1;
                                    }
                                    let word = &inner[start..p];
                                    if let Some(k) = param(word) {
                                        if !push_arg(s, "", &args[k], ctx) {
                                            return false;
                                        }
                                    } else {
                                        if ctx.bytes < word.len() {
                                            return false;
                                        }
                                        ctx.bytes -= word.len();
                                        s.push_str(word);
                                    }
                                    continue;
                                }
                                let ch = inner[p..].chars().next().unwrap();
                                let ch_len = ch.len_utf8();
                                if ctx.bytes < ch_len {
                                    return false;
                                }
                                ctx.bytes -= ch_len;
                                s.push(ch);
                                p += ch_len;
                            }
                            s.push_str(delim);
                            true
                        };
                    let t_ws = t.ws.as_str(&self.sources);
                    s.push_str(&t_ws[..t.lc_len as usize]);
                    let mut j = i + 1;
                    while j < body.len() && body[j].kind != Kind::MacroQuote {
                        let b = &body[j];
                        let b_ws = b.ws.as_str(&self.sources);
                        ctx.prot = self.merge_protected_region(ctx.prot, b.protected_region);
                        match param(&b.text) {
                            Some(k) if b.kind == Kind::Identifier || b.kind == Kind::Keyword => {
                                if !push_arg(&mut s, b_ws, &args[k], ctx) {
                                    return None;
                                }
                            }
                            _ if b.kind == Kind::MacroPaste => {}
                            // Plain `"` or `"""` embedded inside `` `" ... `" ``: the lexer grouped it
                            // as a string literal, so resolve formal arguments, `` `` `` pastes, and
                            // nested macros inside it while escaping the embedded quotes.
                            _ if b.kind == Kind::StringLiteral && b.text.len() >= 2 => {
                                if !push_embedded_str(&mut s, b_ws, &b.text[1..b.text.len() - 1], "\\\"", ctx) {
                                    return None;
                                }
                            }
                            _ if b.kind == Kind::TripleQuotedString && b.text.len() >= 6 => {
                                if !push_embedded_str(&mut s, b_ws, &b.text[3..b.text.len() - 3], "\\\"\\\"\\\"", ctx) {
                                    return None;
                                }
                            }
                            // A macro used inside the string expands there.
                            _ if b.kind == Kind::Directive => {
                                let mname = &b.text[1..];
                                if let Some(target) = self.macros.get(mname) {
                                    if target.params.is_some() {
                                        if let Some((raw_args, next_j)) = parse_body_call_args(body, j) {
                                            let mut bound_args = Vec::with_capacity(raw_args.len());
                                            for ra in &raw_args {
                                                bound_args.push(self.bind_quote_call_arg(ra, names, args, ctx)?);
                                            }
                                            match self
                                                .expand_nested_fn_in_quote(mname, target, bound_args, b_ws, &mut s, ctx)
                                            {
                                                Ok(()) => {
                                                    j = next_j;
                                                    continue;
                                                }
                                                Err(ObjectTextErr::BudgetExceeded) => return None,
                                                Err(ObjectTextErr::NotObject) => {}
                                            }
                                        }
                                    }
                                }
                                match self.object_text(mname, ctx.depth, &mut ctx.steps, &mut ctx.bytes) {
                                    Ok((obj, obj_prot)) => {
                                        ctx.prot = self.merge_protected_region(ctx.prot, obj_prot);
                                        if ctx.bytes < b_ws.len() {
                                            return None;
                                        }
                                        ctx.bytes -= b_ws.len();
                                        s.push_str(b_ws);
                                        s.push_str(&obj);
                                    }
                                    Err(ObjectTextErr::BudgetExceeded) => return None,
                                    Err(ObjectTextErr::NotObject) => {
                                        if !push_quote_token(&mut s, b_ws, b, &mut ctx.steps, &mut ctx.bytes) {
                                            return None;
                                        }
                                    }
                                }
                            }
                            _ => {
                                if !push_quote_token(&mut s, b_ws, b, &mut ctx.steps, &mut ctx.bytes) {
                                    return None;
                                }
                            }
                        }
                        j += 1;
                    }
                    s.push('"');
                    let quote_prot = ctx.prot;
                    ctx.prot = saved_prot;
                    out.push(T {
                        kind: Kind::StringLiteral,
                        text: Arc::from(s),
                        space_before: t.space_before,
                        ws: t.ws.clone(),
                        lc_len: t.lc_len,
                        newline_before: false,
                        origin,
                        from_macro: true,
                        written: None,
                        from_arg: false,
                        protected_region: quote_prot,
                    });
                    i = j + 1;
                    continue;
                }
                Kind::MacroPaste => {
                    // a``b: glue the last token out with the next one in. A paste
                    // that borders whitespace, or ends the body, is dropped.
                    // If `carry` is set, the token immediately preceding `` was an
                    // empty formal argument; do not glue to an unrelated earlier token.
                    if carry.is_some() {
                        i += 1;
                        continue;
                    }
                    if t.space_before || body.get(i + 1).is_none_or(|b| b.space_before) || out.is_empty() {
                        i += 1;
                        continue;
                    }
                    let mut next: Vec<T> = Vec::new();
                    if let Some(b) = body.get(i + 1) {
                        match param(&b.text) {
                            Some(k) => next.extend(args[k].iter().cloned()),
                            None => next.push(b.clone()),
                        }
                    }
                    let left = out.pop();
                    let left_len = left.as_ref().map_or(0, |l| l.text.len());
                    let right_len = next.first().map_or(0, |n| n.text.len());
                    let pasted_len = left_len.saturating_add(right_len);
                    if pasted_len > ctx.bytes {
                        return None;
                    }
                    ctx.bytes -= pasted_len;
                    let mut glued = String::with_capacity(pasted_len);
                    if let Some(l) = &left {
                        glued.push_str(&l.text);
                    }
                    let space = left.as_ref().is_some_and(|l| l.space_before);
                    if let Some(first) = next.first() {
                        glued.push_str(&first.text);
                    }
                    if glued == "/*" && comment_at.is_none() {
                        comment_at = Some(out.len());
                        i += 2;
                        continue;
                    }
                    if glued == "*/" {
                        if let Some(at) = comment_at.take() {
                            out.truncate(at);
                            i += 2;
                            continue;
                        }
                    }
                    let paste_prot = self.merge_protected_region(
                        self.merge_protected_region(use_tok.protected_region, t.protected_region),
                        self.merge_protected_region(
                            left.as_ref().and_then(|l| l.protected_region),
                            next.first().and_then(|n| n.protected_region),
                        ),
                    );
                    let mut re = lex_to_t(&glued, origin.file, true, Some(origin), self.lex_opts());
                    // Placed where the left half was written, as slang does.
                    let written =
                        left.as_ref().and_then(|l| l.written).or_else(|| next.first().and_then(|n| n.written));
                    for (n, r) in re.iter_mut().enumerate() {
                        r.written = written;
                        if n == 0 {
                            r.space_before = space;
                        }
                        r.newline_before = false;
                        r.protected_region = paste_prot;
                    }
                    if out.len().saturating_add(re.len()).saturating_add(next.len().saturating_sub(1)) > max_tokens {
                        return None;
                    }
                    out.extend(re);
                    out.extend(next.iter().skip(1).map(|a| mark(a, a.space_before)));
                    i += 2;
                    continue;
                }
                Kind::MacroEscapedQuote => {
                    out.push(T { kind: Kind::Punct, text: Arc::from("\""), ..mark(t, t.space_before) })
                }
                _ => match param(&t.text) {
                    Some(k) if t.kind == Kind::Identifier || t.kind == Kind::Keyword => {
                        if args[k].is_empty() {
                            // An empty argument hands its whitespace on.
                            pending = Some((t.space_before, t.ws.clone()));
                        }
                        if out.len().saturating_add(args[k].len()) > max_tokens {
                            return None;
                        }
                        for (n, a) in args[k].iter().enumerate() {
                            let mut m = mark(a, if n == 0 { t.space_before } else { a.space_before });
                            m.from_arg = true;
                            if n == 0 {
                                m.ws = t.ws.clone();
                            }
                            out.push(m);
                        }
                    }
                    _ => out.push(mark(t, t.space_before)),
                },
            }
            if out.len() > before {
                if let Some((sp, ws)) = carry.take() {
                    out[before].space_before = sp;
                    out[before].ws = ws;
                }
            }
            if pending.is_some() {
                carry = pending.take();
            }
            i += 1;
        }
        Some(out)
    }
}

fn push_quote_token(s: &mut String, ws: &str, a: &T, steps: &mut usize, bytes: &mut usize) -> bool {
    if *steps == 0 {
        return false;
    }
    *steps -= 1;
    if *bytes < ws.len() {
        return false;
    }
    *bytes -= ws.len();
    s.push_str(ws);
    match a.kind {
        Kind::MacroPaste => true,
        Kind::MacroEscapedQuote | Kind::MacroQuote => {
            if *bytes < 2 {
                return false;
            }
            *bytes -= 2;
            s.push_str("\\\"");
            true
        }
        Kind::TripleQuotedString if a.text.len() >= 6 => {
            push_escaped_triple_quoted(s, &a.text[3..a.text.len() - 3], bytes)
        }
        Kind::StringLiteral if a.text.len() >= 2 => {
            if *bytes < 4 {
                return false;
            }
            *bytes -= 4;
            s.push_str("\\\"");
            if !push_escaped_str_body(s, &a.text[1..a.text.len() - 1], bytes) {
                return false;
            }
            s.push_str("\\\"");
            true
        }
        _ => {
            if *bytes < a.text.len() {
                return false;
            }
            *bytes -= a.text.len();
            s.push_str(&a.text);
            true
        }
    }
}

fn parse_body_call_args(tokens: &[T], start_idx: usize) -> Option<(Vec<Vec<T>>, usize)> {
    if !tokens.get(start_idx + 1).is_some_and(|t| &*t.text == "(") {
        return None;
    }
    let mut args = vec![Vec::new()];
    let mut depth = 0i32;
    let mut in_macro_quote = false;
    let mut k = start_idx + 2;
    while k < tokens.len() {
        let t = &tokens[k];
        if t.kind == Kind::MacroQuote {
            in_macro_quote = !in_macro_quote;
            args.last_mut().unwrap().push(t.clone());
            k += 1;
            continue;
        }
        if !in_macro_quote {
            match &*t.text {
                ")" if depth == 0 => return Some((args, k + 1)),
                "," if depth == 0 => {
                    args.push(Vec::new());
                    k += 1;
                    continue;
                }
                "(" | "[" | "{" | "'{" => depth += 1,
                ")" | "]" | "}" => depth -= 1,
                _ => {}
            }
        }
        args.last_mut().unwrap().push(t.clone());
        k += 1;
    }
    None
}

fn scan_embedded_macro_call_end(inner: &str, mut p: usize) -> Option<usize> {
    let raw = inner.as_bytes();
    while p < raw.len() && raw[p].is_ascii_whitespace() {
        p += 1;
    }
    if p >= raw.len() || raw[p] != b'(' {
        return None;
    }
    p += 1;
    let mut depth = 1i32;
    let mut in_str = false;
    let mut in_mq = false;
    while p < raw.len() && depth > 0 {
        if in_mq {
            if raw[p..].starts_with(b"`\\`\"") {
                p += 4;
            } else if raw[p..].starts_with(b"`\\\"") {
                p += 3;
            } else if raw[p..].starts_with(b"``") {
                p += 2;
            } else if raw[p..].starts_with(b"`\"") {
                in_mq = false;
                p += 2;
            } else {
                p += 1;
            }
            continue;
        }
        if in_str {
            if raw[p] == b'\\' && p + 1 < raw.len() {
                p += 2;
            } else {
                if raw[p] == b'"' {
                    in_str = false;
                }
                p += 1;
            }
            continue;
        }
        if raw[p..].starts_with(b"`\"") {
            in_mq = true;
            p += 2;
        } else if raw[p] == b'"' {
            in_str = true;
            p += 1;
        } else if raw[p] == b'(' {
            depth += 1;
            p += 1;
        } else if raw[p] == b')' {
            depth -= 1;
            p += 1;
        } else {
            p += 1;
        }
    }
    (depth == 0).then_some(p)
}

fn push_escaped_str_body(s: &mut String, inner: &str, bytes: &mut usize) -> bool {
    let raw = inner.as_bytes();
    let mut p = 0;
    while p < raw.len() {
        if inner[p..].starts_with("`\\`\"") {
            if *bytes < 2 {
                return false;
            }
            *bytes -= 2;
            s.push_str("\\\"");
            p += 4;
        } else if inner[p..].starts_with("`\\\"") {
            if *bytes < 2 {
                return false;
            }
            *bytes -= 2;
            s.push_str("\\\"");
            p += 3;
        } else if inner[p..].starts_with("`\"") {
            if *bytes < 2 {
                return false;
            }
            *bytes -= 2;
            s.push_str("\\\"");
            p += 2;
        } else if raw[p] == b'\\' && p + 1 < raw.len() {
            let next_len = inner[p + 1..].chars().next().map_or(1, char::len_utf8);
            let slice = &inner[p..p + 1 + next_len];
            if *bytes < slice.len() {
                return false;
            }
            *bytes -= slice.len();
            s.push_str(slice);
            p += 1 + next_len;
        } else if raw[p] == b'"' {
            if *bytes < 2 {
                return false;
            }
            *bytes -= 2;
            s.push_str("\\\"");
            p += 1;
        } else {
            let ch = inner[p..].chars().next().unwrap();
            let ch_len = ch.len_utf8();
            if *bytes < ch_len {
                return false;
            }
            *bytes -= ch_len;
            s.push(ch);
            p += ch_len;
        }
    }
    true
}

fn push_escaped_triple_quoted(s: &mut String, inner: &str, bytes: &mut usize) -> bool {
    if *bytes < 12 {
        return false;
    }
    *bytes -= 12;
    s.push_str("\\\"\\\"\\\"");
    if !push_escaped_str_body(s, inner, bytes) {
        return false;
    }
    s.push_str("\\\"\\\"\\\"");
    true
}

fn is_ident_start_byte(b: u8) -> bool {
    b.is_ascii_alphabetic() || b == b'_'
}

fn is_ident_cont_byte(b: u8) -> bool {
    b.is_ascii_alphanumeric() || b == b'_' || b == b'$'
}

fn join_arg_tokens(sources: &[Arc<str>], toks: &[T]) -> String {
    let mut s = String::new();
    for (i, t) in toks.iter().enumerate() {
        if i > 0 {
            if !t.ws.is_empty() {
                s.push_str(t.ws.as_str(sources));
            } else if t.space_before {
                s.push(' ');
            }
        }
        s.push_str(&t.text);
    }
    s
}
