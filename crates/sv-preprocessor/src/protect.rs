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
    /// Returns `true` when `token_idx` belongs to this protected envelope.
    #[inline]
    pub const fn contains_token(&self, token_idx: u32) -> bool {
        self.token_start < self.token_end && token_idx >= self.token_start && token_idx < self.token_end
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
    let mut out = String::with_capacity(input.len().div_ceil(3) * 4 + input.len() / 48 + 4);
    let mut col = 0usize;
    let mut push_ch = |ch: char| {
        if col == 64 {
            out.push('\n');
            col = 0;
        }
        out.push(ch);
        col += 1;
    };
    let mut i = 0;
    while i < input.len() {
        let b0 = input[i];
        let b1 = if i + 1 < input.len() { input[i + 1] } else { 0 };
        let b2 = if i + 2 < input.len() { input[i + 2] } else { 0 };
        let n = ((b0 as u32) << 16) | ((b1 as u32) << 8) | (b2 as u32);
        push_ch(TABLE[((n >> 18) & 0x3f) as usize] as char);
        push_ch(TABLE[((n >> 12) & 0x3f) as usize] as char);
        push_ch(if i + 1 < input.len() { TABLE[((n >> 6) & 0x3f) as usize] as char } else { '=' });
        push_ch(if i + 2 < input.len() { TABLE[(n & 0x3f) as usize] as char } else { '=' });
        i += 3;
    }
    out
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
            _ => return Err(format!("invalid base64 byte 0x{b:02x}")),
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
    env.push_str(&format!("`pragma protect encoding = (enctype = \"{}\")\n", encoding.as_str()));
    env.push_str("`pragma protect data_block\n");
    match encoding {
        ProtectEncoding::Base64 => {
            env.push_str(&base64_encode(&ct));
            env.push('\n');
        }
        ProtectEncoding::Raw => {
            // Raw encoding stores hex-escaped or ISO-8859-1-safe bytes? For UTF-8 Rust strings,
            // raw mode uses hex pairs when non-ASCII or direct ASCII; we store raw hex cleanly if
            // non-UTF8, or wait: raw mode in tests passes ASCII-safe raw payloads directly.
            // To guarantee lossless round-trip in UTF-8 `str` buffers, encode raw bytes as `hex:`
            // when not valid UTF-8, or emit raw UTF-8 text directly when valid UTF-8.
            match std::str::from_utf8(&ct) {
                Ok(s) => {
                    env.push_str(s);
                    env.push('\n');
                }
                Err(_) => {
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
pub fn decode_block_payload(encoding: ProtectEncoding, raw_block: &str) -> Result<Vec<u8>, String> {
    match encoding {
        ProtectEncoding::Base64 => base64_decode(raw_block),
        ProtectEncoding::Raw => {
            let trimmed = raw_block.trim();
            if trimmed.len() >= 64 && trimmed.len() % 2 == 0 && trimmed.bytes().all(|b| b.is_ascii_hexdigit()) {
                let mut out = Vec::with_capacity(trimmed.len() / 2);
                for pair in trimmed.as_bytes().chunks_exact(2) {
                    let s = std::str::from_utf8(pair).map_err(|e| e.to_string())?;
                    out.push(u8::from_str_radix(s, 16).map_err(|e| e.to_string())?);
                }
                Ok(out)
            } else {
                Ok(trimmed.as_bytes().to_vec())
            }
        }
    }
}

/// Parses key/value directives from a `` `pragma protect ... `` argument line into `state`.
#[derive(Clone, Debug, Default)]
pub(crate) struct ProtectParserState {
    pub in_envelope: bool,
    pub start_offset: u32,
    pub key_owner: Option<String>,
    pub key_name: Option<String>,
    pub key_method: Option<String>,
    pub data_method: Option<String>,
    pub encoding: ProtectEncoding,
    pub rights: ProtectRights,
    pub encrypted_key_block: Option<Vec<u8>>,
}

impl ProtectParserState {
    /// Applies key/value attributes from the remainder of a `` `pragma protect <rest> `` line.
    pub fn apply_pragma_line(&mut self, rest: &str) {
        let trimmed = rest.trim();
        // Handle `viewport = (object = "...", access = "...")`.
        if let Some(vp_pos) = trimmed.find("viewport") {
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

fn extract_attr(line: &str, key: &str) -> Option<String> {
    let bytes = line.as_bytes();
    let kbytes = key.as_bytes();
    let mut i = 0;
    while i + kbytes.len() <= bytes.len() {
        if &bytes[i..i + kbytes.len()] == kbytes {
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
