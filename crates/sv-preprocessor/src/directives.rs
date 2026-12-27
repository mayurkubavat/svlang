//! Line directives, IEEE 1800-2023 conditional compilation, and IEEE 1735 `` `pragma protect `` handling.

use std::collections::VecDeque;
use std::sync::Arc;

use sv_lexer::Kind;

use crate::{
    lex_to_t, lex_to_t_from_offset, protect, timescale_spec, CondEvent, CondKind, Diagnostic, Frame, Origin,
    Preprocessor, ProtectEncoding, ProtectEnvelopeInfo, ProtectKeyRequest, ProtectKeyStore, DEFAULT_TIME_UNIT, T,
};

/// Returns `true` when the tokens after `` `pragma protect `` contain an
/// IEEE 1735 attribute directive tracked in [`protect::ActiveProtectEnvelope`].
fn is_protect_attr_directive(tokens: &[T]) -> bool {
    tokens.iter().any(|t| {
        matches!(
            &*t.text,
            "key_keyowner"
                | "key_keyname"
                | "key_method"
                | "data_method"
                | "encoding"
                | "error_handling"
                | "debug"
                | "decrypt_license"
                | "viewport"
        )
    })
}

/// Scans `src[start..]` line-by-line for a directive line starting with `` `<stop_directive> ``
/// (and when `stop_directive == "pragma"`, followed by `protect`), returning the byte offset
/// of the beginning of that directive line (or `src.len()` if EOF is reached).
fn find_raw_stop_directive_line(src: &str, start: usize, stop_directive: &str) -> usize {
    let bytes = src.as_bytes();
    let needle = format!("`{stop_directive}");
    let nbytes = needle.as_bytes();
    let mut line_start = start;
    while line_start < bytes.len() {
        let mut p = line_start;
        while p < bytes.len() && matches!(bytes[p], b' ' | b'\t') {
            p += 1;
        }
        if bytes[p..].starts_with(nbytes) {
            let after = p + nbytes.len();
            let boundary_ok = after == bytes.len() || !(bytes[after].is_ascii_alphanumeric() || bytes[after] == b'_');
            if boundary_ok {
                if stop_directive != "pragma" {
                    return line_start;
                }
                let mut q = after;
                while q < bytes.len() && matches!(bytes[q], b' ' | b'\t') {
                    q += 1;
                }
                if bytes[q..].starts_with(b"protect") {
                    let after_p = q + b"protect".len();
                    let p_ok =
                        after_p == bytes.len() || !(bytes[after_p].is_ascii_alphanumeric() || bytes[after_p] == b'_');
                    if p_ok {
                        return line_start;
                    }
                }
            }
        }
        while line_start < bytes.len() && bytes[line_start] != b'\n' {
            line_start += 1;
        }
        if line_start < bytes.len() && bytes[line_start] == b'\n' {
            line_start += 1;
        }
    }
    bytes.len()
}

impl Preprocessor {
    pub(super) fn close_protect_state_at_boundary(&mut self) {
        if let Some(env) = self.protect_state.take_unclosed_envelope() {
            self.diag(
                Origin { file: env.file, offset: env.start_offset },
                "unclosed `pragma protect envelope (missing `pragma protect end_protected)".into(),
            );
        }
    }

    pub(super) fn close_unclosed_protect_for_file(&mut self, fid: u32) {
        if self.protect_state.file() == Some(fid) {
            self.close_protect_state_at_boundary();
        }
    }

    fn in_protected_frame(&self) -> bool {
        self.frames.iter().any(|f| f.protected_region.is_some())
    }

    fn register_protected_envelope(&mut self, info: ProtectEnvelopeInfo) -> u32 {
        let gid = self.all_protected_regions.len() as u32;
        self.all_protected_regions.push(info.clone());
        let local_idx = self.out.protected_regions.len();
        self.out.protected_regions.push(info);
        self.out_region_map.insert(gid, local_idx);
        if let Some(env) = self.protect_state.as_mut() {
            env.active_envelope_ids = Some((gid, local_idx));
        }
        gid
    }

