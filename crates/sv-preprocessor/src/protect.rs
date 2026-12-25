//! IEEE 1735-2014 in-memory IP protection envelope parsing, rights evaluation, decryption,
//! and zero-leak diagnostic redaction.
//!
//! Decrypted plaintext is never persisted to disk and never inserted into [`crate::Output::sources`].
//! Temporary plaintext buffers are explicitly wiped before deallocation, and diagnostics originating
//! inside protected regions are redacted whenever the envelope's [`ProtectRights`] forbid source
//! disclosure.

use std::collections::{HashMap, HashSet};
use std::fmt;

/// Encoding applied to `key_block` / `data_block` payloads in IEEE 1735-2014 `` `pragma protect ``.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub enum ProtectEncoding {
    /// RFC 4648 Base64 encoding (IEEE 1735-2014 `encoding=(enctype="base64")`).
    #[default]
    Base64,
    /// Unencoded raw byte payload (`encoding=(enctype="raw")`).
    Raw,
}

impl ProtectEncoding {
    /// Parses an IEEE 1735 `enctype` string (case-insensitive).
    pub fn parse(s: &str) -> Option<Self> {
        match s.trim().trim_matches('"').to_ascii_lowercase().as_str() {
            "base64" => Some(Self::Base64),
            "raw" => Some(Self::Raw),
            _ => None,
        }
    }

    /// Returns the canonical IEEE 1735 `enctype` label.
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Base64 => "base64",
            Self::Raw => "raw",
        }
    }
}

/// IEEE 1735-2014 `error_handling` rights policy for diagnostics originating inside protected IP.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub enum ProtectErrorHandling {
    /// Suppress diagnostic details completely (redacted summary only).
    Silent,
    /// Emit a redacted diagnostic pointing only to the outer envelope without internal details.
    #[default]
    Redacted,
    /// Delegate error reporting with redacted internal details.
    Delegated,
    /// Allow full unredacted diagnostics (only effective when `debug_allowed == true`).
    Plain,
}

impl ProtectErrorHandling {
    /// Parses an IEEE 1735 `error_handling` value (case-insensitive).
    pub fn parse(s: &str) -> Option<Self> {
        match s.trim().trim_matches('"').to_ascii_lowercase().as_str() {
            "silent" => Some(Self::Silent),
            "redacted" => Some(Self::Redacted),
            "delegated" => Some(Self::Delegated),
            "plain" | "verbose" => Some(Self::Plain),
            _ => None,
        }
    }
}

/// Evaluated IEEE 1735-2014 rights block attached to a protected envelope.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ProtectRights {
    /// Diagnostic redaction policy (defaults to [`ProtectErrorHandling::Redacted`]).
    pub error_handling: ProtectErrorHandling,
    /// Whether source/symbol debugging inside the envelope is permitted (defaults to `false`).
    pub debug_allowed: bool,
    /// Declared viewport grants `(object, access)` from `viewport = (object = "...", access = "...")`.
    pub viewports: Vec<(String, String)>,
    /// Optional license feature required to decrypt this envelope (`decrypt_license`).
    pub decrypt_license: Option<String>,
}

impl Default for ProtectRights {
    fn default() -> Self {
        Self {
            error_handling: ProtectErrorHandling::Redacted,
            debug_allowed: false,
            viewports: Vec::new(),
            decrypt_license: None,
        }
    }
}

impl ProtectRights {
    /// Returns `true` only when the envelope explicitly permits disclosing decrypted source details
    /// in diagnostics (`debug_allowed == true` and `error_handling == ProtectErrorHandling::Plain`).
    pub const fn disclose_source(&self) -> bool {
        self.debug_allowed && matches!(self.error_handling, ProtectErrorHandling::Plain)
    }

    /// Returns `true` if a viewport explicitly grants `access` (or `"all"`) to `object`.
    pub fn has_viewport(&self, object: &str, access: &str) -> bool {
        self.viewports
            .iter()
            .any(|(obj, acc)| obj == object && (acc.eq_ignore_ascii_case(access) || acc.eq_ignore_ascii_case("all")))
    }
}

/// Metadata passed to [`ProtectKeyStore::resolve_key`] when decrypting an IEEE 1735-2014 envelope.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ProtectKeyRequest<'a> {
    /// `key_keyowner` attribute, if present.
    pub key_owner: Option<&'a str>,
    /// `key_keyname` attribute, if present.
    pub key_name: Option<&'a str>,
    /// `key_method` attribute, if present.
    pub key_method: Option<&'a str>,
    /// `data_method` attribute (e.g. `"aes128-cbc"` or `"xor-cbc"`).
    pub data_method: Option<&'a str>,
    /// Decoded bytes from `key_block`, if present in the envelope.
    pub encrypted_key_block: Option<&'a [u8]>,
}

/// Key-store callback interface used by [`crate::Preprocessor`] to resolve session keys and verify
/// `decrypt_license` entitlements strictly in memory.
pub trait ProtectKeyStore: Send + Sync + std::panic::RefUnwindSafe + fmt::Debug {
    /// Resolves the symmetric session key bytes for `req`, or `None` if unavailable/unauthorized.
    fn resolve_key(&self, req: &ProtectKeyRequest<'_>) -> Option<Vec<u8>>;

    /// Returns `true` when the caller holds the requested `decrypt_license` feature.
    fn has_license(&self, _license: &str) -> bool {
        true
    }
}

/// In-memory key store mapping `(key_owner, key_name)` to symmetric key bytes and tracking granted
/// license names.
#[derive(Clone, Debug, Default)]
pub struct StaticKeyStore {
    keys: HashMap<(String, String), Vec<u8>>,
    licenses: Option<HashSet<String>>,
}

impl StaticKeyStore {
    /// Creates an empty [`StaticKeyStore`].
    pub fn new() -> Self {
        Self::default()
    }

    /// Registers a symmetric key for `(key_owner, key_name)`.
    pub fn with_key(mut self, key_owner: impl Into<String>, key_name: impl Into<String>, key: Vec<u8>) -> Self {
        self.keys.insert((key_owner.into(), key_name.into()), key);
        self
    }

