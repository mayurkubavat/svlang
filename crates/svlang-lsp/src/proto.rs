//! Shared LSP protocol JSON builders (`Position`, `Range`, `Location`) and
//! source-file extension helpers used across all `svlang-lsp` handlers.

use std::path::Path;

use crate::index::FileIndex;
use crate::json::{obj, Json};
use crate::workspace::{Workspace, SV_EXTENSIONS};

/// Builds an LSP `Position` JSON object (`{"line": ..., "character": ...}`).
pub fn pos_json(line: u32, character: u32) -> Json {
    obj(vec![("line", line.into()), ("character", character.into())])
}

/// Builds an LSP `Range` JSON object from 0-based `(start_line, start_char, end_line, end_char)`.
pub fn range_json(l0: u32, c0: u32, l1: u32, c1: u32) -> Json {
    obj(vec![("start", pos_json(l0, c0)), ("end", pos_json(l1, c1))])
}

/// Builds an LSP `Range` JSON object from a `[start_line, start_char, end_line, end_char]` tuple.
pub fn range_arr_json(r: [u32; 4]) -> Json {
    range_json(r[0], r[1], r[2], r[3])
}

/// Builds an LSP `Location` JSON object (`{"uri": ..., "range": ...}`).
pub fn location_json(uri: &str, l0: u32, c0: u32, l1: u32, c1: u32) -> Json {
    obj(vec![("uri", uri.into()), ("range", range_json(l0, c0, l1, c1))])
}

/// Builds an LSP `Range` JSON object from byte offsets `a..b` in `file`.
pub fn file_range_json(file: &FileIndex, a: u32, b: u32) -> Json {
    let (l0, c0) = file.position(a);
    let (l1, c1) = file.position(b.max(a));
    range_json(l0, c0, l1, c1)
}

/// Builds an LSP `Range` JSON object from byte offsets `a..b` in workspace file `f`.
pub fn ws_range_json(ws: &Workspace, f: usize, a: u32, b: u32) -> Json {
    file_range_json(ws.file(f), a, b)
}

/// Returns `true` when `path` carries a SystemVerilog / Verilog source extension
/// (case-insensitive match against [`SV_EXTENSIONS`]).
pub fn is_sv_source_path(path: &Path) -> bool {
    path.extension()
        .and_then(|e| e.to_str())
        .is_some_and(|e| SV_EXTENSIONS.iter().any(|ext| e.eq_ignore_ascii_case(ext)))
}