    pub(super) fn record_output_protected_token(&mut self, reg_id: u32, tok_idx: u32) {
        let local_idx = if let Some(&idx) = self.out_region_map.get(&reg_id) {
            idx
        } else if let Some(template) = self.all_protected_regions.get(reg_id as usize) {
            let mut copy = template.clone();
            copy.token_start = u32::MAX;
            copy.token_end = u32::MAX;
            copy.token_spans.clear();
            let idx = self.out.protected_regions.len();
            self.out.protected_regions.push(copy);
            self.out_region_map.insert(reg_id, idx);
            idx
        } else {
            return;
        };
        if let Some(reg) = self.out.protected_regions.get_mut(local_idx) {
            reg.record_token(tok_idx);
        }
    }

    /// Merges two optional protected region IDs, always preferring a stricter (non-disclosing)
    /// region over a permissive (`disclose_source() == true`) region.
    pub(super) fn merge_protected_region(&self, a: Option<u32>, b: Option<u32>) -> Option<u32> {
        match (a, b) {
            (Some(ra), Some(rb)) => {
                let a_disclose =
                    self.all_protected_regions.get(ra as usize).is_some_and(|r| r.rights.disclose_source());
                let b_disclose =
                    self.all_protected_regions.get(rb as usize).is_some_and(|r| r.rights.disclose_source());
                if a_disclose && !b_disclose {
                    Some(rb)
                } else {
                    Some(ra)
                }
            }
            (Some(r), None) | (None, Some(r)) => Some(r),
            (None, None) => None,
        }
    }

    fn extract_protected_payload_raw(
        &mut self,
        d_origin: Origin,
        stop_directive: &str,
        encoding: ProtectEncoding,
        byte_count: Option<usize>,
    ) -> (String, bool) {
        let src = self.sources.get(d_origin.file as usize).cloned().unwrap_or_default();
        let start = {
            let mut p = (d_origin.offset as usize).min(src.len());
            while p < src.len() && src.as_bytes()[p] != b'\n' {
                p += 1;
            }
            if p < src.len() && src.as_bytes()[p] == b'\n' {
                p += 1;
            }
            p
        };

        // For `ProtectEncoding::Raw`, bypass the pre-lexed SV token stream because arbitrary raw
        // payload bytes may contain `/*`, `"`, or `//\` that would otherwise swallow the closing
        // `` `pragma protect `` directive. Re-lex the outer source cleanly after the payload end.
        if encoding == ProtectEncoding::Raw {
            let (end, resume, exact_bytes) = if let Some(n) = byte_count {
                let mut e = start.saturating_add(n).min(src.len());
                while e > start && !src.is_char_boundary(e) {
                    e -= 1;
                }
                let mut r = e;
                if src.as_bytes()[r..].starts_with(b"\r\n") {
                    r += 2;
                } else if src.as_bytes()[r..].starts_with(b"\n") {
                    r += 1;
                }
                (e, r, true)
            } else {
                let e = find_raw_stop_directive_line(&src, start, stop_directive);
                (e, e, false)
            };
            let lex_opts = self.lex_opts();
            if let Some(frame) = self.frames.last_mut().filter(|f| f.file == Some(d_origin.file)) {
                frame.toks =
                    VecDeque::from(lex_to_t_from_offset(&src, resume as u32, d_origin.file, false, None, lex_opts));
            }
            let payload = if start <= end && end <= src.len() { src[start..end].to_string() } else { String::new() };
            return (payload, exact_bytes);
        }

        let needle = format!("`{stop_directive}");
        let mut end = src.len();
        while let Some(tok) = self.raw_peek() {
            if tok.origin.file != d_origin.file {
                break;
            }
            if tok.kind == Kind::Directive && *tok.text == *needle {
                end = tok.origin.offset as usize;
                break;
            }
            self.raw_next();
        }
        let payload = if start <= end && end <= src.len() { src[start..end].to_string() } else { String::new() };
        (payload, false)
    }