    /// Restricts `decrypt_license` checks to the explicitly granted license names.
    pub fn with_licenses<I, S>(mut self, licenses: I) -> Self
    where
        I: IntoIterator<Item = S>,
        S: Into<String>,
    {
        self.licenses = Some(licenses.into_iter().map(Into::into).collect());
        self
    }
}

impl ProtectKeyStore for StaticKeyStore {
    fn resolve_key(&self, req: &ProtectKeyRequest<'_>) -> Option<Vec<u8>> {
        let owner = req.key_owner.unwrap_or_default().to_string();
        let name = req.key_name.unwrap_or_default().to_string();
        self.keys.get(&(owner, name)).cloned()
    }

    fn has_license(&self, license: &str) -> bool {
        match &self.licenses {
            None => true,
            Some(set) => set.contains(license),
        }
    }
}

/// Recorded metadata for one IEEE 1735-2014 protected envelope encountered during preprocessing.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ProtectEnvelopeInfo {
    /// Outer source file index in `Output::files`.
    pub file: u32,
    /// Byte offset of the opening `` `pragma protect `` directive in `file`.
    pub start_offset: u32,
    /// Exclusive byte offset of the closing `` `pragma protect end_protected `` directive in `file`.
    pub end_offset: u32,
    /// First output token index emitted from this protected envelope (inclusive).
    pub token_start: u32,
    /// Exclusive end output token index emitted from this protected envelope.
    pub token_end: u32,
    /// Exact disjoint half-open `[start, end)` output token intervals belonging to this
    /// protected envelope (including tokens expanded outside the envelope from macros defined
    /// inside it), preventing intervening public tokens from being swallowed.
    pub token_spans: Vec<(u32, u32)>,
    /// Key owner (`key_keyowner`).
    pub key_owner: Option<String>,
    /// Key name (`key_keyname`).
    pub key_name: Option<String>,
    /// Key method (`key_method`).
    pub key_method: Option<String>,
    /// Data cipher method (`data_method`).
    pub data_method: Option<String>,
    /// Payload encoding (`encoding`).
    pub encoding: ProtectEncoding,
    /// Evaluated rights block governing debugging, viewports, license, and diagnostic redaction.
    pub rights: ProtectRights,
    /// `true` if decryption succeeded and tokens were injected into the token stream.
    pub decrypted: bool,
}

impl ProtectEnvelopeInfo {
    /// Records output token index `token_idx` as belonging to this protected envelope,
    /// coalescing contiguous indices into disjoint half-open `[start, end)` intervals.
    pub fn record_token(&mut self, token_idx: u32) {
        if self.token_start == u32::MAX {
            self.token_start = token_idx;
            self.token_end = token_idx + 1;
        } else {
            self.token_end = self.token_end.max(token_idx + 1);
        }
        if let Some(last) = self.token_spans.last_mut() {
            if last.1 == token_idx {
                last.1 = token_idx + 1;
                return;
            }
            if token_idx >= last.0 && token_idx < last.1 {
                return;
            }
        }
        self.token_spans.push((token_idx, token_idx + 1));
    }

    /// Returns `true` when `token_idx` belongs to this protected envelope.
    #[inline]
    pub fn contains_token(&self, token_idx: u32) -> bool {
        if !self.token_spans.is_empty() {
            self.token_spans.iter().any(|&(s, e)| token_idx >= s && token_idx < e)
        } else {
            self.token_start < self.token_end && token_idx >= self.token_start && token_idx < self.token_end
        }
    }
}

/// Zero-leak redacted diagnostic text used when [`ProtectRights::disclose_source`] is `false`.
pub const REDACTED_PROTECTED_DIAG: &str =
    "error in IEEE 1735 protected IP region (details redacted by envelope rights)";

/// Returns a redacted diagnostic message when `rights` forbid source disclosure, or the original
/// message when `rights.disclose_source()` is `true`.
pub fn redact_protected_message(rights: &ProtectRights, original: &str) -> String {
    if rights.disclose_source() {
        original.to_string()
    } else {
        REDACTED_PROTECTED_DIAG.to_string()
    }
}

/// Overwrites `buf` with zeroes before releasing memory.
pub fn wipe_bytes(buf: &mut Vec<u8>) {
    for b in buf.iter_mut() {
        // Volatile write prevents dead-store elimination of the zeroization pass.
        unsafe { std::ptr::write_volatile(b, 0) };
    }
    buf.clear();
}

/// Encodes `input` using RFC 4648 Base64 with 64-character line wrapping.
pub fn base64_encode(input: &[u8]) -> String {
    const TABLE: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let cap = input.len().div_ceil(3) * 4 + input.len() / 48 + 4;
    let mut out = Vec::with_capacity(cap);
    let mut col = 0usize;
    let mut push_byte = |b: u8| {
        if col == 64 {
            out.push(b'\n');
            col = 0;
        }
        out.push(b);
        col += 1;
    };
    let mut i = 0;
    while i < input.len() {
        let b0 = input[i];
        let b1 = if i + 1 < input.len() { input[i + 1] } else { 0 };
        let b2 = if i + 2 < input.len() { input[i + 2] } else { 0 };
        let n = ((b0 as u32) << 16) | ((b1 as u32) << 8) | (b2 as u32);
        push_byte(TABLE[((n >> 18) & 0x3f) as usize]);
        push_byte(TABLE[((n >> 12) & 0x3f) as usize]);
        push_byte(if i + 1 < input.len() { TABLE[((n >> 6) & 0x3f) as usize] } else { b'=' });
        push_byte(if i + 2 < input.len() { TABLE[(n & 0x3f) as usize] } else { b'=' });
        i += 3;
    }
    // Every pushed byte is pure ASCII (`A-Za-z0-9+/=\n`).
    String::from_utf8(out).expect("base64 output is valid ASCII")
}

