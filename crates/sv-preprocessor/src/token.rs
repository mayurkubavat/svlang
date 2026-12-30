//! Internal preprocessor token representation, expansion frames, and lexer bridge.

use std::collections::VecDeque;
use std::sync::Arc;

use sv_lexer::{Kind, LexOptions};

use crate::Origin;

/// Leading horizontal whitespace for an internal preprocessor token.
///
/// Kept allocation-free for the common cases (empty, single ASCII space, or a
/// contiguous slice of a source file in `Preprocessor::sources`) so normal
/// tokens outside macro stringification never allocate an `Arc<str>`.
#[derive(Clone, Debug)]
pub(crate) enum TokenWs {
    Empty,
    Space,
    SourceSlice { file: u32, start: u32, end: u32 },
    Owned(Arc<str>),
}

impl TokenWs {
    #[inline]
    pub(crate) fn as_str<'a>(&'a self, sources: &'a [Arc<str>]) -> &'a str {
        match self {
            TokenWs::Empty => "",
            TokenWs::Space => " ",
            TokenWs::SourceSlice { file, start, end } => {
                sources.get(*file as usize).and_then(|s| s.get(*start as usize..*end as usize)).unwrap_or("")
            }
            TokenWs::Owned(s) => s,
        }
    }

    #[inline]
    pub(crate) fn is_empty(&self) -> bool {
        matches!(self, TokenWs::Empty)
    }
}

/// A token inside the preprocessor: no trivia, but whether trivia came
/// before it (stringification keeps single spaces) and whether a line break
/// did (directives end at the end of their line).
#[derive(Clone, Debug)]
pub(crate) struct T {
    pub(crate) kind: Kind,
    pub(crate) text: Arc<str>,
    pub(crate) space_before: bool,
    /// The whitespace (not comments or line breaks) before the token, as
    /// written; stringification keeps it.
    pub(crate) ws: TokenWs,
    /// How much of `ws` came before a line continuation. Slang turns a
    /// continuation into trivia for the next token produced, so inside a
    /// define this part follows `" into the stringified text.
    pub(crate) lc_len: u32,
    pub(crate) newline_before: bool,
    pub(crate) origin: Origin,
    pub(crate) from_macro: bool,
    /// Where the text was written (a define body or a macro argument);
    /// None for text a macro made (pasting, stringifying, the command line).
    pub(crate) written: Option<Origin>,
    /// See `PpToken::from_arg`.
    pub(crate) from_arg: bool,
    /// Index into `Output::protected_regions` when this token originated from a decrypted IEEE 1735 envelope.
    pub(crate) protected_region: Option<u32>,
}

#[derive(Clone, Debug)]
pub(crate) struct Macro {
    /// None: an object-like macro; Some: the formal arguments and their defaults.
    pub(crate) params: Option<Vec<(String, Option<Vec<T>>)>>,
    pub(crate) body: Vec<T>,
}

pub(crate) struct Frame {
    pub(crate) toks: VecDeque<T>,
    /// The macro this frame expands, to stop recursion; None for a file.
    pub(crate) macro_name: Option<Arc<str>>,
    /// The file this frame reads, for `include lookup and `__FILE__.
    pub(crate) file: Option<u32>,
    /// Active `` `line `` directive override in this file frame:
    /// `(physical_line_of_directive, logical_filename, next_logical_line)`.
    pub(crate) line_override: Option<(usize, Arc<str>, usize)>,
    /// Protected region index of this frame (captured from the first token on entry).
    pub(crate) protected_region: Option<u32>,
}

impl Frame {
    pub(crate) fn new(toks: Vec<T>, macro_name: Option<Arc<str>>, file: Option<u32>) -> Self {
        let protected_region = toks.first().and_then(|t| t.protected_region);
        Self { toks: VecDeque::from(toks), macro_name, file, line_override: None, protected_region }
    }
}

#[derive(Clone, Copy)]
pub(crate) struct Cond {
    /// Some branch of this `ifdef chain has been taken.
    pub(crate) taken: bool,
}

/// Compact 1-byte tracker for the immediately preceding emitted token when it
/// affects design-element nesting (`extern module`, `virtual interface`,
/// `type interface`, `interface class`, `typedef interface class`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(u8)]
pub(crate) enum PrevKeyword {
    /// Any token other than the keywords below.
    #[default]
    None,
    /// `extern`, `virtual`, or `type` — prevents the immediately following
    /// `module`/`macromodule`/`program`/`package`/`interface` from opening a body.
    DesignElementModifier,
    /// `interface` that just incremented `design_element_depth` — if the very next
    /// keyword token is `class`, this is an `interface class` declaration rather
    /// than a design-element `interface` body, so the depth increment is undone.
    OpenedInterface,
}

