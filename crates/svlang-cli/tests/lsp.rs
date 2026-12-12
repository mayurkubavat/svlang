//! Drives `svlang lsp` over stdio on a small UVM workspace.

use std::io::{BufRead, BufReader, Read, Write};
use std::path::{Path, PathBuf};
use std::process::{Child, ChildStdin, ChildStdout, Command, Stdio};

const PKG: &str = r#"package my_pkg;
  import uvm_pkg::*;
  // A bus transaction.
  class my_item extends uvm_sequence_item;
    rand bit [7:0] addr; // target address
    function void show(); endfunction
    extern task send(int n);
  endclass
  task my_item::send(int n); endtask
  class my_drv extends uvm_driver #(my_item);
    my_item item;
    task run_phase(uvm_phase phase);
      my_item local_it;
      item.show();
      local_it.addr = 1;
      this.item.send(2);
      `my_macro(x)
      item.
    endtask
  endclass
endpackage
"#;

const BASE: &str = r#"package uvm_pkg;
class uvm_object;
  // The instance name.
  function string get_name(); endfunction
endclass
class uvm_sequence_item extends uvm_object;
endclass
class uvm_driver #(type REQ = int) extends uvm_object;
  REQ req;
endclass
endpackage
"#;

struct Client {
    child: Child,
    stdin: ChildStdin,
    stdout: BufReader<ChildStdout>,
    next: u32,
}

impl Client {
    fn start(root: &Path) -> Client {
        Self::start_with_opts(root, "{}")
    }

    fn start_with_opts(root: &Path, init_opts: &str) -> Client {
        let mut child = Command::new(env!("CARGO_BIN_EXE_svlang"))
            .arg("lsp")
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::null())
            .spawn()
            .unwrap();
        let stdin = child.stdin.take().unwrap();
        let stdout = BufReader::new(child.stdout.take().unwrap());
        let mut c = Client { child, stdin, stdout, next: 1 };
        let root_uri = format!("file://{}", root.display());
        c.request(
            "initialize",
            &format!(r#"{{"rootUri":"{}","initializationOptions":{},"capabilities":{{}}}}"#, root_uri, init_opts),
        );
        c.notify("initialized", "{}");
        c
    }

    fn send(&mut self, body: &str) {
        write!(self.stdin, "Content-Length: {}\r\n\r\n{}", body.len(), body).unwrap();
        self.stdin.flush().unwrap();
    }

    fn notify(&mut self, method: &str, params: &str) {
        self.send(&format!(r#"{{"jsonrpc":"2.0","method":"{}","params":{}}}"#, method, params));
    }

    fn read(&mut self) -> String {
        let mut len = 0;
        loop {
            let mut line = String::new();
            self.stdout.read_line(&mut line).unwrap();
            let l = line.trim();
            if l.is_empty() {
                break;
            }
            if let Some(v) = l.strip_prefix("Content-Length:") {
                len = v.trim().parse().unwrap();
            }
        }
        let mut buf = vec![0; len];
        self.stdout.read_exact(&mut buf).unwrap();
        String::from_utf8(buf).unwrap()
    }

    /// Sends a request and returns its response, skipping notifications.
    fn request(&mut self, method: &str, params: &str) -> String {
        let id = self.next;
        self.next += 1;
        self.send(&format!(r#"{{"jsonrpc":"2.0","id":{},"method":"{}","params":{}}}"#, id, method, params));
        loop {
            let m = self.read();
            if m.contains(&format!(r#""id":{}"#, id)) {
                return m;
            }
        }
    }

    /// The next `publishDiagnostics` for `file`.
    fn diagnostics(&mut self, file: &Path) -> String {
        loop {
            let m = self.read();
            if m.contains("textDocument/publishDiagnostics") && m.contains(&format!("file://{}", file.display())) {
                return m;
            }
        }
    }

    fn at(&mut self, method: &str, file: &Path, line: u32, col: u32) -> String {
        self.request(
            method,
            &format!(
                r#"{{"textDocument":{{"uri":"file://{}"}},"position":{{"line":{},"character":{}}}}}"#,
                file.display(),
                line,
                col
            ),
        )
    }
}

impl Drop for Client {
    fn drop(&mut self) {
        let _ = self.child.kill();
    }
}

fn workspace() -> PathBuf {
    let dir = std::env::temp_dir().join(format!("svlang-lsp-test-{}", std::process::id()));
    std::fs::create_dir_all(dir.join("lib")).unwrap();
    std::fs::write(dir.join("pkg.sv"), PKG).unwrap();
    std::fs::write(dir.join("lib/uvm_base.sv"), BASE).unwrap();
    std::fs::write(dir.join("macros.svh"), "// Prints its argument.\n`define my_macro(a) $display(a)\n").unwrap();
    dir
}

/// Line and column of the `nth` occurrence of `needle` (plus `delta` columns).
fn pos(text: &str, needle: &str, nth: usize, delta: u32) -> (u32, u32) {
    let off = text.match_indices(needle).nth(nth).unwrap_or_else(|| panic!("{needle}")).0;
    let line = text[..off].matches('\n').count() as u32;
    let col = (off - text[..off].rfind('\n').map(|i| i + 1).unwrap_or(0)) as u32;
    (line, col + delta)
}