/// Decodes RFC 4648 Base64 text, ignoring ASCII whitespace per IEEE 1735-2014.
pub fn base64_decode(input: &str) -> Result<Vec<u8>, String> {
    let mut vals = Vec::with_capacity(input.len());
    for b in input.bytes() {
        if b.is_ascii_whitespace() {
            continue;
        }
        let v = match b {
            b'A'..=b'Z' => b - b'A',
            b'a'..=b'z' => b - b'a' + 26,
            b'0'..=b'9' => b - b'0' + 52,
            b'+' => 62,
            b'/' => 63,
            b'=' => 64,
            _ => {
                const HEX: &[u8; 16] = b"0123456789abcdef";
                let mut msg = String::with_capacity(24);
                msg.push_str("invalid base64 byte 0x");
                msg.push(HEX[(b >> 4) as usize] as char);
                msg.push(HEX[(b & 0x0f) as usize] as char);
                return Err(msg);
            }
        };
        vals.push(v);
    }
    if vals.len() % 4 != 0 {
        return Err("invalid base64 length".into());
    }
    let mut out = Vec::with_capacity((vals.len() / 4) * 3);
    for chunk in vals.chunks_exact(4) {
        if chunk[0] >= 64 || chunk[1] >= 64 {
            return Err("invalid base64 padding".into());
        }
        out.push((chunk[0] << 2) | (chunk[1] >> 4));
        if chunk[2] != 64 {
            out.push((chunk[1] << 4) | (chunk[2] >> 2));
            if chunk[3] != 64 {
                out.push((chunk[2] << 6) | chunk[3]);
            }
        } else if chunk[3] != 64 {
            return Err("invalid base64 padding".into());
        }
    }
    Ok(out)
}

fn xor_cbc_keystream_block(key: &[u8], prev_cipher: &[u8; 16], block_idx: u64) -> [u8; 16] {
    let mut state = [0u8; 16];
    let idx_bytes = block_idx.to_le_bytes();
    for i in 0..16 {
        let kb = key[i % key.len()];
        let ib = idx_bytes[i % 8];
        let mut x = prev_cipher[i] ^ kb ^ ib ^ (i as u8).wrapping_mul(0x9e);
        x = x.rotate_left(((i as u32) % 7) + 1).wrapping_add(kb.wrapping_mul(0x6d));
        state[i] = x;
    }
    // Two diffusion rounds.
    for _ in 0..2 {
        for i in 0..16 {
            let next = state[(i + 1) % 16];
            state[i] = state[i].wrapping_add(next.rotate_left(3)) ^ key[(i + 5) % key.len()];
        }
    }
    state
}

fn pkcs7_pad(data: &[u8]) -> Vec<u8> {
    let pad_len = 16 - (data.len() % 16);
    let mut out = Vec::with_capacity(data.len() + pad_len);
    out.extend_from_slice(data);
    out.resize(data.len() + pad_len, pad_len as u8);
    out
}

fn pkcs7_unpad(mut data: Vec<u8>) -> Result<Vec<u8>, String> {
    let Some(&pad) = data.last() else {
        return Err("empty decrypted payload".into());
    };
    let pad_len = pad as usize;
    if pad_len == 0 || pad_len > 16 || pad_len > data.len() {
        return Err("invalid PKCS#7 padding (wrong decryption key or corrupt payload)".into());
    }
    if !data[data.len() - pad_len..].iter().all(|&b| b == pad) {
        return Err("invalid PKCS#7 padding (wrong decryption key or corrupt payload)".into());
    }
    data.truncate(data.len() - pad_len);
    Ok(data)
}

/// Encrypts `plaintext` with `data_method` (`"xor-cbc"` or `"aes128-cbc"`) using `key` and a
/// 16-byte `iv`, prepending `iv` to the ciphertext (IEEE 1735-2014 CBC layout).
pub fn encrypt_payload(data_method: &str, key: &[u8], iv: &[u8; 16], plaintext: &[u8]) -> Result<Vec<u8>, String> {
    if key.is_empty() {
        return Err("empty encryption key".into());
    }
    let padded = pkcs7_pad(plaintext);
    let mut out = Vec::with_capacity(16 + padded.len());
    out.extend_from_slice(iv);
    let method = data_method.trim().trim_matches('"').to_ascii_lowercase();
    match method.as_str() {
        "xor-cbc" => {
            let mut prev = *iv;
            for (blk_idx, chunk) in padded.chunks_exact(16).enumerate() {
                let ks = xor_cbc_keystream_block(key, &prev, blk_idx as u64);
                let mut ct = [0u8; 16];
                for i in 0..16 {
                    ct[i] = chunk[i] ^ ks[i];
                }
                out.extend_from_slice(&ct);
                prev = ct;
            }
            Ok(out)
        }
        "aes128-cbc" => {
            if key.len() != 16 {
                return Err("aes128-cbc requires a 16-byte key".into());
            }
            let rk = aes128_expand_key(key.try_into().expect("16 bytes"));
            let mut prev = *iv;
            for chunk in padded.chunks_exact(16) {
                let mut block = [0u8; 16];
                for i in 0..16 {
                    block[i] = chunk[i] ^ prev[i];
                }
                let ct = aes128_encrypt_block(&block, &rk);
                out.extend_from_slice(&ct);
                prev = ct;
            }
            Ok(out)
        }
        other => Err(format!("unsupported IEEE 1735 data_method '{other}'")),
    }
}

/// Decrypts an IV-prefixed ciphertext payload using `data_method` (`"xor-cbc"` or `"aes128-cbc"`).
pub fn decrypt_payload(data_method: &str, key: &[u8], ciphertext: &[u8]) -> Result<Vec<u8>, String> {
    if key.is_empty() {
        return Err("empty decryption key".into());
    }
    if ciphertext.len() < 32 || ciphertext.len() % 16 != 0 {
        return Err("invalid ciphertext length".into());
    }
    let iv: [u8; 16] = ciphertext[..16].try_into().expect("16 bytes");
    let body = &ciphertext[16..];
    let method = data_method.trim().trim_matches('"').to_ascii_lowercase();
    let mut plain = Vec::with_capacity(body.len());
    match method.as_str() {
        "xor-cbc" => {
            let mut prev = iv;
            for (blk_idx, chunk) in body.chunks_exact(16).enumerate() {
                let ks = xor_cbc_keystream_block(key, &prev, blk_idx as u64);
                for i in 0..16 {
                    plain.push(chunk[i] ^ ks[i]);
                }
                prev.copy_from_slice(chunk);
            }
        }
        "aes128-cbc" => {
            if key.len() != 16 {
                return Err("aes128-cbc requires a 16-byte key".into());
            }
            let rk = aes128_expand_key(key.try_into().expect("16 bytes"));
            let mut prev = iv;
            for chunk in body.chunks_exact(16) {
                let block: [u8; 16] = chunk.try_into().expect("16 bytes");
                let dec = aes128_decrypt_block(&block, &rk);
                for i in 0..16 {
                    plain.push(dec[i] ^ prev[i]);
                }
                prev = block;
            }
        }
        other => return Err(format!("unsupported IEEE 1735 data_method '{other}'")),
    }
    pkcs7_unpad(plain)
}

