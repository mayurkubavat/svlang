//! LSP JSON-RPC stdio message framing (`Content-Length`) and outbound writer
//! helpers.
//!
//! Header matching is ASCII case-insensitive per RFC 7230 / LSP specification,
//! and incoming payload sizes are capped at [`MAX_MESSAGE_BYTES`] (64 MiB) to
//! prevent OOM aborts on malformed headers.

use std::io::BufRead;

use crate::json::{obj, Json};

use super::Server;

/// Maximum accepted LSP message payload size (64 MiB).
pub const MAX_MESSAGE_BYTES: usize = 64 * 1024 * 1024;

/// Reads one `Content-Length` framed JSON-RPC message; returns `None` at EOF,
/// on I/O error, or when `Content-Length` exceeds [`MAX_MESSAGE_BYTES`].
pub fn read_message(r: &mut impl BufRead) -> Option<String> {
    let mut len: Option<usize> = None;
    loop {
        let mut line = String::new();
        if r.read_line(&mut line).ok()? == 0 {
            return None;
        }
        let line = line.trim_end();
        if line.is_empty() {
            if len.is_some() {
                break;
            }
            continue;
        }
        if let Some((name, val)) = line.split_once(':') {
            if name.trim().eq_ignore_ascii_case("content-length") {
                len = val.trim().parse().ok();
            }
        }
    }
    let n = len?;
    if n > MAX_MESSAGE_BYTES {
        return None;
    }
    let mut buf = vec![0u8; n];
    r.read_exact(&mut buf).ok()?;
    Some(String::from_utf8_lossy(&buf).into_owned())
}

impl Server {
    pub(super) fn send(&mut self, msg: Json) {
        crate::lint::send(&self.out, &msg);
    }

    pub(super) fn reply(&mut self, id: &Json, result: Json) {
        self.send(obj(vec![("jsonrpc", "2.0".into()), ("id", id.clone()), ("result", result)]));
    }

    pub(super) fn notify(&mut self, method: &str, params: Json) {
        self.send(obj(vec![("jsonrpc", "2.0".into()), ("method", method.into()), ("params", params)]));
    }

    pub(super) fn log(&mut self, msg: &str) {
        self.notify("window/logMessage", obj(vec![("type", 4u32.into()), ("message", msg.into())]));
    }
}