    fn handle_pragma_protect(&mut self, d: &T, rest: &[T], key_store: Option<Arc<dyn ProtectKeyStore>>) {
        // Reject `` `pragma protect `` originating from a macro expansion or decrypted protected
        // frame (including files included from a decrypted payload) so a decrypted payload can
        // never re-trigger decryption or slice outer sources.
        if d.protected_region.is_some()
            || d.from_macro
            || self.frames.last().is_none_or(|f| f.file.is_none())
            || self.in_protected_frame()
        {
            self.diag(
                d.origin,
                "`pragma protect is not permitted inside a macro expansion or decrypted protected region".into(),
            );
            return;
        }
        // Read the raw directive line from the outer source so quoted strings and nested
        // `viewport = (object = "...", access = "...")` attributes parse without lexer loss.
        let raw_line = self
            .sources
            .get(d.origin.file as usize)
            .map(|src| {
                let s = d.origin.offset as usize;
                let tail = src.get(s..).unwrap_or("");
                tail.split('\n').next().unwrap_or("").trim_end_matches('\r').to_string()
            })
            .unwrap_or_default();
        let after_protect = raw_line.find("protect").map(|p| raw_line[p + "protect".len()..].trim()).unwrap_or("");

        let has_kw = |kw: &str| rest[1..].iter().any(|t| &*t.text == kw);

        // Explicit `reset` clears any active protect state (both source-encryptor attributes
        // and open envelopes) cleanly without diagnostics.
        if has_kw("reset") {
            self.protect_state.take();
            return;
        }

        // `end_protected` closes an active envelope and updates its recorded `end_offset`.
        if has_kw("end_protected") {
            let end_off = d.origin.offset + raw_line.len() as u32;
            if let Some(env) = self.protect_state.take() {
                if let Some((gid, local_idx)) = env.active_envelope_ids {
                    if let Some(reg) = self.all_protected_regions.get_mut(gid as usize) {
                        if reg.file == d.origin.file {
                            reg.end_offset = end_off;
                        }
                    }
                    if let Some(reg) = self.out.protected_regions.get_mut(local_idx) {
                        if reg.file == d.origin.file {
                            reg.end_offset = end_off;
                        }
                    }
                }
            }
            return;
        }

        // Bare `end` closes standalone source-encryptor attributes (`begin`..`end`) back to
        // `Outside`, without closing an opened encrypted envelope (`InEnvelope`).
        if has_kw("end") {
            self.protect_state.end_source_attrs();
            return;
        }

        let is_block_kw = rest[1..].iter().any(|t| matches!(&*t.text, "key_block" | "data_block" | "digest_block"));

        if has_kw("begin_protected") {
            if let Some(prev) = self.protect_state.take_unclosed_envelope() {
                self.diag(
                    Origin { file: prev.file, offset: prev.start_offset },
                    "unclosed `pragma protect envelope (missing `pragma protect end_protected)".into(),
                );
            }
            self.protect_state.enter_envelope(d.origin.file, d.origin.offset);
        } else if is_block_kw {
            self.protect_state.promote_or_enter_envelope(d.origin.file, d.origin.offset);
        } else if self.protect_state.is_outside() && is_protect_attr_directive(&rest[1..]) {
            self.protect_state.enter_source_attrs(d.origin.file, d.origin.offset);
        }

        if let Some(env) = self.protect_state.as_mut() {
            env.apply_pragma_line(after_protect);
        }

        if !is_block_kw {
            return;
        }

        let Some(key_store) = key_store else {
            let (encoding, byte_count) = self
                .protect_state
                .as_mut()
                .map(|env| (env.encoding, env.encoding_bytes.take()))
                .unwrap_or((ProtectEncoding::Base64, None));
            if encoding == ProtectEncoding::Raw {
                let _ = self.extract_protected_payload_raw(d.origin, "pragma", ProtectEncoding::Raw, byte_count);
            } else {
                // IEEE 1800-2023 Clause 34: skip encoded payload lines until the next `pragma.
                self.skip_protected_payload("pragma", false, Some(d.origin.file));
            }
            return;
        };

        if has_kw("key_block") {
            let Some((encoding, byte_count)) =
                self.protect_state.as_mut().map(|env| (env.encoding, env.encoding_bytes.take()))
            else {
                return;
            };
            let (raw_kb, exact_bytes) = self.extract_protected_payload_raw(d.origin, "pragma", encoding, byte_count);
            let decoded =
                if exact_bytes { Ok(raw_kb.into_bytes()) } else { protect::decode_block_payload(encoding, &raw_kb) };
            if let Ok(decoded) = decoded {
                if let Some(env) = self.protect_state.as_mut() {
                    env.encrypted_key_block = Some(decoded);
                }
            }
            return;
        }
        if has_kw("digest_block") {
            let Some((encoding, byte_count)) =
                self.protect_state.as_mut().map(|env| (env.encoding, env.encoding_bytes.take()))
            else {
                return;
            };
            if encoding == ProtectEncoding::Raw {
                let _ = self.extract_protected_payload_raw(d.origin, "pragma", ProtectEncoding::Raw, byte_count);
            } else {
                self.skip_protected_payload("pragma", false, Some(d.origin.file));
            }
            return;
        }
        if has_kw("data_block") {
            let Some((encoding, byte_count, start_offset, rights)) = self
                .protect_state
                .as_mut()
                .map(|env| (env.encoding, env.encoding_bytes.take(), env.start_offset, env.rights.clone()))
            else {
                return;
            };
            let (raw_payload, exact_bytes) =
                self.extract_protected_payload_raw(d.origin, "pragma", encoding, byte_count);
            let envelope_origin = Origin { file: d.origin.file, offset: start_offset };

            // Enforce `decrypt_license` before attempting key resolution or decryption.
            if let Some(ref lic) = rights.decrypt_license {
                if !key_store.has_license(lic) {
                    let Some(info) = self
                        .protect_state
                        .as_ref()
                        .map(|env| env.to_envelope_info(d.origin.file, d.origin.offset, false))
                    else {
                        return;
                    };
                    self.register_protected_envelope(info);
                    let raw_msg = format!("missing decrypt_license '{lic}' for protected envelope");
                    self.out.diagnostics.push(Diagnostic {
                        origin: envelope_origin,
                        message: protect::redact_protected_message(&rights, &raw_msg),
                    });
                    return;
                }
            }

            let resolved_key = self.protect_state.as_ref().and_then(|env| {
                let req = ProtectKeyRequest {
                    key_owner: env.key_owner.as_deref(),
                    key_name: env.key_name.as_deref(),
                    key_method: env.key_method.as_deref(),
                    data_method: env.data_method.as_deref(),
                    encrypted_key_block: env.encrypted_key_block.as_deref(),
                };
                key_store.resolve_key(&req)
            });
            let Some(mut key) = resolved_key else {
                let Some(info) =
                    self.protect_state.as_ref().map(|env| env.to_envelope_info(d.origin.file, d.origin.offset, false))
                else {
                    return;
                };
                self.register_protected_envelope(info);
                let raw_msg = "failed to resolve decryption key for IEEE 1735 protected envelope";
                self.out.diagnostics.push(Diagnostic {
                    origin: envelope_origin,
                    message: protect::redact_protected_message(&rights, raw_msg),
                });
                return;
            };

            let method = self.protect_state.as_ref().and_then(|env| env.data_method.as_deref()).unwrap_or("xor-cbc");
            let decoded = if exact_bytes {
                Ok(raw_payload.into_bytes())
            } else {
                protect::decode_block_payload(encoding, &raw_payload)
            };
            let decrypted = decoded.and_then(|ct| protect::decrypt_payload(method, &key, &ct));
            protect::wipe_bytes(&mut key);

            match decrypted {
                Ok(mut plain_bytes) => {
                    let plain_str = String::from_utf8_lossy(&plain_bytes).into_owned();
                    protect::wipe_bytes(&mut plain_bytes);
                    let Some(info) = self
                        .protect_state
                        .as_ref()
                        .map(|env| env.to_envelope_info(d.origin.file, d.origin.offset, true))
                    else {
                        return;
                    };
                    let reg_idx = self.register_protected_envelope(info);
                    // Lex strictly in memory; anchor all tokens to the outer envelope origin so
                    // decrypted plaintext is never added to `Output::sources`.
                    let mut toks = lex_to_t(&plain_str, d.origin.file, true, Some(envelope_origin), self.lex_opts());
                    let mut wipe_str = plain_str.into_bytes();
                    protect::wipe_bytes(&mut wipe_str);
                    for tok in &mut toks {
                        tok.protected_region = Some(reg_idx);
                    }
                    self.frames.push(Frame::new(toks, None, None));
                }
                Err(err) => {
                    let Some(info) = self
                        .protect_state
                        .as_ref()
                        .map(|env| env.to_envelope_info(d.origin.file, d.origin.offset, false))
                    else {
                        return;
                    };
                    self.register_protected_envelope(info);
                    self.out.diagnostics.push(Diagnostic {
                        origin: envelope_origin,
                        message: protect::redact_protected_message(&rights, &err),
                    });
                }
            }
        }
    }