/// Rejects characters that could break out of IEEE 1735 double-quoted pragma attributes
/// or inject additional `` `pragma `` / SystemVerilog lines.
fn validate_pragma_attr_value(field: &str, value: &str) -> Result<(), String> {
    if value.bytes().any(|b| matches!(b, b'"' | b'\r' | b'\n' | b'\0' | b'\\')) {
        return Err(format!(
            "IEEE 1735 metadata field '{field}' must not contain quotes, backslashes, newlines, or NUL bytes"
        ));
    }
    Ok(())
}

/// Formats a complete IEEE 1735-2014 `` `pragma protect `` envelope encrypting `sv_plaintext`.
#[allow(clippy::too_many_arguments)]
pub fn encrypt_protect_envelope(
    key_owner: &str,
    key_name: &str,
    data_method: &str,
    encoding: ProtectEncoding,
    key: &[u8],
    iv: &[u8; 16],
    rights: &ProtectRights,
    sv_plaintext: &str,
) -> Result<String, String> {
    validate_pragma_attr_value("key_owner", key_owner)?;
    validate_pragma_attr_value("key_name", key_name)?;
    validate_pragma_attr_value("data_method", data_method)?;
    if let Some(ref lic) = rights.decrypt_license {
        validate_pragma_attr_value("decrypt_license", lic)?;
    }
    for (obj, acc) in &rights.viewports {
        validate_pragma_attr_value("viewport.object", obj)?;
        validate_pragma_attr_value("viewport.access", acc)?;
    }
    let ct = encrypt_payload(data_method, key, iv, sv_plaintext.as_bytes())?;
    let mut env = String::new();
    env.push_str("`pragma protect begin_protected\n");
    env.push_str("`pragma protect version = 2\n");
    env.push_str(&format!("`pragma protect key_keyowner = \"{key_owner}\"\n"));
    env.push_str(&format!("`pragma protect key_keyname = \"{key_name}\"\n"));
    env.push_str("`pragma protect key_method = \"symmetric\"\n");
    env.push_str("`pragma protect key_block\n");
    env.push_str(&base64_encode(b"session_key_ref"));
    env.push('\n');
    // Emit rights directives.
    let eh = match rights.error_handling {
        ProtectErrorHandling::Silent => "silent",
        ProtectErrorHandling::Redacted => "redacted",
        ProtectErrorHandling::Delegated => "delegated",
        ProtectErrorHandling::Plain => "plain",
    };
    env.push_str(&format!("`pragma protect error_handling = \"{eh}\"\n"));
    env.push_str(&format!("`pragma protect debug = {}\n", if rights.debug_allowed { "true" } else { "false" }));
    if let Some(ref lic) = rights.decrypt_license {
        env.push_str(&format!("`pragma protect decrypt_license = \"{lic}\"\n"));
    }
    for (obj, acc) in &rights.viewports {
        env.push_str(&format!("`pragma protect viewport = (object = \"{obj}\", access = \"{acc}\")\n"));
    }
    env.push_str(&format!("`pragma protect data_method = \"{data_method}\"\n"));
    match encoding {
        ProtectEncoding::Base64 => {
            env.push_str(&format!("`pragma protect encoding = (enctype = \"{}\")\n", encoding.as_str()));
            env.push_str("`pragma protect data_block\n");
            env.push_str(&base64_encode(&ct));
            env.push('\n');
        }
        ProtectEncoding::Raw => {
            // Emit raw ciphertext directly with explicit `bytes = N` when valid UTF-8 so embedded
            // `\n`pragma protect` sequences round-trip losslessly, or lowercase hex pairs when
            // the ciphertext contains non-UTF-8 bytes.
            match std::str::from_utf8(&ct) {
                Ok(s) => {
                    env.push_str(&format!(
                        "`pragma protect encoding = (enctype = \"{}\", bytes = {})\n",
                        encoding.as_str(),
                        s.len()
                    ));
                    env.push_str("`pragma protect data_block\n");
                    env.push_str(s);
                    env.push('\n');
                }
                Err(_) => {
                    env.push_str(&format!("`pragma protect encoding = (enctype = \"{}\")\n", encoding.as_str()));
                    env.push_str("`pragma protect data_block\n");
                    for b in &ct {
                        env.push_str(&format!("{b:02x}"));
                    }
                    env.push('\n');
                }
            }
        }
    }
    env.push_str("`pragma protect end_protected\n");
    Ok(env)
}

/// Decodes `raw_block` according to `encoding`.
///
/// For [`ProtectEncoding::Raw`], only the single trailing newline delimiter
/// before the closing `` `pragma `` directive is stripped; leading and trailing
/// whitespace bytes belonging to the payload itself are preserved.
pub fn decode_block_payload(encoding: ProtectEncoding, raw_block: &str) -> Result<Vec<u8>, String> {
    match encoding {
        ProtectEncoding::Base64 => base64_decode(raw_block),
        ProtectEncoding::Raw => {
            let body = raw_block.strip_suffix("\r\n").or_else(|| raw_block.strip_suffix('\n')).unwrap_or(raw_block);
            if body.len() >= 64 && body.len() % 2 == 0 && body.bytes().all(|b| b.is_ascii_hexdigit()) {
                let mut out = Vec::with_capacity(body.len() / 2);
                for pair in body.as_bytes().chunks_exact(2) {
                    let s = std::str::from_utf8(pair).map_err(|e| e.to_string())?;
                    out.push(u8::from_str_radix(s, 16).map_err(|e| e.to_string())?);
                }
                Ok(out)
            } else {
                Ok(body.as_bytes().to_vec())
            }
        }
    }
}

