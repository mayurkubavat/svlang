//! `svlang-lsp`: SystemVerilog/UVM language server for code browsing on the
//! native front end (`sv-syntax`) and live lint diagnostics/quick fixes
//! (`svlang-lint`) over stdio.
//!
//! # Architecture
//! - `server`: LSP stdio transport framing, document sync, request dispatch,
//!   and lock-safe background indexing.
//! - `workspace`: Multi-file symbol table, scope/inheritance resolution, and
//!   cross-file jump engines.
//! - `index`: Per-file CST symbol/reference/macro/bind/include indexer.
//! - `lint`: Asynchronous debounced `svlang-lint` runner and code-action cache.
//! - `collaterals`: Live SystemRDL 2.0, IP-XACT XML, SDC 2.1, and UPF/CPF
//!   diagnostics, outlines, hovers, and cross-domain jumps.
//! - `links`, `hierarchy`, `rtl_trace`, `project_rpc`, `semantic_tokens`:
//!   Specialized LSP feature providers.
//! - `proto`, `text`, [`json`]: Shared protocol builders, UTF-16 position/URI
//!   helpers, and unified RFC 8259 JSON support.
//!
//! Invoked via the unified CLI as:
//!
//! ```text
//! svlang lsp                 # LSP over stdio
//! svlang lsp --index DIR...  # index and print a summary (for testing)
//! ```

#![warn(missing_docs)]

pub use svlang_lint::json;

mod collaterals;
mod hierarchy;
mod index;
mod links;
mod lint;
mod project_rpc;
mod proto;
mod rtl_trace;
mod semantic_tokens;
mod server;
mod text;
mod workspace;

/// Runs the language server CLI (`svlang lsp [args...]`) and returns the exit code.
pub fn run(args: &[String]) -> i32 {
    if matches!(args.first().map(String::as_str), Some("--version" | "-V")) {
        println!("svlang lsp {}", env!("CARGO_PKG_VERSION"));
        return 0;
    }
    if matches!(args.first().map(String::as_str), Some("--help" | "-h")) {
        println!(
            "svlang lsp: SystemVerilog/UVM language server over stdio\n\n\
             usage:\n  \
               svlang lsp                 serve LSP over stdin/stdout\n  \
               svlang lsp --index DIR...  index workspace directories and print a summary\n  \
               svlang lsp --version       print the version"
        );
        return 0;
    }
    if args.first().map(String::as_str) == Some("--index") {
        let roots: Vec<std::path::PathBuf> = args[1..].iter().map(std::path::PathBuf::from).collect();
        let mut ws = workspace::Workspace::default();
        let t0 = std::time::Instant::now();
        let n = ws.scan(&roots, &[]);
        let syms: usize = ws.files.iter().flatten().map(|f| f.symbols.len()).sum();
        println!("{} files, {} symbols, {} names, {} ms", n, syms, ws.globals.len(), t0.elapsed().as_millis());
        return 0;
    }
    let stdin = std::io::stdin();
    let mut input = stdin.lock();
    let mut s = server::Server::new(Box::new(std::io::stdout()));
    s.run(&mut input)
}