    fn skip_protected_payload(&mut self, stop_directive: &str, consume_stop: bool, limit_file: Option<u32>) {
        let needle = format!("`{stop_directive}");
        while let Some(tok) = self.raw_peek() {
            if limit_file.is_some_and(|fid| tok.origin.file != fid) {
                return;
            }
            if tok.kind == Kind::Directive && *tok.text == *needle {
                if consume_stop {
                    self.raw_next();
                    self.rest_of_line();
                }
                return;
            }
            self.raw_next();
        }
    }

    /// Arguments of the directives that are checked and dropped. Those
    /// without arguments leave the rest of the line to the parser, as
    /// Slang does.
    pub(super) fn directive_args(&mut self, d: &T, name: &str) {
        match name {
            "resetall" => {
                let tok_idx = self.out.tokens.len() as u32;
                if self.in_celldefine {
                    self.in_celldefine = false;
                    self.out.celldefines.push((tok_idx, false));
                }
                if self.time_spec.is_some() || self.time_unit != DEFAULT_TIME_UNIT {
                    self.time_spec = None;
                    self.time_unit = DEFAULT_TIME_UNIT;
                    self.out.timescales.push((tok_idx, DEFAULT_TIME_UNIT));
                    self.out.timescale_specs.push((tok_idx, None));
                }
                if &*self.default_nettype != "wire" {
                    self.default_nettype = Arc::from("wire");
                    self.out.default_nettypes.push((tok_idx, self.default_nettype.clone()));
                }
            }
            "celldefine" => {
                self.in_celldefine = true;
                self.out.celldefines.push((self.out.tokens.len() as u32, true));
            }
            "endcelldefine" => {
                self.in_celldefine = false;
                self.out.celldefines.push((self.out.tokens.len() as u32, false));
            }
            "nounconnected_drive"
            | "delay_mode_distributed"
            | "delay_mode_path"
            | "delay_mode_unit"
            | "delay_mode_zero"
            | "suppress_faults"
            | "nosuppress_faults"
            | "enable_portfaults"
            | "disable_portfaults"
            | "accelerate"
            | "noaccelerate"
            | "expand_vectornets"
            | "noexpand_vectornets"
            | "autoexpand_vectornets" => {}
            "protect" => {
                self.rest_of_line();
                self.skip_protected_payload("endprotect", true, None);
            }
            "protected" => {
                self.rest_of_line();
                self.skip_protected_payload("endprotected", true, None);
            }
            "endprotect" | "endprotected" => {
                self.rest_of_line();
            }
            "default_nettype" => {
                let Some(val) = self.line_next() else {
                    self.diag(d.origin, "`default_nettype needs a value".into());
                    return;
                };
                self.default_nettype = val.text.clone();
                self.out.default_nettypes.push((self.out.tokens.len() as u32, val.text));
            }
            "default_decay_time" | "default_trireg_strength" => {
                if self.line_next().is_none() {
                    self.diag(d.origin, format!("`{name} needs a value"));
                }
            }
            "unconnected_drive" => {
                if !self.line_next().is_some_and(|t| matches!(&*t.text, "pull0" | "pull1")) {
                    self.diag(d.origin, "`unconnected_drive needs pull0 or pull1".into());
                }
            }
            "pragma" => {
                let rest = self.rest_of_line();
                if !rest.first().is_some_and(|t| matches!(t.kind, Kind::Identifier | Kind::Keyword)) {
                    self.diag(d.origin, "`pragma needs a name".into());
                } else if rest.first().is_some_and(|t| &*t.text == "protect") {
                    let ks = self.opts.protect_key_store.clone();
                    self.handle_pragma_protect(d, &rest, ks);
                }
            }
            "line" => {
                let rest = self.rest_of_line();
                let parsed_num = rest.first().and_then(|t| {
                    (t.kind == Kind::IntegerLiteral).then(|| t.text.parse::<usize>().ok().filter(|&n| n >= 1)).flatten()
                });
                let parsed_lvl = rest.get(2).and_then(|t| match &*t.text {
                    "0" => Some(0u8),
                    "1" => Some(1u8),
                    "2" => Some(2u8),
                    _ => None,
                });
                let ok = rest.len() == 3
                    && parsed_num.is_some()
                    && rest[1].kind == Kind::StringLiteral
                    && parsed_lvl.is_some();
                if !ok {
                    self.diag(d.origin, "`line needs a line number, a \"file\" and a level 0, 1 or 2".into());
                } else {
                    let target_line = parsed_num.unwrap();
                    let raw_file = &*rest[1].text;
                    let fname: Arc<str> = Arc::from(raw_file.trim_matches('"'));
                    let level = parsed_lvl.unwrap();
                    let phys = self.line_of(d.origin);
                    if let Some(frame) = self.frames.iter_mut().rev().find(|f| f.file.is_some()) {
                        frame.line_override = Some((phys, fname.clone(), target_line));
                    }
                    self.out.line_directives.push((self.out.tokens.len() as u32, target_line as u32, fname, level));
                }
            }
            "timescale" => {
                let rest = self.rest_of_line();
                if rest.iter().all(|t| t.kind != Kind::Directive) {
                    let spec: String = rest.iter().map(|t| &*t.text).collect();
                    match timescale_spec(&spec) {
                        Ok((u, p)) => {
                            let tok_idx = self.out.tokens.len() as u32;
                            self.time_unit = u;
                            self.time_spec = Some((u, p));
                            self.out.timescales.push((tok_idx, u));
                            self.out.timescale_specs.push((tok_idx, Some((u, p))));
                        }
                        Err(msg) => self.diag(d.origin, msg),
                    }
                }
            }
            _ => {
                self.rest_of_line();
            }
        }
    }