/// Active IEEE 1735-2014 `` `pragma protect `` parsing state.
///
/// Per-envelope metadata ([`ActiveProtectEnvelope`]) exists strictly while
/// parsing protect directives and is unrepresentable in [`ProtectState::Outside`].
///
/// - [`ProtectState::SourceAttrs`]: standalone source-encryptor attributes
///   (e.g. `key_keyowner`, `data_method`, `encoding`, `begin`..`end`) before
///   any encrypted block or `begin_protected` marker has been opened. Always
///   cleared on `end`, `reset`, include-pop, or EOF without emitting an
///   unclosed-envelope diagnostic.
/// - [`ProtectState::InEnvelope`]: an opened encrypted envelope (`begin_protected`,
///   `key_block`, `data_block`, or `digest_block`) that requires a matching
///   `` `pragma protect end_protected `` before EOF, include-pop, or a new
///   `begin_protected`.
#[derive(Clone, Debug, Default)]
pub(crate) enum ProtectState {
    #[default]
    Outside,
    SourceAttrs(Box<ActiveProtectEnvelope>),
    InEnvelope(Box<ActiveProtectEnvelope>),
}

impl ProtectState {
    /// Returns `true` when outside any protect state.
    pub fn is_outside(&self) -> bool {
        matches!(self, Self::Outside)
    }

    /// Returns the source file index that opened the current protect state, if any.
    pub fn file(&self) -> Option<u32> {
        self.as_ref().map(|env| env.file)
    }

    /// Enters standalone source-encryptor attribute state anchored at `(file, start_offset)`.
    pub fn enter_source_attrs(&mut self, file: u32, start_offset: u32) -> &mut ActiveProtectEnvelope {
        *self = Self::SourceAttrs(Box::new(ActiveProtectEnvelope::new(file, start_offset)));
        match self {
            Self::SourceAttrs(env) => env,
            _ => unreachable!(),
        }
    }

    /// Starts a fresh encrypted envelope anchored at `(file, start_offset)`.
    pub fn enter_envelope(&mut self, file: u32, start_offset: u32) -> &mut ActiveProtectEnvelope {
        *self = Self::InEnvelope(Box::new(ActiveProtectEnvelope::new(file, start_offset)));
        match self {
            Self::InEnvelope(env) => env,
            _ => unreachable!(),
        }
    }

    /// Promotes accumulated [`ProtectState::SourceAttrs`] into [`ProtectState::InEnvelope`],
    /// or opens a fresh [`ProtectState::InEnvelope`] when currently [`ProtectState::Outside`].
    pub fn promote_or_enter_envelope(&mut self, file: u32, start_offset: u32) -> &mut ActiveProtectEnvelope {
        match std::mem::take(self) {
            Self::InEnvelope(env) | Self::SourceAttrs(env) => {
                *self = Self::InEnvelope(env);
            }
            Self::Outside => {
                *self = Self::InEnvelope(Box::new(ActiveProtectEnvelope::new(file, start_offset)));
            }
        }
        match self {
            Self::InEnvelope(env) => env,
            _ => unreachable!(),
        }
    }

    /// Closes standalone [`ProtectState::SourceAttrs`] on `` `pragma protect end `` without
    /// closing an opened [`ProtectState::InEnvelope`].
    pub fn end_source_attrs(&mut self) {
        if matches!(self, Self::SourceAttrs(_)) {
            *self = Self::Outside;
        }
    }

    /// Returns a shared reference to the active envelope metadata, if any.
    pub fn as_ref(&self) -> Option<&ActiveProtectEnvelope> {
        match self {
            Self::SourceAttrs(env) | Self::InEnvelope(env) => Some(env),
            Self::Outside => None,
        }
    }

    /// Returns a mutable reference to the active envelope metadata, if any.
    pub fn as_mut(&mut self) -> Option<&mut ActiveProtectEnvelope> {
        match self {
            Self::SourceAttrs(env) | Self::InEnvelope(env) => Some(env),
            Self::Outside => None,
        }
    }

    /// Transitions back to [`ProtectState::Outside`], returning any active metadata.
    pub fn take(&mut self) -> Option<Box<ActiveProtectEnvelope>> {
        match std::mem::take(self) {
            Self::SourceAttrs(env) | Self::InEnvelope(env) => Some(env),
            Self::Outside => None,
        }
    }

    /// Transitions back to [`ProtectState::Outside`], returning the envelope only if an
    /// encrypted envelope ([`ProtectState::InEnvelope`]) was left unclosed.
    pub fn take_unclosed_envelope(&mut self) -> Option<Box<ActiveProtectEnvelope>> {
        match std::mem::take(self) {
            Self::InEnvelope(env) => Some(env),
            Self::SourceAttrs(_) | Self::Outside => None,
        }
    }
}

/// Per-envelope metadata accumulated between `` `pragma protect begin_protected `` and
/// `` `pragma protect end_protected `` (or within a source-encryptor attribute block).
#[derive(Clone, Debug)]
pub(crate) struct ActiveProtectEnvelope {
    pub file: u32,
    pub start_offset: u32,
    pub key_owner: Option<String>,
    pub key_name: Option<String>,
    pub key_method: Option<String>,
    pub data_method: Option<String>,
    pub encoding: ProtectEncoding,
    pub encoding_bytes: Option<usize>,
    pub rights: ProtectRights,
    pub encrypted_key_block: Option<Vec<u8>>,
    /// `(global_reg_id, local_out_idx)` for the envelope registered by `data_block`,
    /// updated on `` `pragma protect end_protected ``.
    pub active_envelope_ids: Option<(u32, usize)>,
}

impl ActiveProtectEnvelope {
    /// Creates a fresh envelope anchored at `(file, start_offset)` with default IEEE 1735 rights.
    pub fn new(file: u32, start_offset: u32) -> Self {
        Self {
            file,
            start_offset,
            key_owner: None,
            key_name: None,
            key_method: None,
            data_method: None,
            encoding: ProtectEncoding::default(),
            encoding_bytes: None,
            rights: ProtectRights::default(),
            encrypted_key_block: None,
            active_envelope_ids: None,
        }
    }