pub(crate) fn empty() -> Arc<str> {
    thread_local!(static EMPTY: Arc<str> = Arc::from(""));
    EMPTY.with(|e| e.clone())
}

fn lex_to_t_with_offset(
    src: &str,
    base_offset: u32,
    file: u32,
    from_macro: bool,
    origin_override: Option<Origin>,
    lex_opts: LexOptions,
) -> Vec<T> {
    let raw_toks = sv_lexer::lex_with_options(src, lex_opts);
    let mut out = Vec::with_capacity(raw_toks.len() / 2);
    let (mut space, mut newline) = (false, true);
    let mut continuation = false;
    let mut ws_single: Option<(u32, u32)> = None;
    let mut ws_buf = String::new();
    let mut ws_len = 0usize;
    let mut lc_len = 0usize;
    let source_backed = !from_macro && origin_override.is_none();
    for tok in raw_toks {
        match tok.kind {
            Kind::Whitespace => {
                let text = tok.text(src);
                // Leading UTF-8 BOM is transparent trivia; don't inject it into
                // token whitespace or mark token 0 as preceded by a space.
                if base_offset == 0 && tok.start == 0 && text == "\u{FEFF}" {
                    continue;
                }
                if ws_len == 0 {
                    ws_single = Some((tok.start, tok.start + tok.len));
                } else {
                    if let Some((s, e)) = ws_single.take() {
                        ws_buf.push_str(&src[s as usize..e as usize]);
                    }
                    ws_buf.push_str(text);
                }
                ws_len += text.len();
                space = true;
            }
            Kind::BlockComment => space = true,
            // `// note \` inside a `define still continues the macro.
            Kind::LineComment => {
                continuation = tok.text(src).ends_with('\\');
                space = true;
            }
            Kind::LineContinuation => {
                lc_len = ws_len;
                continuation = true;
                space = true;
            }
            Kind::Newline => {
                // A backslash-newline continues the line (a `define body).
                if !continuation {
                    newline = true;
                }
                continuation = false;
                space = true;
            }
            _ => {
                continuation = false;
                let ws = if ws_len == 0 {
                    TokenWs::Empty
                } else if let Some((s, e)) = ws_single.take() {
                    let slice = &src[s as usize..e as usize];
                    if slice == " " {
                        TokenWs::Space
                    } else if source_backed {
                        TokenWs::SourceSlice {
                            file,
                            start: s.saturating_add(base_offset),
                            end: e.saturating_add(base_offset),
                        }
                    } else {
                        TokenWs::Owned(Arc::from(slice))
                    }
                } else {
                    let res = if ws_buf == " " { TokenWs::Space } else { TokenWs::Owned(Arc::from(ws_buf.as_str())) };
                    ws_buf.clear();
                    res
                };
                ws_len = 0;
                let off = tok.start.saturating_add(base_offset);
                out.push(T {
                    kind: tok.kind,
                    text: Arc::from(tok.text(src)),
                    space_before: space,
                    lc_len: std::mem::take(&mut lc_len) as u32,
                    ws,
                    newline_before: newline,
                    origin: origin_override.unwrap_or(Origin { file, offset: off }),
                    from_macro,
                    written: (!from_macro).then_some(Origin { file, offset: off }),
                    from_arg: false,
                    protected_region: None,
                });
                space = false;
                newline = false;
            }
        }
    }
    out
}

pub(crate) fn lex_to_t(
    src: &str,
    file: u32,
    from_macro: bool,
    origin_override: Option<Origin>,
    lex_opts: LexOptions,
) -> Vec<T> {
    lex_to_t_with_offset(src, 0, file, from_macro, origin_override, lex_opts)
}

pub(crate) fn lex_to_t_from_offset(
    src: &str,
    base_offset: u32,
    file: u32,
    from_macro: bool,
    origin_override: Option<Origin>,
    lex_opts: LexOptions,
) -> Vec<T> {
    let tail = src.get(base_offset as usize..).unwrap_or("");
    lex_to_t_with_offset(tail, base_offset, file, from_macro, origin_override, lex_opts)
}