    pub(super) fn line_of(&mut self, o: Origin) -> usize {
        let src = &self.sources[o.file as usize];
        let off = (o.offset as usize).min(src.len()) as u32;
        let starts = self.line_starts.entry(o.file).or_insert_with(|| {
            std::iter::once(0)
                .chain(src.bytes().enumerate().filter(|&(_, b)| b == b'\n').map(|(i, _)| i as u32 + 1))
                .collect()
        });
        starts.partition_point(|&s| s <= off)
    }

    // ---- conditionals -----------------------------------------------------

    /// Reads the condition after `ifdef/`ifndef/`elsif: a name or, from
    /// 1800-2023, a parenthesized expression of names, !, &&, ||, -> and <->.
    pub(super) fn condition(&mut self, d: &T) -> bool {
        let Some(first) = self.line_next() else {
            self.diag(d.origin, "missing macro name".into());
            return false;
        };
        if &*first.text != "(" {
            if !matches!(first.kind, Kind::Identifier | Kind::Keyword) {
                self.diag(
                    first.origin,
                    format!("expected macro name after conditional directive, found '{}'", first.text),
                );
                return false;
            }
            return self.is_defined(&first.text);
        }
        let open_origin = first.origin;
        // Gather to the matching ')' and evaluate.
        let mut toks = vec![first];
        let mut depth = 1;
        while depth > 0 {
            let Some(t) = self.line_next() else { break };
            match &*t.text {
                "(" => depth += 1,
                ")" => depth -= 1,
                _ => {}
            }
            toks.push(t);
        }
        if depth > 0 {
            self.diag(open_origin, "unterminated '(' in conditional directive expression".into());
            return false;
        }
        let mut i = 0;
        let mut ok = true;
        let v = self.cond_expr(&toks, &mut i, open_origin, &mut ok);
        if ok && i != toks.len() {
            self.diag(toks[i].origin, format!("unexpected '{}' in conditional directive expression", toks[i].text));
            return false;
        }
        ok && v
    }