    /// Builds a [`ProtectEnvelopeInfo`] snapshot from the active envelope state.
    pub fn to_envelope_info(&self, file: u32, end_offset: u32, decrypted: bool) -> ProtectEnvelopeInfo {
        ProtectEnvelopeInfo {
            file,
            start_offset: self.start_offset,
            end_offset,
            token_start: u32::MAX,
            token_end: u32::MAX,
            token_spans: Vec::new(),
            key_owner: self.key_owner.clone(),
            key_name: self.key_name.clone(),
            key_method: self.key_method.clone(),
            data_method: self.data_method.clone(),
            encoding: self.encoding,
            rights: self.rights.clone(),
            decrypted,
        }
    }

    /// Applies key/value attributes from the remainder of a `` `pragma protect <rest> `` line.
    pub fn apply_pragma_line(&mut self, rest: &str) {
        let trimmed = rest.trim();
        // Handle `viewport = (object = "...", access = "...")` outside quoted strings.
        if let Some(vp_pos) = find_unquoted_keyword(trimmed, "viewport") {
            let after = &trimmed[vp_pos + "viewport".len()..];
            if let (Some(lp), Some(rp)) = (after.find('('), after.rfind(')')) {
                if rp > lp {
                    let inner = &after[lp + 1..rp];
                    let obj = extract_attr(inner, "object");
                    let acc = extract_attr(inner, "access");
                    if let (Some(o), Some(a)) = (obj, acc) {
                        self.rights.viewports.push((o, a));
                    }
                }
            }
        }
        if let Some(v) = extract_attr(trimmed, "key_keyowner") {
            self.key_owner = Some(v);
        }
        if let Some(v) = extract_attr(trimmed, "key_keyname") {
            self.key_name = Some(v);
        }
        if let Some(v) = extract_attr(trimmed, "key_method") {
            self.key_method = Some(v);
        }
        if let Some(v) = extract_attr(trimmed, "data_method") {
            self.data_method = Some(v);
        }
        if let Some(v) = extract_attr(trimmed, "enctype") {
            if let Some(enc) = ProtectEncoding::parse(&v) {
                self.encoding = enc;
                self.encoding_bytes = None;
            }
        }
        if let Some(v) = extract_attr(trimmed, "bytes") {
            if let Ok(n) = v.trim().parse::<usize>() {
                self.encoding_bytes = Some(n);
            }
        }
        if let Some(v) = extract_attr(trimmed, "error_handling") {
            if let Some(eh) = ProtectErrorHandling::parse(&v) {
                self.rights.error_handling = eh;
            }
        }
        if let Some(v) = extract_attr(trimmed, "debug") {
            let low = v.to_ascii_lowercase();
            self.rights.debug_allowed = matches!(low.as_str(), "true" | "1" | "on" | "yes");
        }
        if let Some(v) = extract_attr(trimmed, "decrypt_license") {
            self.rights.decrypt_license = Some(v);
        }
    }
}

/// Finds the first occurrence of identifier `kw` outside double-quoted string values.
fn find_unquoted_keyword(line: &str, kw: &str) -> Option<usize> {
    let bytes = line.as_bytes();
    let kbytes = kw.as_bytes();
    let mut i = 0;
    let mut in_quotes = false;
    while i < bytes.len() {
        if in_quotes {
            if bytes[i] == b'\\' && i + 1 < bytes.len() {
                i += 2;
                continue;
            }
            if bytes[i] == b'"' {
                in_quotes = false;
            }
            i += 1;
            continue;
        }
        if bytes[i] == b'"' {
            in_quotes = true;
            i += 1;
            continue;
        }
        if i + kbytes.len() <= bytes.len() && &bytes[i..i + kbytes.len()] == kbytes {
            let left_ok = i == 0 || !(bytes[i - 1].is_ascii_alphanumeric() || bytes[i - 1] == b'_');
            let end = i + kbytes.len();
            let right_ok = end == bytes.len() || !(bytes[end].is_ascii_alphanumeric() || bytes[end] == b'_');
            if left_ok && right_ok {
                return Some(i);
            }
        }
        i += 1;
    }
    None
}

/// Extracts the value of attribute `key = <val>` from a pragma line, skipping
/// occurrences inside double-quoted string literals so embedded strings cannot
/// spoof IEEE 1735 rights directives.
fn extract_attr(line: &str, key: &str) -> Option<String> {
    let bytes = line.as_bytes();
    let kbytes = key.as_bytes();
    let mut i = 0;
    let mut in_quotes = false;
    while i < bytes.len() {
        if in_quotes {
            if bytes[i] == b'\\' && i + 1 < bytes.len() {
                i += 2;
                continue;
            }
            if bytes[i] == b'"' {
                in_quotes = false;
            }
            i += 1;
            continue;
        }
        if bytes[i] == b'"' {
            in_quotes = true;
            i += 1;
            continue;
        }
        if i + kbytes.len() <= bytes.len() && &bytes[i..i + kbytes.len()] == kbytes {
            let left_ok = i == 0 || !(bytes[i - 1].is_ascii_alphanumeric() || bytes[i - 1] == b'_');
            let mut j = i + kbytes.len();
            let right_ok = j == bytes.len() || !(bytes[j].is_ascii_alphanumeric() || bytes[j] == b'_');
            if left_ok && right_ok {
                while j < bytes.len() && bytes[j].is_ascii_whitespace() {
                    j += 1;
                }
                if j < bytes.len() && bytes[j] == b'=' {
                    j += 1;
                    while j < bytes.len() && bytes[j].is_ascii_whitespace() {
                        j += 1;
                    }
                    if j < bytes.len() && bytes[j] == b'"' {
                        j += 1;
                        let start = j;
                        while j < bytes.len() && bytes[j] != b'"' {
                            j += 1;
                        }
                        return Some(line[start..j].to_string());
                    }
                    let start = j;
                    while j < bytes.len() && !bytes[j].is_ascii_whitespace() && bytes[j] != b',' && bytes[j] != b')' {
                        j += 1;
                    }
                    if j > start {
                        return Some(line[start..j].to_string());
                    }
                }
            }
        }
        i += 1;
    }
    None
}

// ---- FIPS-197 AES-128 block cipher (pure zero-dependency Rust) ----