fn line_of(resp: &str) -> Vec<u32> {
    // "range":{"start":{"line":N
    resp.match_indices(r#""range":{"start":{"line":"#)
        .map(|(i, m)| resp[i + m.len()..].split(|c: char| !c.is_ascii_digit()).next().unwrap().parse().unwrap())
        .collect()
}

#[test]
fn navigation_and_completion() {
    let dir = workspace();
    let pkg = dir.join("pkg.sv");
    // The stub UVM library under lib/ is the one under test: a real UVM found in
    // $UVM_HOME or ~/.cache/svlang (the pre-push gate fetches one there) would answer first.
    let mut c = Client::start_with_opts(&dir, r#"{"useUvmHome":false}"#);

    // item.show() -> show's declaration
    let (l, k) = pos(PKG, "item.show", 0, 6);
    let r = c.at("textDocument/definition", &pkg, l, k);
    assert_eq!(line_of(&r), vec![pos(PKG, "void show", 0, 0).0], "{r}");

    // local_it.addr -> addr in my_item
    let (l, k) = pos(PKG, "local_it.addr", 0, 10);
    let r = c.at("textDocument/definition", &pkg, l, k);
    assert_eq!(line_of(&r), vec![4], "{r}");

    // this.item.send -> prototype and out-of-block body
    let (l, k) = pos(PKG, "item.send", 0, 6);
    let r = c.at("textDocument/definition", &pkg, l, k);
    assert_eq!(line_of(&r), vec![6, 8], "{r}");

    // A macro in another file
    let (l, k) = pos(PKG, "`my_macro", 0, 2);
    let r = c.at("textDocument/definition", &pkg, l, k);
    assert!(r.contains("macros.svh"), "{r}");

    // A base class in a library file
    let (l, k) = pos(PKG, "uvm_sequence_item", 0, 3);
    let r = c.at("textDocument/definition", &pkg, l, k);
    assert!(r.contains("uvm_base.sv"), "{r}");

    // Hover shows the declaration and its trailing comment
    let (l, k) = pos(PKG, "local_it.addr", 0, 10);
    let r = c.at("textDocument/hover", &pkg, l, k);
    assert!(r.contains("target address") && r.contains("rand bit [7:0] addr;"), "{r}");

    // Completion after `item.`: own and inherited members
    let (l, k) = pos(PKG, "item.\n", 0, 5);
    let r = c.at("textDocument/completion", &pkg, l, k);
    for m in ["\"show\"", "\"addr\"", "\"send\"", "\"get_name\""] {
        assert!(r.contains(m), "{m} missing: {r}");
    }
    assert!(!r.contains("\"run_phase\""), "{r}");

    // Completion of plain names sees locals and members
    let (l, k) = pos(PKG, "local_it.addr", 0, 0);
    let r = c.at("textDocument/completion", &pkg, l, k);
    assert!(r.contains("\"local_it\"") && r.contains("\"item\"") && r.contains("\"get_name\""), "{r}");
    let (l, k) = pos(PKG, "local_it.addr", 0, 3);
    let r = c.at("textDocument/completion", &pkg, l, k);
    assert!(r.contains("\"local_it\"") && !r.contains("\"item\""), "{r}");

    // Backtick completion lists workspace macros
    let (l, k) = pos(PKG, "`my_macro", 0, 1);
    let r = c.at("textDocument/completion", &pkg, l, k);
    assert!(r.contains("\"my_macro\"") && r.contains("\"uvm_info\""), "{r}");

    // References to my_item: class, uses, scope prefix
    let (l, k) = pos(PKG, "class my_item", 0, 7);
    let r = c.at("textDocument/references", &pkg, l, k);
    assert_eq!(line_of(&r).len(), 5, "{r}");

    // Outline: package > classes > members
    let r = c
        .request("textDocument/documentSymbol", &format!(r#"{{"textDocument":{{"uri":"file://{}"}}}}"#, pkg.display()));
    assert!(
        r.starts_with(r#"{"jsonrpc":"2.0","id""#)
            && r.contains(r#""name":"my_pkg""#)
            && r.contains(r#""name":"my_item::send""#),
        "{r}"
    );
    assert!(!r.contains("local_it"), "{r}");

    // Workspace symbols
    let r = c.request("workspace/symbol", r#"{"query":"drv"}"#);
    assert!(r.contains(r#""name":"my_drv""#), "{r}");

    // Edits are seen without saving
    let edited = PKG.replace("function void show();", "function void show2();");
    let body = format!(
        r#"{{"textDocument":{{"uri":"file://{}","version":2}},"contentChanges":[{{"text":{}}}]}}"#,
        pkg.display(),
        json_str(&edited)
    );
    c.notify("textDocument/didChange", &body);
    let r = c.request("workspace/symbol", r#"{"query":"show2"}"#);
    assert!(r.contains(r#""name":"show2""#), "{r}");

    let r = c.request("shutdown", "null");
    assert!(r.contains(r#""result":null"#));
    c.notify("exit", "null");
    let status = c.child.wait().unwrap();
    assert!(status.success());
    let _ = std::fs::remove_dir_all(&dir);
}

const DRIVE: &str = "interface bus_if;
  logic clk;
  logic [7:0] data;
  clocking cb @(posedge clk);
    output data;
  endclocking
endinterface
class drv;
  virtual bus_if vif;
  task drive();
    vif.cb.data = 8'hFF;
  endtask
endclass
";

#[test]
fn diagnostics_and_quick_fixes() {
    let dir = std::env::temp_dir().join(format!("svlang-lsp-lint-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let dir = dir.canonicalize().unwrap();
    let file = dir.join("drv.sv");
    // The file on disk is clean: what is reported is the editor's text.
    std::fs::write(&file, DRIVE.replace("data = 8", "data <= 8")).unwrap();
    let mut c = Client::start(&dir);
    let open = |text: &str| {
        format!(
            r#"{{"textDocument":{{"uri":"file://{}","languageId":"systemverilog","version":1,"text":{}}}}}"#,
            file.display(),
            json_str(text)
        )
    };
    c.notify("textDocument/didOpen", &open(DRIVE));
    let d = c.diagnostics(&file);
    // The blocking drive of a clocking block signal, on the `=` of line 11.
    assert!(d.contains(r#""code":"SVL-CON-024""#), "{d}");
    assert!(d.contains(r#""source":"svlang-lint""#) && d.contains(r#""severity":1"#), "{d}");
    let (line, col) = pos(DRIVE, "= 8'hFF", 0, 0);
    assert!(d.contains(&format!(r#""start":{{"line":{line},"character":{col}}}"#)), "{d}");

    // Its quick fix rewrites the operator.
    let r = c.request(
        "textDocument/codeAction",
        &format!(
            r#"{{"textDocument":{{"uri":"file://{}"}},"range":{{"start":{{"line":{line},"character":0}},"end":{{"line":{line},"character":40}}}},"context":{{"diagnostics":[]}}}}"#,
            file.display()
        ),
    );
    assert!(r.contains(r#""kind":"quickfix""#) && r.contains(r#""newText":"<=""#), "{r}");
    assert!(r.contains(&format!(r#""end":{{"line":{line},"character":{}}}"#, col + 1)), "{r}");
    // And the finding can be waived with a comment on the line above.
    assert!(r.contains(r#""title":"Waive SVL-CON-024 on this line""#), "{r}");
    assert!(r.contains(r#""newText":"    // svlang-lint-disable-next-line SVL-CON-024\n""#), "{r}");

    // Typing the fix clears it, without a save.
    let change = format!(
        r#"{{"textDocument":{{"uri":"file://{}","version":2}},"contentChanges":[{{"text":{}}}]}}"#,
        file.display(),
        json_str(&DRIVE.replace("data = 8", "data <= 8"))
    );
    c.notify("textDocument/didChange", &change);
    let d = c.diagnostics(&file);
    assert!(!d.contains(r#""code":"SVL-CON-024""#), "{d}");

    // So does the waiver comment.
    let waived = DRIVE.replace("    vif.cb", "    // svlang-lint-disable-next-line SVL-CON-024\n    vif.cb");
    let change = format!(
        r#"{{"textDocument":{{"uri":"file://{}","version":3}},"contentChanges":[{{"text":{}}}]}}"#,
        file.display(),
        json_str(&waived)
    );
    c.notify("textDocument/didChange", &change);
    let d = c.diagnostics(&file);
    assert!(!d.contains(r#""code":"SVL-CON-024""#), "{d}");

    // Closing the file takes its diagnostics away.
    c.notify("textDocument/didClose", &format!(r#"{{"textDocument":{{"uri":"file://{}"}}}}"#, file.display()));
    let d = c.diagnostics(&file);
    assert!(d.contains(r#""diagnostics":[]"#), "{d}");
    let r = c.request("shutdown", "null");
    assert!(r.contains(r#""result":null"#));
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn formal_ready_diagnostics_and_quick_fixes() {
    let dir = std::env::temp_dir().join(format!("svlang-lsp-fpv-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let dir = dir.canonicalize().unwrap();
    let file = dir.join("fifo_fpv.sv");
    let src = "module fifo_fpv (\n\
  input  logic clk,\n\
  input  logic rst_ni,\n\
  input  logic req,\n\
  output logic gnt\n\
);\n\
  always_ff @(posedge clk or negedge rst_ni) begin\n\
    if (!rst_ni) gnt <= 1'b0;\n\
    else         gnt <= req;\n\
  end\n\
  m_bad_out: assume property (@(posedge clk) disable iff (!rst_ni) !gnt);\n\
  a_no_rst:  assert property (@(posedge clk) req |=> gnt);\n\
endmodule\n";
    std::fs::write(&file, src).unwrap();

    let mut c = Client::start_with_opts(&dir, r#"{"preset":"formal-ready"}"#);
    let open = format!(
        r#"{{"textDocument":{{"uri":"file://{}","languageId":"systemverilog","version":1,"text":{}}}}}"#,
        file.display(),
        json_str(src)
    );
    c.notify("textDocument/didOpen", &open);
    let d = c.diagnostics(&file);
    assert!(d.contains(r#""code":"SVA-FPV-001""#), "{d}");
    assert!(d.contains(r#""code":"SVA-FPV-003""#), "{d}");

    let actions = c.request(
        "textDocument/codeAction",
        &format!(
            r#"{{"textDocument":{{"uri":"file://{}"}},"range":{{"start":{{"line":10,"character":0}},"end":{{"line":11,"character":60}}}},"context":{{"diagnostics":[]}}}}"#,
            file.display()
        ),
    );
    assert!(actions.contains("Replace 'assume' on DUT output/state with 'assert'"), "{actions}");
    assert!(actions.contains(r#""newText":"assert""#), "{actions}");
    assert!(actions.contains("Insert 'disable iff (!rst_ni)'"), "{actions}");
    assert!(actions.contains(r#""newText":") disable iff (!rst_ni)""#), "{actions}");

    // Applying both quick fixes clears SVA-FPV-001 and SVA-FPV-003.
    let fixed = src.replace("m_bad_out: assume property", "m_bad_out: assert property").replace(
        "a_no_rst:  assert property (@(posedge clk) req",
        "a_no_rst:  assert property (@(posedge clk) disable iff (!rst_ni) req",
    );
    let change = format!(
        r#"{{"textDocument":{{"uri":"file://{}","version":2}},"contentChanges":[{{"text":{}}}]}}"#,
        file.display(),
        json_str(&fixed)
    );
    c.notify("textDocument/didChange", &change);
    let d2 = c.diagnostics(&file);
    assert!(!d2.contains(r#""code":"SVA-FPV-001""#), "{d2}");
    assert!(!d2.contains(r#""code":"SVA-FPV-003""#), "{d2}");

    let _ = c.request("shutdown", "null");
    let _ = std::fs::remove_dir_all(&dir);
}

fn json_str(s: &str) -> String {
    let mut o = String::from("\"");
    for ch in s.chars() {
        match ch {
            '"' => o.push_str("\\\""),
            '\\' => o.push_str("\\\\"),
            '\n' => o.push_str("\\n"),
            c => o.push(c),
        }
    }
    o.push('"');
    o
}

#[test]
fn semantic_tokens_inactive_ifdef_hierarchies_and_rtl_signal_trace() {
    let dir = std::env::temp_dir().join(format!("svlang-lsp-wave2-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();

    let rtl = r#"module child_alu (
  input  logic [7:0] a_i,
  output logic [7:0] y_o
);
  assign y_o = a_i + 8'd1;
endmodule

module top_soc (
  input  logic       clk,
  input  logic [7:0] req_data,
  output logic [7:0] out_data
);
  logic [7:0] pipe_sig;
`ifdef USE_BYPASS
  assign pipe_sig = req_data;
`else
  child_alu u_alu (
    .a_i (req_data),
    .y_o (pipe_sig)
  );
`endif
  always_ff @(posedge clk) begin
    out_data <= pipe_sig;
  end
endmodule
"#;
    let rtl_file = dir.join("soc.sv");
    std::fs::write(&rtl_file, rtl).unwrap();

    let tb = r#"package tb_pkg;
  class base_txn;
    function void helper(); endfunction
  endclass
  class axi_txn extends base_txn;
    function void run_txn();
      helper();
    endfunction
  endclass
endpackage
"#;
    let tb_file = dir.join("tb_pkg.sv");
    std::fs::write(&tb_file, tb).unwrap();

    let mut c = Client::start_with_opts(&dir, r#"{"lintTrigger":"off"}"#);

    // 1. Semantic tokens
    let sem = c.request(
        "textDocument/semanticTokens/full",
        &format!(r#"{{"textDocument":{{"uri":"file://{}"}}}}"#, rtl_file.display()),
    );
    assert!(sem.contains(r#""data":["#) && !sem.contains(r#""data":[]"#), "{sem}");

    // 2. Inactive `ifdef ranges: without USE_BYPASS, the `ifdef branch (line 14) is inactive;
    // once USE_BYPASS is defined via svlang/setLintOptions, the `else branch becomes inactive!
    let inact1 =
        c.request("svlang/inactiveRanges", &format!(r#"{{"textDocument":{{"uri":"file://{}"}}}}"#, rtl_file.display()));
    assert!(inact1.contains(r#""line":14"#), "{inact1}");

    let _ = c.request("svlang/setLintOptions", r#"{"defines":["USE_BYPASS"]}"#);
    let inact2 =
        c.request("svlang/inactiveRanges", &format!(r#"{{"textDocument":{{"uri":"file://{}"}}}}"#, rtl_file.display()));
    assert!(inact2.contains(r#""line":16"#), "{inact2}");

    // 3. Lazy RTL module hierarchy: root query returns `top_soc` with `hasChildren: true`
    //    (without eagerly expanding children), and `moduleName` fetches 1-level children.
    let hier = c.request("svlang/rtlHierarchy", "{}");
    assert!(hier.contains(r#""moduleName":"top_soc""#), "{hier}");
    assert!(hier.contains(r#""hasChildren":true"#), "{hier}");
    assert!(!hier.contains(r#""instanceName":"u_alu""#), "root query must be lazy: {hier}");
    let hier_kids = c.request("svlang/rtlHierarchy", r#"{"moduleName":"top_soc"}"#);
    assert!(hier_kids.contains(r#""instanceName":"u_alu""#), "{hier_kids}");
    assert!(hier_kids.contains(r#""moduleName":"child_alu""#), "{hier_kids}");
    assert!(hier_kids.contains(r#""hasChildren":false"#), "{hier_kids}");

    // 4. Signal driver/load trace on `pipe_sig`:
    //    - `.y_o(pipe_sig)` is a DRIVER (output port of `child_alu`) and `assign pipe_sig = ...` is a DRIVER
    //    - `out_data <= pipe_sig;` is a LOAD!
    let (pl, pc) = pos(rtl, "pipe_sig", 0, 2);
    let trace = c.at("svlang/traceSignal", &rtl_file, pl, pc);
    assert!(trace.contains(r#""name":"pipe_sig""#), "{trace}");
    assert!(trace.contains(r#""drivers":[{"#), "{trace}");
    assert!(trace.contains(r#".y_o (pipe_sig)"#), "{trace}");
    assert!(trace.contains(r#"out_data <= pipe_sig;"#), "{trace}");

    // 5. Type hierarchy on `base_txn` -> subtype `axi_txn`, and `axi_txn` -> supertype `base_txn`
    let (bl, bc) = pos(tb, "base_txn", 0, 2);
    let prep_ty = c.at("textDocument/prepareTypeHierarchy", &tb_file, bl, bc);
    assert!(prep_ty.contains(r#""name":"base_txn""#), "{prep_ty}");
    let item_start = prep_ty.find(r#""result":["#).unwrap() + 10;
    let item_end = prep_ty.rfind(']').unwrap();
    let base_item = &prep_ty[item_start..item_end];
    let subs = c.request("typeHierarchy/subtypes", &format!(r#"{{"item":{base_item}}}"#));
    assert!(subs.contains(r#""name":"axi_txn""#), "{subs}");

    // 6. Call hierarchy on `helper` -> incoming call from `run_txn`
    let (hl, hc) = pos(tb, "helper", 0, 2);
    let prep_call = c.at("textDocument/prepareCallHierarchy", &tb_file, hl, hc);
    assert!(prep_call.contains(r#""name":"helper""#), "{prep_call}");
    let c_start = prep_call.find(r#""result":["#).unwrap() + 10;
    let c_end = prep_call.rfind(']').unwrap();
    let helper_item = &prep_call[c_start..c_end];
    let incoming = c.request("callHierarchy/incomingCalls", &format!(r#"{{"item":{helper_item}}}"#));
    assert!(incoming.contains(r#""name":"run_txn""#), "{incoming}");

    let _ = c.request("shutdown", "null");
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn lint_trigger_require_config_ignore_and_fix_all() {
    let dir = std::env::temp_dir().join(format!("svlang-lsp-cfg-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();

    // Style violation with safe autofix: missing matching end label (SVL-STY-104) + trailing space (SVL-STY-102).
    let src = "module demo;\n  logic a;   \nendmodule\n";
    let file = dir.join("demo.sv");
    std::fs::write(&file, src).unwrap();

    // Start with `requireConfig: true` and `preset: "style"`: automatic open stays in `standalone` mode (0 diags),
    // then `svlang/lintNow` runs on demand and reports SVL-STY-104 & SVL-STY-102 + `source.fixAll.svlang`!
    let mut c = Client::start_with_opts(&dir, r#"{"requireConfig":true,"preset":"style"}"#);
    let open = format!(
        r#"{{"textDocument":{{"uri":"file://{}","languageId":"systemverilog","version":1,"text":{}}}}}"#,
        file.display(),
        json_str(src)
    );
    c.notify("textDocument/didOpen", &open);
    let d_initial = c.diagnostics(&file);
    assert!(d_initial.contains(r#""diagnostics":[]"#), "requireConfig should suppress auto-lint: {d_initial}");
    let st = c.request("svlang/status", "{}");
    assert!(st.contains(r#""state":"standalone""#), "{st}");

    // Manual `svlang/lintNow` runs even without a config file!
    let _ = c.request("svlang/lintNow", "{}");
    let d_manual = c.diagnostics(&file);
    assert!(d_manual.contains(r#""code":"SVL-STY-102""#), "{d_manual}");

    // `source.fixAll.svlang` returns combined safe fixes!
    let fix_all = c.request(
        "textDocument/codeAction",
        &format!(
            r#"{{"textDocument":{{"uri":"file://{}"}},"range":{{"start":{{"line":0,"character":0}},"end":{{"line":2,"character":9}}}},"context":{{"diagnostics":[],"only":["source.fixAll.svlang"]}}}}"#,
            file.display()
        ),
    );
    assert!(fix_all.contains(r#""kind":"source.fixAll.svlang""#), "{fix_all}");

    // Adding `SVL-STY-102` to `ignore` via `svlang/setLintOptions` (with `requireConfig: false`) silences `SVL-STY-102`!
    let _ = c.request("svlang/setLintOptions", r#"{"requireConfig":false,"preset":"style","ignore":["SVL-STY-102"]}"#);
    let d_ignored = c.diagnostics(&file);
    assert!(!d_ignored.contains(r#""code":"SVL-STY-102""#), "{d_ignored}");

    let _ = c.request("shutdown", "null");
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn mode1_syntax_diagnostics_keep_compiler_checks_with_lint_off() {
    let dir = std::env::temp_dir().join(format!("svlang-lsp-mode1-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();

    // Clean IEEE 1800-2023 SV file that intentionally violates static lint rules
    // (legacy `reg` SVL-DEP-007 + trailing space SVL-STY-102 + blocking in clocked always SVL-COR-001):
    // in Mode 1 (`lintTrigger: "off"`, `syntaxDiagnostics: true`), 0 diagnostics should appear!
    let clean_sv = "module mode1_demo(input logic clk, output logic q);\n  reg r;   \n  always_ff @(posedge clk) q = 1'b0;\nendmodule\n";
    let file = dir.join("mode1_demo.sv");
    std::fs::write(&file, clean_sv).unwrap();

    let mut c = Client::start_with_opts(&dir, r#"{"lintTrigger":"off","syntaxDiagnostics":true,"preset":"all"}"#);
    let open = format!(
        r#"{{"textDocument":{{"uri":"file://{}","languageId":"systemverilog","version":1,"text":{}}}}}"#,
        file.display(),
        json_str(clean_sv)
    );
    c.notify("textDocument/didOpen", &open);
    let d_clean = c.diagnostics(&file);
    assert!(d_clean.contains(r#""diagnostics":[]"#), "Mode 1 must not emit lint rules on open: {d_clean}");
    let st1 = c.request("svlang/status", "{}");
    assert!(st1.contains(r#""state":"syntax""#), "{st1}");

    // Introduce an IEEE 1800 semantic error (undeclared identifier `missing_sig` in a self-contained module):
    // Mode 1 immediately reports `CMP-ERR-001` with `source: "svlang"` while still suppressing lint rules!
    let broken_sv =
        "module mode1_demo(input logic clk, output logic q);\n  reg r;   \n  assign q = missing_sig;\nendmodule\n";
    let change = format!(
        r#"{{"textDocument":{{"uri":"file://{}","version":2}},"contentChanges":[{{"text":{}}}]}}"#,
        file.display(),
        json_str(broken_sv)
    );
    c.notify("textDocument/didChange", &change);
    let d_broken = c.diagnostics(&file);
    assert!(d_broken.contains(r#""code":"CMP-ERR-001""#), "Mode 1 must report compiler diagnostics: {d_broken}");
    assert!(d_broken.contains(r#""source":"svlang""#), "{d_broken}");
    assert!(!d_broken.contains(r#""code":"SVL-DEP-007""#), "{d_broken}");
    assert!(!d_broken.contains(r#""code":"SVL-STY-102""#), "{d_broken}");

    // Fix the compiler error -> diagnostics clear back to [] while `svlang/lintNow` still runs all lint rules on demand!
    let fix_change = format!(
        r#"{{"textDocument":{{"uri":"file://{}","version":3}},"contentChanges":[{{"text":{}}}]}}"#,
        file.display(),
        json_str(clean_sv)
    );
    c.notify("textDocument/didChange", &fix_change);
    let d_fixed = c.diagnostics(&file);
    assert!(d_fixed.contains(r#""diagnostics":[]"#), "{d_fixed}");

    let _ = c.request("svlang/lintNow", "{}");
    let d_manual = c.diagnostics(&file);
    assert!(d_manual.contains(r#""code":"SVL-DEP-007""#), "Manual Lint Now must still run lint rules: {d_manual}");
    assert!(d_manual.contains(r#""source":"svlang-lint""#), "{d_manual}");

    let _ = c.request("shutdown", "null");
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn extends_navigation_package_includes_type_params_and_proximity() {
    let dir = std::env::temp_dir().join(format!("svlang-lsp-extends-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(dir.join("references/corpus")).unwrap();
    std::fs::create_dir_all(dir.join("repo_a/.git")).unwrap();
    std::fs::create_dir_all(dir.join("repo_a/env")).unwrap();
    std::fs::create_dir_all(dir.join("repo_a/rtl")).unwrap();
    std::fs::create_dir_all(dir.join("repo_b/.git")).unwrap();
    std::fs::create_dir_all(dir.join("repo_b/env")).unwrap();
    std::fs::create_dir_all(dir.join("repo_b/testdata")).unwrap();
    std::fs::create_dir_all(dir.join("repo_b/pkg")).unwrap();
    std::fs::create_dir_all(dir.join("repo_b/agents")).unwrap();
    std::fs::create_dir_all(dir.join("repo_b/rtl")).unwrap();
    let dir = dir.canonicalize().unwrap();

    // `references/` must be skipped by workspace indexing.
    std::fs::write(dir.join("references/corpus/corpus_only.sv"), "class corpus_ghost; endclass\n").unwrap();

    // Competing definitions of `my_base_agent` across repos and testdata.
    std::fs::write(dir.join("repo_a/env/my_base_agent.sv"), "class my_base_agent;\n  int from_repo_a;\nendclass\n")
        .unwrap();
    std::fs::write(dir.join("repo_b/testdata/mock_agent.sv"), "class my_base_agent;\n  int from_testdata;\nendclass\n")
        .unwrap();
    let repo_b_base = dir.join("repo_b/env/my_base_agent.sv");
    std::fs::write(&repo_b_base, "class my_base_agent;\n  int from_repo_b;\nendclass\n").unwrap();

    // Package with `` `include "b_item.svh" `` where `b_item` is defined in the header.
    let b_item_hdr = dir.join("repo_b/pkg/b_item.svh");
    std::fs::write(&b_item_hdr, "class b_item;\n  rand bit [7:0] payload;\nendclass\n").unwrap();
    std::fs::write(dir.join("repo_b/pkg/env_pkg.sv"), "package env_pkg;\n  `include \"b_item.svh\"\nendpackage\n")
        .unwrap();

    // RTL modules in separate sub-repos to verify `activeUri` scoping.
    std::fs::write(dir.join("repo_a/rtl/top_a.sv"), "module top_a; endmodule\n").unwrap();
    let top_b_file = dir.join("repo_b/rtl/top_b.sv");
    std::fs::write(&top_b_file, "module leaf_b; endmodule\nmodule top_b;\n  leaf_b u_leaf();\nendmodule\n").unwrap();

    let agents_src = r#"class my_agent extends my_base_agent;
  int my_base_agent;
endclass

class sub_item extends env_pkg::b_item;
endclass

class b_item extends env_pkg::b_item;
endclass

class param_drv #(type BASE = my_base_agent) extends BASE;
  function void check();
    from_repo_b = 1;
  endfunction
endclass
"#;
    let agents_file = dir.join("repo_b/agents/my_agent.sv");
    std::fs::write(&agents_file, agents_src).unwrap();

    let mut c = Client::start_with_opts(&dir, r#"{"lintTrigger":"off"}"#);

    // 0. `references/` was skipped completely.
    let ghost = c.request("workspace/symbol", r#"{"query":"corpus_ghost"}"#);
    assert!(ghost.contains(r#""result":[]"#), "references/ must be skipped: {ghost}");

    // 1. `class my_agent extends my_base_agent` resolves #1 to `repo_b/env/my_base_agent.sv`
    //    (not `int my_base_agent` member, not `repo_a`, and not `repo_b/testdata`).
    let (l1, c1) = pos(agents_src, "extends my_base_agent", 0, 10);
    let def1 = c.at("textDocument/definition", &agents_file, l1, c1);
    let first_uri_pos =
        def1.find("repo_b/env/my_base_agent.sv").unwrap_or_else(|| panic!("missing repo_b base: {def1}"));
    if let Some(other_pos) = def1.find("repo_a/env/my_base_agent.sv") {
        assert!(first_uri_pos < other_pos, "repo_b definition must rank ahead of repo_a: {def1}");
    }
    if let Some(td_pos) = def1.find("testdata/mock_agent.sv") {
        assert!(first_uri_pos < td_pos, "non-testdata definition must rank ahead of testdata: {def1}");
    }
    assert!(!def1.contains("repo_b/agents/my_agent.sv"), "member int my_base_agent must not shadow extends: {def1}");

    // 2. `class sub_item extends env_pkg::b_item` & `class b_item extends env_pkg::b_item`
    //    resolve through `package env_pkg; `include "b_item.svh"` to `b_item.svh`!
    let (l2, c2) = pos(agents_src, "env_pkg::b_item", 0, 11);
    let def2 = c.at("textDocument/definition", &agents_file, l2, c2);
    assert!(def2.contains("repo_b/pkg/b_item.svh"), "pkg::b_item should resolve to included header: {def2}");

    let (l2b, c2b) = pos(agents_src, "env_pkg::b_item", 1, 11);
    let def2b = c.at("textDocument/definition", &agents_file, l2b, c2b);
    assert!(
        def2b.contains("repo_b/pkg/b_item.svh"),
        "same-named class extending pkg::b_item must not self-match: {def2b}"
    );

    // 3. `class param_drv #(type BASE = my_base_agent) extends BASE` resolves `BASE` to the type parameter
    //    (and inherited `from_repo_b` from default `my_base_agent` resolves to `repo_b/env/my_base_agent.sv`!).
    let (l3, c3) = pos(agents_src, "extends BASE", 0, 9);
    let def3 = c.at("textDocument/definition", &agents_file, l3, c3);
    assert!(def3.contains("repo_b/agents/my_agent.sv"), "extends BASE should jump to type BASE parameter: {def3}");
    assert!(def3.contains("repo_b/env/my_base_agent.sv"), "extends BASE should also surface default base type: {def3}");

    let (l3m, c3m) = pos(agents_src, "from_repo_b", 0, 3);
    let def3m = c.at("textDocument/definition", &agents_file, l3m, c3m);
    assert!(def3m.contains("repo_b/env/my_base_agent.sv"), "inherited member via type parameter default: {def3m}");

    // 4. `svlang/rtlHierarchy` with `activeUri` inside `repo_b` scopes roots to `repo_b` (`top_b`, excluding `top_a`).
    let hier_b = c.request("svlang/rtlHierarchy", &format!(r#"{{"activeUri":"file://{}"}}"#, agents_file.display()));
    assert!(hier_b.contains(r#""moduleName":"top_b""#), "{hier_b}");
    assert!(!hier_b.contains(r#""moduleName":"top_a""#), "activeUri should scope RTL roots to repo_b: {hier_b}");
    let kids_b = c.request(
        "svlang/rtlHierarchy",
        &format!(r#"{{"moduleName":"top_b","activeUri":"file://{}"}}"#, top_b_file.display()),
    );
    assert!(kids_b.contains(r#""instanceName":"u_leaf""#) && kids_b.contains(r#""moduleName":"leaf_b""#), "{kids_b}");

    let _ = c.request("shutdown", "null");
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn rtl_signal_trace_marks_inout_port_as_driver_and_load() {
    let dir = std::env::temp_dir().join(format!("svlang-lsp-inout-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();

    let rtl = r#"module pad_cell (
  inout wire [7:0] dq,
  input logic      oe,
  input logic [7:0] tx
);
  assign dq = oe ? tx : 8'bz;
endmodule

module bus_top (
  inout  wire  [7:0] pad_io,
  input  logic       oe,
  input  logic [7:0] tx,
  output logic [7:0] rx
);
  pad_cell u_pad (
    .dq (pad_io),
    .oe (oe),
    .tx (tx)
  );
  assign rx = pad_io;
endmodule
"#;
    let rtl_file = dir.join("bus.sv");
    std::fs::write(&rtl_file, rtl).unwrap();

    let mut c = Client::start_with_opts(&dir, r#"{"lintTrigger":"off"}"#);
    let (pl, pc) = pos(rtl, "pad_io", 0, 2);
    let trace = c.at("svlang/traceSignal", &rtl_file, pl, pc);
    assert!(trace.contains(r#""name":"pad_io""#), "{trace}");

    let (drivers_part, loads_part) =
        trace.split_once(r#""loads":["#).unwrap_or_else(|| panic!("missing loads array: {trace}"));
    assert!(
        drivers_part.contains(r#".dq (pad_io)"#) && drivers_part.contains(r#""kind":"inout""#),
        "inout port connection must appear in drivers with kind=inout: {trace}"
    );
    assert!(
        loads_part.contains(r#".dq (pad_io)"#) && loads_part.contains(r#""kind":"inout""#),
        "inout port connection must appear in loads with kind=inout: {trace}"
    );
    assert!(loads_part.contains(r#"assign rx = pad_io;"#), "load assignment missing: {trace}");

    let _ = c.request("shutdown", "null");
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn autoproject_header_owner_links_pins_uvm_jumps_codelens_and_project_rpcs() {
    let dir = std::env::temp_dir().join(format!("svlang-lsp-dvt-flow-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(dir.join("inc")).unwrap();
    std::fs::create_dir_all(dir.join("pkg")).unwrap();
    std::fs::create_dir_all(dir.join("agents")).unwrap();
    std::fs::create_dir_all(dir.join("rtl")).unwrap();
    std::fs::create_dir_all(dir.join("tb")).unwrap();
    std::fs::create_dir_all(dir.join("sim")).unwrap();
    let dir = dir.canonicalize().unwrap();

    // 1. Header macro + base types package + agent package `include`ing `.svh` headers (zero config!).
    std::fs::write(dir.join("inc/bus_defs.svh"), "`define BUS_WIDTH 16\n").unwrap();
    let types_pkg_file = dir.join("pkg/z_types_pkg.sv");
    std::fs::write(
        &types_pkg_file,
        "package z_types_pkg;\n  typedef enum logic [1:0] { MODE_IDLE = 2'd0, MODE_FAST = 2'd1 } bus_mode_e;\nendpackage\n",
    )
    .unwrap();

    // Minimal UVM base stubs in a package so zero-$UVM_HOME test machines run deterministically.
    std::fs::write(
        dir.join("pkg/uvm_stub_pkg.sv"),
        "package uvm_stub_pkg;\n\
         class uvm_component;\n  function new(string name = \"\", uvm_component parent = null); endfunction\nendclass\n\
         class uvm_driver extends uvm_component;\n  function new(string name = \"\", uvm_component parent = null); super.new(name, parent); endfunction\nendclass\n\
         class uvm_agent extends uvm_component;\n  function new(string name = \"\", uvm_component parent = null); super.new(name, parent); endfunction\nendclass\n\
         class uvm_env extends uvm_component;\n  function new(string name = \"\", uvm_component parent = null); super.new(name, parent); endfunction\nendclass\n\
         class uvm_test extends uvm_component;\n  function new(string name = \"\", uvm_component parent = null); super.new(name, parent); endfunction\nendclass\n\
         class uvm_config_db #(type T = int);\n\
           static function void set(uvm_component cntxt, string inst_name, string field_name, T value); endfunction\n\
           static function bit get(uvm_component cntxt, string inst_name, string field_name, inout T value); return 1'b1; endfunction\n\
         endclass\n\
         task automatic run_test(string test_name = \"\"); endtask\n\
         endpackage\n",
    )
    .unwrap();

    let drv_hdr = dir.join("agents/axi_driver.svh");
    let drv_src = "\
class axi_driver extends uvm_driver;
  bus_mode_e mode;
  int cfg_val;
  function new(string name = \"axi_driver\", uvm_component parent = null);
    super.new(name, parent);
  endfunction
  function void connect_cfg();
    mode = MODE_FAST;
    void'(uvm_config_db#(int)::get(this, \"\", \"bus_speed_key\", cfg_val));
    cfg_val = cfg_val;
  endfunction
endclass
";
    std::fs::write(&drv_hdr, drv_src).unwrap();

    let agt_hdr = dir.join("agents/axi_agent.svh");
    let agt_clean_src = "\
class axi_agent extends uvm_agent;
  axi_driver m_drv;
  function new(string name = \"axi_agent\", uvm_component parent = null);
    super.new(name, parent);
  endfunction
endclass
";
    std::fs::write(&agt_hdr, agt_clean_src).unwrap();

    let env_pkg_file = dir.join("pkg/a_axi_pkg.sv");
    let env_pkg_src = "\
package a_axi_pkg;
  import uvm_stub_pkg::*;
  import z_types_pkg::*;
  `include \"bus_defs.svh\"
  `include \"axi_driver.svh\"
  `include \"axi_agent.svh\"
  class axi_env extends uvm_env;
    axi_agent m_agt;
  endclass
  class axi_smoke_test extends uvm_test;
    axi_env m_env;
  endclass
endpackage
";
    std::fs::write(&env_pkg_file, env_pkg_src).unwrap();

    let child_rtl = dir.join("rtl/axi_fifo.sv");
    let child_src = "\
module axi_fifo #(
  parameter int WIDTH = 8
) (
  input  logic             clk_i,
  input  logic [WIDTH-1:0] data_i,
  output logic [WIDTH-1:0] data_o
);
  assign data_o = data_i;
endmodule
";
    std::fs::write(&child_rtl, child_src).unwrap();

    let tb_top = dir.join("tb/tb_top.sv");
    let tb_src = "\
module tb_top;
  import uvm_stub_pkg::*;
  import a_axi_pkg::*;
  logic clk;
  logic [15:0] din, dout;

  axi_fifo #(
    .WIDTH (16)
  ) u_fifo (
    .clk_i  (clk),
    .data_i (din),
    .data_o (dout)
  );

  function automatic axi_driver make_drv();
    return axi_driver::type_id::create(\"drv\", null);
  endfunction

  initial begin
    uvm_config_db#(int)::set(null, \"*\", \"bus_speed_key\", 100);
    run_test(\"axi_smoke_test\");
  end
endmodule
";
    std::fs::write(&tb_top, tb_src).unwrap();

    let mut c = Client::start_with_opts(&dir, r#"{"useUvmHome":false,"preset":"default"}"#);

    // A. Header-in-package scope inheritance (`MODE_FAST` in `axi_driver.svh` -> `z_types_pkg.sv`)
    let (ml, mc) = pos(drv_src, "MODE_FAST", 0, 3);
    let def_mode = c.at("textDocument/definition", &drv_hdr, ml, mc);
    assert!(def_mode.contains("pkg/z_types_pkg.sv"), "header should inherit owning package imports: {def_mode}");

    // B. Header-in-owner live linting (`cfg_val = cfg_val;` -> `SVL-COR-004` inside `.svh` header!)
    let open_hdr = format!(
        r#"{{"textDocument":{{"uri":"file://{}","languageId":"systemverilog","version":1,"text":{}}}}}"#,
        drv_hdr.display(),
        json_str(drv_src)
    );
    c.notify("textDocument/didOpen", &open_hdr);
    let hdr_diags = c.diagnostics(&drv_hdr);
    assert!(hdr_diags.contains("SVL-COR-010"), "expected live lint finding inside opened .svh header: {hdr_diags}");

    // C. Clickable `` `include "axi_driver.svh" `` (`documentLink` + `definition`)
    let inc_links = c.request(
        "textDocument/documentLink",
        &format!(r#"{{"textDocument":{{"uri":"file://{}"}}}}"#, env_pkg_file.display()),
    );
    assert!(inc_links.contains("agents/axi_driver.svh"), "documentLink must resolve include: {inc_links}");
    assert!(inc_links.contains("inc/bus_defs.svh"), "documentLink must resolve bus_defs.svh: {inc_links}");
    let (il, ic) = pos(env_pkg_src, "axi_driver.svh", 0, 3);
    let def_inc = c.at("textDocument/definition", &env_pkg_file, il, ic);
    assert!(def_inc.contains("agents/axi_driver.svh"), "F12 on `include must jump to header: {def_inc}");

    // D. Named parameter `#(.WIDTH(16))` and named port `.data_i(din)` jump to `axi_fifo.sv`
    let (wl, wc) = pos(tb_src, ".WIDTH", 0, 2);
    let def_param = c.at("textDocument/definition", &tb_top, wl, wc);
    assert!(def_param.contains("rtl/axi_fifo.sv") && line_of(&def_param) == vec![1], "param jump failed: {def_param}");

    let (dl, dc) = pos(tb_src, ".data_i", 0, 3);
    let def_port = c.at("textDocument/definition", &tb_top, dl, dc);
    assert!(def_port.contains("rtl/axi_fifo.sv") && line_of(&def_port) == vec![4], "port jump failed: {def_port}");

    // E. `axi_driver::type_id::create(...)` jumps to `axi_driver::new`
    let (cl, cc) = pos(tb_src, "create(\"drv\"", 0, 2);
    let def_create = c.at("textDocument/definition", &tb_top, cl, cc);
    assert!(def_create.contains("agents/axi_driver.svh"), "type_id::create jump failed: {def_create}");

    // F. `uvm_config_db` string key jump (`::get` in `axi_driver.svh` -> `::set` in `tb_top.sv`)
    let (kl, kc) = pos(drv_src, "bus_speed_key", 0, 4);
    let def_cfg = c.at("textDocument/definition", &drv_hdr, kl, kc);
    assert!(
        def_cfg.find("tb/tb_top.sv").unwrap_or(usize::MAX)
            < def_cfg.find("agents/axi_driver.svh").unwrap_or(usize::MAX),
        "uvm_config_db::get key should jump to ::set in tb_top.sv first: {def_cfg}"
    );

    // G. `run_test("axi_smoke_test")` string jump -> `class axi_smoke_test`
    let (tl, tc) = pos(tb_src, "axi_smoke_test", 0, 4);
    let def_test = c.at("textDocument/definition", &tb_top, tl, tc);
    assert!(def_test.contains("pkg/a_axi_pkg.sv"), "run_test string jump failed: {def_test}");

    // H. CodeLens pills (`Included in package a_axi_pkg` on `.svh`, `1 instance` on `axi_fifo.sv`)
    let hdr_lens =
        c.request("textDocument/codeLens", &format!(r#"{{"textDocument":{{"uri":"file://{}"}}}}"#, drv_hdr.display()));
    assert!(hdr_lens.contains("Included in package a_axi_pkg"), "missing owning package CodeLens: {hdr_lens}");
    let fifo_lens = c
        .request("textDocument/codeLens", &format!(r#"{{"textDocument":{{"uri":"file://{}"}}}}"#, child_rtl.display()));
    assert!(fifo_lens.contains("1 instance"), "missing module instance count CodeLens: {fifo_lens}");

    // I. First-class `.f` filelist LSP: `documentLink`, `definition`, and `FL-PATH-001` diagnostics
    let fl_file = dir.join("sim/top.f");
    let fl_text = "+incdir+../inc\n../rtl/axi_fifo.sv\n../rtl/missing_ghost.sv\n";
    let open_fl = format!(
        r#"{{"textDocument":{{"uri":"file://{}","languageId":"sv-filelist","version":1,"text":{}}}}}"#,
        fl_file.display(),
        json_str(fl_text)
    );
    c.notify("textDocument/didOpen", &open_fl);
    let fl_diags = c.diagnostics(&fl_file);
    assert!(
        fl_diags.contains("FL-PATH-001") && fl_diags.contains("missing_ghost.sv"),
        "filelist diag failed: {fl_diags}"
    );
    let fl_links = c.request(
        "textDocument/documentLink",
        &format!(r#"{{"textDocument":{{"uri":"file://{}"}}}}"#, fl_file.display()),
    );
    assert!(fl_links.contains("rtl/axi_fifo.sv"), "filelist documentLink failed: {fl_links}");
    let fl_def = c.at("textDocument/definition", &fl_file, 1, 8);
    assert!(fl_def.contains("rtl/axi_fifo.sv"), "filelist F12 definition failed: {fl_def}");

    // J. Custom DVT/Verissimo RPCs (`projectInfo`, `uvmHierarchy`, `waiveFinding`, `initProject`, `lintProject`, `explainRule`)
    let pinfo = c.request("svlang/projectInfo", "{}");
    assert!(
        pinfo.contains(r#""mode":"inferred""#) && pinfo.contains("tb_top") && pinfo.contains("axi_smoke_test"),
        "{pinfo}"
    );

    let uvm_tree = c.request("svlang/uvmHierarchy", "{}");
    assert!(
        uvm_tree.contains(r#""className":"axi_smoke_test""#)
            && uvm_tree.contains(r#""className":"axi_env""#)
            && uvm_tree.contains(r#""className":"axi_agent""#)
            && uvm_tree.contains(r#""className":"axi_driver""#),
        "UVM hierarchy failed: {uvm_tree}"
    );

    let waive_res = c.request(
        "svlang/waiveFinding",
        &format!(
            r#"{{"rule":"SVL-COR-010","uri":"file://{}","line":10,"reason":"intentional test"}}"#,
            drv_hdr.display()
        ),
    );
    assert!(waive_res.contains(r#""ok":true"#) && dir.join(".svlang/waivers.json").is_file(), "{waive_res}");
    let hdr_after_waive = c.diagnostics(&drv_hdr);
    assert!(
        !hdr_after_waive.contains("SVL-COR-010"),
        "waiver in .svlang/waivers.json must clear diagnostic: {hdr_after_waive}"
    );

    std::fs::write(
        &tb_top,
        tb_src.replace("    return axi_driver::type_id::create(\"drv\", null);\n", "    return null;\n"),
    )
    .unwrap();
    let init_res = c.request("svlang/initProject", r#"{"format":"json","writeBaseline":true}"#);
    assert!(
        init_res.contains(r#""ok":true"#)
            && dir.join(".svlang/project.json").is_file()
            && dir.join(".svlang/generated/rtl.f").is_file()
            && dir.join(".svlang/generated/dv.f").is_file()
            && dir.join(".svlang/generated/scan.json").is_file()
            && dir.join(".svlang/baseline.json").is_file(),
        "pure-Rust initProject failed: {init_res}"
    );
    let generated_fl = std::fs::read_to_string(dir.join(".svlang/generated/dv.f")).unwrap();
    assert!(
        generated_fl.find("pkg/z_types_pkg.sv").unwrap() < generated_fl.find("pkg/a_axi_pkg.sv").unwrap(),
        ".svlang/generated/dv.f must preserve topological package order: {generated_fl}"
    );

    let pinfo_after = c.request("svlang/projectInfo", "{}");
    assert!(
        pinfo_after.contains(r#""mode":"config""#) && pinfo_after.contains(r#""autoDiscover":false"#),
        "{pinfo_after}"
    );

    let triage = c.request("svlang/lintProject", "{}");
    assert!(
        triage.contains(r#""errors":0"#) && triage.contains(r#""warnings":0"#),
        "post-baseline triage should be clean: {triage}"
    );

    let explain = c.request("svlang/explainRule", r#"{"rule":"SVL-CON-024"}"#);
    assert!(explain.contains("SVL-CON-024"), "{explain}");

    let _ = c.request("shutdown", "null");
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn dot_svlang_locked_multitb_collaterals_svg_hover_macro_expand_bind_and_xmr() {
    let dir = std::env::temp_dir().join(format!("svlang-lsp-unified-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    for sub in ["rtl", "dv/dma_tb", "dv/pcie_tb", "fpv", "specs", "untracked_junk", ".svlang"] {
        std::fs::create_dir_all(dir.join(sub)).unwrap();
    }
    let dir = dir.canonicalize().unwrap();

    // 0. Untracked broken file on disk: must NOT be indexed or linted because `.svlang/project.json`
    //    is set up beforehand with `"auto_discover": false`!
    std::fs::write(dir.join("untracked_junk/ghost.sv"), "module ghost_junk_mod( $$$ syntax error ;\n").unwrap();

    // 1. RTL core with generate block + internal CSR signal + macro invocation.
    let rtl_file = dir.join("rtl/dma_core.sv");
    let rtl_src = "\
`define DECL_CSR_REG(nm, w) logic [w-1:0] nm; assign nm = '0;
module dma_leaf(input logic clk_i, output logic valid_o);
  assign valid_o = clk_i;
endmodule

module dma_core(input logic clk_i, input logic rst_ni, output logic done_o);
  `DECL_CSR_REG(ctrl_shadow, 32)
  logic [31:0] internal_fsm_q;
  genvar g;
  generate
    for (g = 0; g < 2; g++) begin : gen_lanes
      dma_leaf u_leaf(.clk_i(clk_i), .valid_o(done_o));
    end
  endgenerate
endmodule
";
    std::fs::write(&rtl_file, rtl_src).unwrap();

    // 2. Two separate testbenches (`dv/dma_tb` and `dv/pcie_tb`), BOTH declaring `module tb_top` and `tb_cfg.svh`!
    std::fs::write(dir.join("dv/dma_tb/tb_cfg.svh"), "`define TB_TAG 1\n").unwrap();
    let dma_tb_file = dir.join("dv/dma_tb/tb_top.sv");
    let dma_tb_src = "\
`include \"tb_cfg.svh\"
class ctrl_reg;
  int enable;
endclass

module tb_top;
  logic clk, rst_n, done;
  ctrl_reg m_ctrl;
  dma_core u_dut(.clk_i(clk), .rst_ni(rst_n), .done_o(done));
  initial begin
    void'($root.tb_top.u_dut.gen_lanes[0].u_leaf.valid_o);
    uvm_hdl_read(\"tb_top.u_dut.internal_fsm_q\", clk);
  end
endmodule
";
    std::fs::write(&dma_tb_file, dma_tb_src).unwrap();

    std::fs::write(dir.join("dv/pcie_tb/tb_cfg.svh"), "`define TB_TAG 2\n").unwrap();
    let pcie_tb_file = dir.join("dv/pcie_tb/tb_top.sv");
    let pcie_tb_src = "\
`include \"tb_cfg.svh\"
module tb_top;
  logic clk, rst_n, done;
  dma_core u_dut(.clk_i(clk), .rst_ni(rst_n), .done_o(done));
endmodule
";
    std::fs::write(&pcie_tb_file, pcie_tb_src).unwrap();

    // 3. FPV bind file binding `dma_sva_chk` onto `dma_core` and referencing `internal_fsm_q` in `dma_core` scope!
    let fpv_file = dir.join("fpv/dma_binds.sv");
    let fpv_src = "\
module dma_sva_chk(input logic clk_i, input logic [31:0] fsm_sig);
endmodule
bind dma_core dma_sva_chk u_dma_chk(.clk_i(clk_i), .fsm_sig(internal_fsm_q));
";
    std::fs::write(&fpv_file, fpv_src).unwrap();

    // 4. Collaterals: SystemRDL (`regs.rdl`), IP-XACT (`regs.xml`), SDC (`func.sdc`), UPF (`power.upf`).
    let rdl_file = dir.join("specs/regs.rdl");
    let rdl_valid_src = "\
addrmap dma_regs {
  reg {
    field { sw = rw; hw = r; desc = \"Channel enable\"; } enable[0:0] = 0x0;
    field { sw = r;  hw = w; desc = \"Busy status\"; } busy[1:1] = 0x0;
  } ctrl_reg @ 0x0;
};
";
    std::fs::write(&rdl_file, rdl_valid_src).unwrap();

    let ipx_file = dir.join("specs/ipxact_bad.xml");
    let ipx_bad_src = "\
<?xml version=\"1.0\" encoding=\"UTF-8\"?>
<ipxact:component xmlns:ipxact=\"http://www.accellera.org/XMLSchema/IPXACT/1685-2014\">
  <ipxact:name>dma_ipx</ipxact:name>
  <ipxact:memoryMaps>
    <ipxact:memoryMap>
      <ipxact:name>mm0</ipxact:name>
      <ipxact:addressBlock>
        <ipxact:name>ab0</ipxact:name>
        <ipxact:baseAddress>0x0</ipxact:baseAddress>
        <ipxact:width>32</ipxact:width>
        <ipxact:register>
          <ipxact:name>r0</ipxact:name>
          <ipxact:addressOffset>0x0</ipxact:addressOffset>
          <ipxact:size>32</ipxact:size>
          <ipxact:field><ipxact:name>f0</ipxact:name><ipxact:bitOffset>0</ipxact:bitOffset><ipxact:bitWidth>8</ipxact:bitWidth></ipxact:field>
        </ipxact:register>
        <ipxact:register>
          <ipxact:name>r1_collide</ipxact:name>
          <ipxact:addressOffset>0x0</ipxact:addressOffset>
          <ipxact:size>32</ipxact:size>
          <ipxact:field><ipxact:name>f1</ipxact:name><ipxact:bitOffset>0</ipxact:bitOffset><ipxact:bitWidth>8</ipxact:bitWidth></ipxact:field>
        </ipxact:register>
      </ipxact:addressBlock>
    </ipxact:memoryMap>
  </ipxact:memoryMaps>
</ipxact:component>
";
    std::fs::write(&ipx_file, ipx_bad_src).unwrap();

    let sdc_file = dir.join("specs/func.sdc");
    let sdc_src = "create_clock -name sys_clk -period 2.0 [get_ports clk_i]\nset_input_delay -clock sys_clk 0.4 [get_ports rst_ni]\n";
    std::fs::write(&sdc_file, sdc_src).unwrap();

    let upf_file = dir.join("specs/power.upf");
    let upf_src = "set_design_top dma_core\ncreate_power_domain PD_TOP -include_scope\nset_isolation iso_bad -domain PD_MISSING\n";
    std::fs::write(&upf_file, upf_src).unwrap();

    // 5. Pre-configure `.svlang/project.json` BEFORE starting `svlang lsp` (`auto_discover: false`!).
    let pre_project_json = "\
{
  \"auto_discover\": false,
  \"default_target\": \"dv:dma_tb\",
  \"targets\": {
    \"rtl\": {
      \"kind\": \"rtl\",
      \"top\": \"dma_core\",
      \"preset\": \"soundness\",
      \"sources\": [\"rtl/dma_core.sv\"]
    },
    \"dv:dma_tb\": {
      \"kind\": \"dv\",
      \"top\": \"tb_top\",
      \"preset\": \"default\",
      \"include_dirs\": [\"dv/dma_tb\"],
      \"sources\": [\"rtl/dma_core.sv\", \"dv/dma_tb/tb_top.sv\"]
    },
    \"dv:pcie_tb\": {
      \"kind\": \"dv\",
      \"top\": \"tb_top\",
      \"preset\": \"default\",
      \"include_dirs\": [\"dv/pcie_tb\"],
      \"sources\": [\"rtl/dma_core.sv\", \"dv/pcie_tb/tb_top.sv\"]
    },
    \"fpv\": {
      \"kind\": \"fpv\",
      \"top\": \"dma_core\",
      \"preset\": \"formal-ready\",
      \"sources\": [\"rtl/dma_core.sv\", \"fpv/dma_binds.sv\"]
    }
  },
  \"collaterals\": {
    \"rdl\": [\"specs/regs.rdl\"],
    \"ipxact\": [\"specs/ipxact_bad.xml\"],
    \"sdc\": [\"specs/func.sdc\"],
    \"upf\": [\"specs/power.upf\"]
  }
}
";
    std::fs::write(dir.join(".svlang/project.json"), pre_project_json).unwrap();

    let mut c = Client::start_with_opts(&dir, r#"{"useUvmHome":false}"#);

    // A. Verify pre-configured `.svlang/project.json` did NOT auto-generate `.svlang/generated` and did NOT index `untracked_junk/ghost.sv`!
    assert!(!dir.join(".svlang/generated").exists(), "pre-configured .svlang must not auto-generate files");
    let ws_syms = c.request("workspace/symbol", r#"{"query":"ghost_junk"}"#);
    assert!(
        ws_syms.contains(r#""result":[]"#),
        "locked .svlang/project.json must not index unreferenced directories: {ws_syms}"
    );
    let pinfo = c.request("svlang/projectInfo", "{}");
    assert!(
        pinfo.contains(r#""mode":"config""#)
            && pinfo.contains(r#""autoDiscover":false"#)
            && pinfo.contains(r#""dv:dma_tb""#)
            && pinfo.contains(r#""dv:pcie_tb""#)
            && pinfo.contains("specs/regs.rdl"),
        "projectInfo failed: {pinfo}"
    );
    // Multi-target `lintProject` checks all 4 targets cleanly without duplicate `tb_top` errors or `untracked_junk` syntax errors!
    let multi_lint = c.request("svlang/lintProject", "{}");
    assert!(multi_lint.contains(r#""errors":0"#), "multi-TB lintProject should have 0 errors: {multi_lint}");

    // B. Macro Expansion Hover + `svlang/expandMacro` full side-tab RPC on `` `DECL_CSR_REG(ctrl_shadow, 32) ``
    let (ml, mc) = pos(rtl_src, "`DECL_CSR_REG(ctrl_shadow", 0, 3);
    let macro_hov = c.at("textDocument/hover", &rtl_file, ml, mc);
    assert!(
        macro_hov.contains("Preprocessor Expansion")
            && macro_hov.contains("ctrl_shadow")
            && macro_hov.contains("command:svlang.expandMacro?"),
        "macro expansion hover missing expected content: {macro_hov}"
    );
    let macro_rpc = c.at("svlang/expandMacro", &rtl_file, ml, mc);
    assert!(
        macro_rpc.contains(r#""ok":true"#) && macro_rpc.contains("logic [32 - 1:0] ctrl_shadow"),
        "svlang/expandMacro RPC failed: {macro_rpc}"
    );

    // C. RTL Port Hover includes `[Trace Drivers & Loads](command:svlang.traceSignal?...)`
    let (pl, pc) = pos(rtl_src, "clk_i, input logic rst_ni", 0, 2);
    let port_hov = c.at("textDocument/hover", &rtl_file, pl, pc);
    assert!(port_hov.contains("command:svlang.traceSignal?"), "RTL port hover missing traceSignal action: {port_hov}");

    // D. `bind` directive: internal target signal jump (`internal_fsm_q` in `fpv/dma_binds.sv` -> `rtl/dma_core.sv`) + `Bound:` CodeLens on `dma_core`!
    let (bl, bc) = pos(fpv_src, "internal_fsm_q", 0, 4);
    let bind_sig_def = c.at("textDocument/definition", &fpv_file, bl, bc);
    assert!(
        bind_sig_def.contains("rtl/dma_core.sv"),
        "bind arg should resolve internal signal in target module scope: {bind_sig_def}"
    );
    let rtl_lenses =
        c.request("textDocument/codeLens", &format!(r#"{{"textDocument":{{"uri":"file://{}"}}}}"#, rtl_file.display()));
    assert!(
        rtl_lenses.contains("Bound: dma_sva_chk (u_dma_chk)"),
        "expected Bound checker CodeLens on dma_core: {rtl_lenses}"
    );

    // E. Hierarchical XMR jumps (`$root.tb_top.u_dut.gen_lanes[0].u_leaf.valid_o` and `uvm_hdl_read("tb_top.u_dut.internal_fsm_q", ...)`)
    let (xl, xc) = pos(dma_tb_src, "valid_o);", 0, 2);
    let xmr_def = c.at("textDocument/definition", &dma_tb_file, xl, xc);
    assert!(xmr_def.contains("rtl/dma_core.sv"), "$root + generate XMR jump failed: {xmr_def}");

    let (hl, hc) = pos(dma_tb_src, "internal_fsm_q\",", 0, 4);
    let hdl_str_def = c.at("textDocument/definition", &dma_tb_file, hl, hc);
    assert!(hdl_str_def.contains("rtl/dma_core.sv"), "uvm_hdl_read XMR string jump failed: {hdl_str_def}");

    // F. SystemRDL LSP: Outline, Base64 SVG Hover + Linked SV jump, and live overlap diagnostic (`RDL-VAL-004`)
    c.notify(
        "textDocument/didOpen",
        &format!(
            r#"{{"textDocument":{{"uri":"file://{}","languageId":"systemrdl","version":1,"text":{}}}}}"#,
            rdl_file.display(),
            json_str(rdl_valid_src)
        ),
    );
    let rdl_syms = c.request(
        "textDocument/documentSymbol",
        &format!(r#"{{"textDocument":{{"uri":"file://{}"}}}}"#, rdl_file.display()),
    );
    assert!(
        rdl_syms.contains("dma_regs") && rdl_syms.contains("ctrl_reg") && rdl_syms.contains("enable"),
        "{rdl_syms}"
    );
    let (rl, rc) = pos(rdl_valid_src, "ctrl_reg @", 0, 3);
    let rdl_hov = c.at("textDocument/hover", &rdl_file, rl, rc);
    assert!(
        rdl_hov.contains("data:image/svg+xml;base64,")
            && rdl_hov.contains("Channel enable")
            && rdl_hov.contains("command:svlang.openLocation?"),
        "RDL hover missing inline Base64 SVG diagram or jump action: {rdl_hov}"
    );
    let rdl_to_sv_def = c.at("textDocument/definition", &rdl_file, rl, rc);
    assert!(rdl_to_sv_def.contains("dv/dma_tb/tb_top.sv"), "RDL -> SV RAL class jump failed: {rdl_to_sv_def}");

    // Reverse SV RAL class `ctrl_reg` Hover shows inline Base64 SVG bit-field diagram from `specs/regs.rdl`!
    let (crl, crc) = pos(dma_tb_src, "class ctrl_reg", 0, 8);
    let sv_ral_hov = c.at("textDocument/hover", &dma_tb_file, crl, crc);
    assert!(
        sv_ral_hov.contains("data:image/svg+xml;base64,") && sv_ral_hov.contains("regs.rdl"),
        "SV RAL class hover should embed RDL SVG bitfield card: {sv_ral_hov}"
    );

    // Mutate RDL to introduce bit overlap `[1:0]` vs `[1:1]` -> expect `RDL-VAL-004`!
    let rdl_overlap = rdl_valid_src.replace("enable[0:0]", "enable[1:0]");
    c.notify(
        "textDocument/didChange",
        &format!(
            r#"{{"textDocument":{{"uri":"file://{}","version":2}},"contentChanges":[{{"text":{}}}]}}"#,
            rdl_file.display(),
            json_str(&rdl_overlap)
        ),
    );
    let rdl_diags = c.diagnostics(&rdl_file);
    assert!(rdl_diags.contains("RDL-VAL-004"), "expected RDL field overlap diagnostic: {rdl_diags}");

    // G. IP-XACT XML (`IPX-VAL-005` offset collision), SDC (`500.00 MHz` hover + `clk_i` -> RTL port jump), and UPF (`UPF-DOM-002` + `dma_core` -> RTL jump)
    c.notify(
        "textDocument/didOpen",
        &format!(
            r#"{{"textDocument":{{"uri":"file://{}","languageId":"ipxact","version":1,"text":{}}}}}"#,
            ipx_file.display(),
            json_str(ipx_bad_src)
        ),
    );
    let ipx_diags = c.diagnostics(&ipx_file);
    assert!(ipx_diags.contains("IPX-VAL-005"), "expected IP-XACT register collision diagnostic: {ipx_diags}");

    c.notify(
        "textDocument/didOpen",
        &format!(
            r#"{{"textDocument":{{"uri":"file://{}","languageId":"sdc","version":1,"text":{}}}}}"#,
            sdc_file.display(),
            json_str(sdc_src)
        ),
    );
    let (sl, sc) = pos(sdc_src, "sys_clk -period", 0, 2);
    let sdc_hov = c.at("textDocument/hover", &sdc_file, sl, sc);
    assert!(sdc_hov.contains("500.00 MHz"), "SDC clock hover should compute MHz: {sdc_hov}");
    let (spl, spc) = pos(sdc_src, "clk_i]", 0, 2);
    let sdc_def = c.at("textDocument/definition", &sdc_file, spl, spc);
    assert!(sdc_def.contains("rtl/dma_core.sv"), "SDC get_ports jump to RTL port failed: {sdc_def}");

    c.notify(
        "textDocument/didOpen",
        &format!(
            r#"{{"textDocument":{{"uri":"file://{}","languageId":"upf","version":1,"text":{}}}}}"#,
            upf_file.display(),
            json_str(upf_src)
        ),
    );
    let upf_diags = c.diagnostics(&upf_file);
    assert!(upf_diags.contains("UPF-DOM-002"), "expected UPF missing domain warning: {upf_diags}");
    let (ul, uc) = pos(upf_src, "dma_core", 0, 3);
    let upf_def = c.at("textDocument/definition", &upf_file, ul, uc);
    assert!(upf_def.contains("rtl/dma_core.sv"), "UPF set_design_top jump to RTL module failed: {upf_def}");

    let _ = c.request("shutdown", "null");
    let _ = std::fs::remove_dir_all(&dir);
}