    /// Evaluates IEEE 1800-2023 §22.6 conditional directive implication/equivalence
    /// (`->`, `<->`), which have lower precedence than `||` and are right-associative.
    fn cond_expr(&mut self, t: &[T], i: &mut usize, fallback: Origin, ok: &mut bool) -> bool {
        let lhs = self.cond_or(t, i, fallback, ok);
        if *ok && *i < t.len() && matches!(&*t[*i].text, "->" | "<->") {
            let op = t[*i].text.clone();
            let op_origin = t[*i].origin;
            *i += 1;
            let rhs = self.cond_expr(t, i, op_origin, ok);
            return match &*op {
                "->" => !lhs || rhs,
                _ => lhs == rhs,
            };
        }
        lhs
    }

    /// Evaluates left-associative `||` in conditional directive expressions.
    fn cond_or(&mut self, t: &[T], i: &mut usize, fallback: Origin, ok: &mut bool) -> bool {
        let mut v = self.cond_and(t, i, fallback, ok);
        while *ok && *i < t.len() && &*t[*i].text == "||" {
            let op_origin = t[*i].origin;
            *i += 1;
            let r = self.cond_and(t, i, op_origin, ok);
            v = v || r;
        }
        v
    }

    /// Evaluates left-associative `&&` in conditional directive expressions.
    fn cond_and(&mut self, t: &[T], i: &mut usize, fallback: Origin, ok: &mut bool) -> bool {
        let mut v = self.cond_unary(t, i, fallback, ok);
        while *ok && *i < t.len() && &*t[*i].text == "&&" {
            let op_origin = t[*i].origin;
            *i += 1;
            let r = self.cond_unary(t, i, op_origin, ok);
            v = v && r;
        }
        v
    }