#[rustfmt::skip]
const AES_SBOX: [u8; 256] = [
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
];

#[rustfmt::skip]
const AES_INV_SBOX: [u8; 256] = [
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
    0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
    0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
    0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
    0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
    0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
    0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
    0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
    0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d,
];

const AES_RCON: [u8; 10] = [0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36];

fn gf_mul(mut a: u8, mut b: u8) -> u8 {
    let mut p = 0u8;
    for _ in 0..8 {
        if (b & 1) != 0 {
            p ^= a;
        }
        let hi = a & 0x80;
        a <<= 1;
        if hi != 0 {
            a ^= 0x1b;
        }
        b >>= 1;
    }
    p
}

fn aes128_expand_key(key: [u8; 16]) -> [[u8; 16]; 11] {
    let mut w = [[0u8; 4]; 44];
    for i in 0..4 {
        w[i] = [key[4 * i], key[4 * i + 1], key[4 * i + 2], key[4 * i + 3]];
    }
    for i in 4..44 {
        let mut t = w[i - 1];
        if i % 4 == 0 {
            t.rotate_left(1);
            for b in &mut t {
                *b = AES_SBOX[*b as usize];
            }
            t[0] ^= AES_RCON[i / 4 - 1];
        }
        for j in 0..4 {
            w[i][j] = w[i - 4][j] ^ t[j];
        }
    }
    let mut rk = [[0u8; 16]; 11];
    for r in 0..11 {
        for c in 0..4 {
            rk[r][4 * c..4 * c + 4].copy_from_slice(&w[4 * r + c]);
        }
    }
    rk
}

fn aes128_encrypt_block(input: &[u8; 16], rk: &[[u8; 16]; 11]) -> [u8; 16] {
    let mut s = *input;
    for i in 0..16 {
        s[i] ^= rk[0][i];
    }
    for (round, rk_round) in rk.iter().enumerate().skip(1) {
        for b in &mut s {
            *b = AES_SBOX[*b as usize];
        }
        // ShiftRows
        let t = s;
        s[1] = t[5];
        s[5] = t[9];
        s[9] = t[13];
        s[13] = t[1];
        s[2] = t[10];
        s[6] = t[14];
        s[10] = t[2];
        s[14] = t[6];
        s[3] = t[15];
        s[7] = t[3];
        s[11] = t[7];
        s[15] = t[11];
        if round < 10 {
            // MixColumns
            for c in 0..4 {
                let i = 4 * c;
                let (a0, a1, a2, a3) = (s[i], s[i + 1], s[i + 2], s[i + 3]);
                s[i] = gf_mul(2, a0) ^ gf_mul(3, a1) ^ a2 ^ a3;
                s[i + 1] = a0 ^ gf_mul(2, a1) ^ gf_mul(3, a2) ^ a3;
                s[i + 2] = a0 ^ a1 ^ gf_mul(2, a2) ^ gf_mul(3, a3);
                s[i + 3] = gf_mul(3, a0) ^ a1 ^ a2 ^ gf_mul(2, a3);
            }
        }
        for i in 0..16 {
            s[i] ^= rk_round[i];
        }
    }
    s
}

fn aes128_decrypt_block(input: &[u8; 16], rk: &[[u8; 16]; 11]) -> [u8; 16] {
    let mut s = *input;
    for i in 0..16 {
        s[i] ^= rk[10][i];
    }
    for round in (0..10).rev() {
        // InvShiftRows
        let t = s;
        s[1] = t[13];
        s[5] = t[1];
        s[9] = t[5];
        s[13] = t[9];
        s[2] = t[10];
        s[6] = t[14];
        s[10] = t[2];
        s[14] = t[6];
        s[3] = t[7];
        s[7] = t[11];
        s[11] = t[15];
        s[15] = t[3];
        for b in &mut s {
            *b = AES_INV_SBOX[*b as usize];
        }
        for i in 0..16 {
            s[i] ^= rk[round][i];
        }
        if round > 0 {
            // InvMixColumns
            for c in 0..4 {
                let i = 4 * c;
                let (a0, a1, a2, a3) = (s[i], s[i + 1], s[i + 2], s[i + 3]);
                s[i] = gf_mul(14, a0) ^ gf_mul(11, a1) ^ gf_mul(13, a2) ^ gf_mul(9, a3);
                s[i + 1] = gf_mul(9, a0) ^ gf_mul(14, a1) ^ gf_mul(11, a2) ^ gf_mul(13, a3);
                s[i + 2] = gf_mul(13, a0) ^ gf_mul(9, a1) ^ gf_mul(14, a2) ^ gf_mul(11, a3);
                s[i + 3] = gf_mul(11, a0) ^ gf_mul(13, a1) ^ gf_mul(9, a2) ^ gf_mul(14, a3);
            }
        }
    }
    s
}

#[cfg(kani)]
mod kani_proofs {
    use super::*;

    /// Proves that `pkcs7_pad` followed by `pkcs7_unpad` never panics, always produces a non-empty
    /// 16-byte-aligned block with valid `1 <= pad <= 16` trailer bytes, and recovers the exact
    /// original plaintext for all symbolic inputs of length `0..=4` (empty through non-empty partial block).
    #[kani::proof]
    #[kani::unwind(18)]
    fn kani_pkcs7_pad_unpad_roundtrip_and_bounds() {
        let raw: [u8; 4] = kani::any();
        let len: usize = kani::any();
        kani::assume(len <= raw.len());

        let input = &raw[..len];
        let padded = pkcs7_pad(input);
        assert_eq!(padded.len(), 16);
        let pad_len = 16 - len;
        assert!((1..=16).contains(&pad_len));
        assert_eq!(*padded.last().unwrap(), pad_len as u8);

        let unpadded = pkcs7_unpad(padded).expect("valid PKCS#7 padding must always unpad");
        assert_eq!(unpadded.as_slice(), input);
    }

    /// Proves the exact 16-byte block-alignment boundary of `pkcs7_pad` -> `pkcs7_unpad`:
    /// a 16-byte plaintext always receives a full 16-byte `0x10` padding block (`len == 32`)
    /// and unpads back to the exact 16-byte input without underflow or panic.
    #[kani::proof]
    #[kani::unwind(34)]
    fn kani_pkcs7_full_block_boundary_roundtrip() {
        let block: [u8; 16] = kani::any();
        let padded = pkcs7_pad(&block);
        assert_eq!(padded.len(), 32);
        assert_eq!(*padded.last().unwrap(), 16u8);
        let unpadded = pkcs7_unpad(padded).expect("16-byte full-block padding must unpad");
        assert_eq!(unpadded.as_slice(), &block);
    }

    /// Proves `pkcs7_unpad` never panics, never indexes OOB, and never underflows `data.len() - pad_len`
    /// on ANY arbitrary symbolic byte vector up to 20 bytes, and enforces `1 <= pad <= 16` and `pad <= len`.
    #[kani::proof]
    #[kani::unwind(24)]
    fn kani_pkcs7_unpad_arbitrary_input_panic_free_and_bounds() {
        let raw: [u8; 20] = kani::any();
        let len: usize = kani::any();
        kani::assume(len <= raw.len());

        let res = pkcs7_unpad(raw[..len].to_vec());
        match res {
            Ok(out) => {
                assert!(len >= 1);
                let pad = raw[len - 1] as usize;
                assert!((1..=16).contains(&pad));
                assert!(pad <= len);
                assert_eq!(out.len(), len - pad);
                let mut i = len - pad;
                while i < len {
                    assert_eq!(raw[i], pad as u8);
                    i += 1;
                }
            }
            Err(_) => {
                if len >= 1 {
                    let pad = raw[len - 1] as usize;
                    let valid_range = (1..=16).contains(&pad) && pad <= len;
                    if valid_range {
                        let mut all_match = true;
                        let mut i = len - pad;
                        while i < len {
                            if raw[i] != pad as u8 {
                                all_match = false;
                            }
                            i += 1;
                        }
                        assert!(!all_match);
                    }
                }
            }
        }
    }

    /// Proves zero-leak diagnostic redaction: whenever `ProtectRights` forbid source disclosure
    /// (`!debug_allowed || error_handling != Plain`), `redact_protected_message` NEVER leaks any
    /// raw secret token and always emits `REDACTED_PROTECTED_DIAG`.
    #[kani::proof]
    #[kani::unwind(80)]
    fn kani_redact_protected_message_zero_leak() {
        let eh_tag: u8 = kani::any();
        kani::assume(eh_tag < 4);
        let error_handling = match eh_tag {
            0 => ProtectErrorHandling::Silent,
            1 => ProtectErrorHandling::Redacted,
            2 => ProtectErrorHandling::Delegated,
            _ => ProtectErrorHandling::Plain,
        };
        let debug_allowed: bool = kani::any();
        let rights = ProtectRights { error_handling, debug_allowed, viewports: Vec::new(), decrypt_license: None };

        // Construct a symbolic ASCII diagnostic containing a secret internal identifier token.
        let secret_byte: u8 = kani::any();
        kani::assume((b'A'..=b'Z').contains(&secret_byte));
        let msg_bytes = [b'S', b'E', b'C', b'R', b'E', b'T', b'_', b'K', b'E', b'Y', b'_', secret_byte];
        // SAFETY: Every byte in `msg_bytes` is strictly 7-bit ASCII (`0x41..=0x5F`).
        let original = unsafe { std::str::from_utf8_unchecked(&msg_bytes) };
        let out = redact_protected_message(&rights, original);

        if !debug_allowed || error_handling != ProtectErrorHandling::Plain {
            assert!(!rights.disclose_source());
            assert_eq!(out.as_bytes(), REDACTED_PROTECTED_DIAG.as_bytes());
            // Directly verify no 12-byte window of `out` matches the raw secret token.
            let ob = out.as_bytes();
            let mut i = 0usize;
            while i + msg_bytes.len() <= ob.len() {
                assert_ne!(&ob[i..i + msg_bytes.len()], &msg_bytes);
                i += 1;
            }
        } else {
            assert!(rights.disclose_source());
            assert_eq!(out.as_bytes(), original.as_bytes());
        }
    }

    /// Proves `xor_cbc_keystream_block` is panic-free and OOB-free for all non-empty bounded
    /// keys (1..=4 bytes), arbitrary 16-byte previous ciphertext blocks, and arbitrary block index.
    #[kani::proof]
    #[kani::unwind(20)]
    fn kani_xor_cbc_keystream_panic_free() {
        let key_buf: [u8; 4] = kani::any();
        let klen: usize = kani::any();
        kani::assume((1..=4).contains(&klen));
        let prev: [u8; 16] = kani::any();
        let blk_idx: u64 = kani::any();

        let ks1 = xor_cbc_keystream_block(&key_buf[..klen], &prev, blk_idx);
        let ks2 = xor_cbc_keystream_block(&key_buf[..klen], &prev, blk_idx);
        assert_eq!(ks1, ks2);
    }

    /// Proves `base64_decode` is panic-free and OOB-free on all arbitrary 4-byte ASCII quanta
    /// (covering all valid symbols, `=` padding combinations, whitespace, and invalid bytes).
    #[kani::proof]
    #[kani::unwind(6)]
    fn kani_base64_decode_arbitrary_ascii_panic_free() {
        let raw: [u8; 4] = kani::any();
        let ascii = [raw[0] & 0x7f, raw[1] & 0x7f, raw[2] & 0x7f, raw[3] & 0x7f];
        // SAFETY: Every byte in `ascii` is masked to 7-bit ASCII (`<= 0x7f`).
        let s = unsafe { std::str::from_utf8_unchecked(&ascii) };
        let res = base64_decode(s);
        if let Ok(decoded) = res {
            assert!(decoded.len() <= 3);
        }
    }

    /// Proves `wipe_bytes` zeroizes cleanly without panic or OOB indexing for all bounded buffers.
    #[kani::proof]
    #[kani::unwind(20)]
    fn kani_wipe_bytes_panic_free() {
        let raw: [u8; 16] = kani::any();
        let len: usize = kani::any();
        kani::assume(len <= raw.len());
        let mut v = raw[..len].to_vec();
        wipe_bytes(&mut v);
        assert!(v.is_empty());
    }
}