    fn cond_unary(&mut self, t: &[T], i: &mut usize, fallback: Origin, ok: &mut bool) -> bool {
        let Some(tok) = t.get(*i) else {
            if *ok {
                self.diag(fallback, "expected macro name or '(' in conditional directive expression".into());
                *ok = false;
            }
            return false;
        };
        let tok_origin = tok.origin;
        let tok_kind = tok.kind;
        let tok_text = tok.text.clone();
        *i += 1;
        match &*tok_text {
            "!" => !self.cond_unary(t, i, tok_origin, ok),
            "(" => {
                let v = self.cond_expr(t, i, tok_origin, ok);
                if *ok {
                    if t.get(*i).is_some_and(|x| &*x.text == ")") {
                        *i += 1;
                    } else {
                        self.diag(tok_origin, "expected ')' in conditional directive expression".into());
                        *ok = false;
                    }
                }
                v
            }
            ")" | "&&" | "||" | "->" | "<->" => {
                if *ok {
                    self.diag(tok_origin, format!("unexpected '{tok_text}' in conditional directive expression"));
                    *ok = false;
                }
                false
            }
            name => {
                if !matches!(tok_kind, Kind::Identifier | Kind::Keyword) {
                    if *ok {
                        self.diag(
                            tok_origin,
                            format!("expected macro name in conditional directive expression, found '{name}'"),
                        );
                        *ok = false;
                    }
                    return false;
                }
                self.is_defined(name)
            }
        }
    }

    /// Skips the rest of a branch not taken; stops after the `elsif/`else
    /// that takes over, or after the `endif.
    pub(super) fn skip_branch(&mut self, mut from: Origin) {
        let mut depth = 0;
        while let Some(t) = self.frame_next() {
            if t.kind != Kind::Directive {
                continue;
            }
            let name = &t.text[1..];
            if depth == 0 && matches!(name, "endif" | "elsif" | "else") && t.origin.file == from.file {
                self.out.skipped.push((from.file, from.offset, t.origin.offset));
            }
            match name {
                "ifdef" | "ifndef" => depth += 1,
                "endif" if depth > 0 => depth -= 1,
                "endif" => {
                    self.out.conditionals.push(CondEvent { origin: t.origin, kind: CondKind::Endif, taken: true });
                    self.conds.pop();
                    return;
                }
                "elsif" if depth == 0 => {
                    let taken = self.conds.last().is_none_or(|c| c.taken);
                    let cond = self.condition(&t);
                    let take_now = !taken && cond;
                    self.out.conditionals.push(CondEvent { origin: t.origin, kind: CondKind::Elsif, taken: take_now });
                    if take_now {
                        if let Some(c) = self.conds.last_mut() {
                            c.taken = true;
                        }
                        return;
                    }
                    from = t.origin;
                }
                "else" if depth == 0 => {
                    let taken = self.conds.last().is_none_or(|c| c.taken);
                    let take_now = !taken;
                    self.out.conditionals.push(CondEvent { origin: t.origin, kind: CondKind::Else, taken: take_now });
                    if take_now {
                        if let Some(c) = self.conds.last_mut() {
                            c.taken = true;
                        }
                        return;
                    }
                    from = t.origin;
                }
                _ => {}
            }
        }
        // Reached EOF without a closing `endif: record the trailing skipped region.
        if let Some(src) = self.sources.get(from.file as usize) {
            let eof = src.len() as u32;
            if eof > from.offset {
                self.out.skipped.push((from.file, from.offset, eof));
            }
        }
    }

    pub(super) fn skip_to_endif(&mut self, from: Origin) {
        if let Some(c) = self.conds.last_mut() {
            c.taken = true;
        }
        self.skip_branch(from);
    }

    /// Next token of the current frame only (conditionals do not cross files).
    fn frame_next(&mut self) -> Option<T> {
        let f = self.frames.last_mut()?;
        f.toks.pop_front()
    }
}
