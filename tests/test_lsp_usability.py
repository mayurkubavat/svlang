#!/usr/bin/env python3
"""Exercise a first-open, trace, lint and repair workflow over real svlang lsp stdio."""

import argparse
import json
import os
import subprocess
import tempfile
from http.client import parse_headers
from pathlib import Path
from queue import Empty, Queue
from threading import Thread
from time import monotonic

from _svlang import default_binary


TOP = """module top (
  input logic enable,
  input logic [7:0] payload,
  output logic [7:0] result
);
  logic [7:0] routed;
  gate_byte u_gate (
    .valid(enable),
    .in_byte(payload),
    .out_byte(routed)
  );
  assign result = routed;
endmodule
"""

CHILD = """module gate_byte (
  input logic valid,
  input logic [7:0] in_byte,
  output logic [7:0] out_byte
);
  always_comb begin
    if (valid) begin
      out_byte = in_byte;
    end
  end
endmodule
"""


class Client:
    def __init__(self, process):
        self.process = process
        self.messages = Queue()
        self.next_id = 0
        # A blocking read in this thread keeps the timeout portable across platforms.
        Thread(target=self.read_messages, daemon=True).start()

    def read_messages(self):
        stream = self.process.stdout
        try:
            while True:
                length = parse_headers(stream).get("Content-Length")
                if length is None:
                    raise EOFError("svlang lsp closed stdout or omitted Content-Length")
                self.messages.put(json.loads(stream.read(int(length))))
        except Exception as exc:
            self.messages.put(exc)

    def receive(self, waiting_for):
        deadline = monotonic() + 10
        while True:
            try:
                msg = self.messages.get(timeout=max(0, deadline - monotonic()))
            except Empty:
                raise TimeoutError(f"svlang lsp timed out waiting for {waiting_for}") from None
            if isinstance(msg, Exception):
                raise msg
            yield msg

    def send(self, method, params, **fields):
        body = json.dumps(dict(jsonrpc="2.0", method=method, params=params, **fields)).encode()
        self.process.stdin.write(f"Content-Length: {len(body)}\r\n\r\n".encode() + body)
        self.process.stdin.flush()

    def request(self, method, params):
        self.next_id += 1
        self.send(method, params, id=self.next_id)
        for msg in self.receive(method):
            if msg.get("id") == self.next_id:
                if "error" in msg:
                    raise RuntimeError(f"{method}: {msg['error']}")
                return msg["result"]

    def open(self, path):
        self.send("textDocument/didOpen", {"textDocument": {
            "uri": path.as_uri(), "languageId": "systemverilog", "version": 1, "text": path.read_text(),
        }})

    def diagnostics(self, *paths):
        # Opening or closing a file republishes diagnostics in arbitrary URI order.
        pending = {p.as_uri() for p in paths}
        published = {}
        for msg in self.receive(f"diagnostics for {paths}"):
            if msg.get("method") == "textDocument/publishDiagnostics":
                params = msg["params"]
                uri = params["uri"]
                if uri in pending:
                    published[uri] = params["diagnostics"]
                    pending.remove(uri)
                    if not pending:
                        return published


def position(text, needle):
    prefix = text[:text.index(needle)]
    return {"line": prefix.count("\n"), "character": len(prefix.rsplit("\n", 1)[-1])}


def exercise(client, root, top, child):
    init = client.request("initialize", {
        "rootUri": root.as_uri(), "capabilities": {},
        "initializationOptions": {"lint": False, "syntaxDiagnostics": True, "useUvmHome": False},
    })
    client.send("initialized", {})
    client.open(top)
    first = client.diagnostics(top)
    doc = {"uri": top.as_uri()}
    definition = client.request("textDocument/definition", {
        "textDocument": doc, "position": position(TOP, "gate_byte"),
    })
    trace = client.request("svlang/traceSignal", {
        "textDocument": doc, "position": position(TOP, "routed"),
    })

    client.open(child)
    both = client.diagnostics(top, child)
    client.send("textDocument/didClose", {"textDocument": {"uri": child.as_uri()}})
    closed = client.diagnostics(top, child)

    before = client.request("svlang/lintProject", {})
    # The child is closed. Save on disk and notify the server as a file watcher would.
    child.write_text(CHILD.replace("    if (valid)", "    out_byte = '0;\n    if (valid)"))
    client.send("workspace/didChangeWatchedFiles", {"changes": [{"uri": child.as_uri(), "type": 2}]})
    saved = client.diagnostics(top)
    after = client.request("svlang/lintProject", {})
    client.request("shutdown", None)
    client.send("exit", None)

    failures = []

    def check(label, actual, expected):
        if actual == expected:
            print(f"  [PASS] {label}")
        else:
            print(f"  [FAIL] {label}: expected {expected}, got {actual}")
            failures.append(label)

    capabilities = init["capabilities"].get("experimental", {})
    for feature in ("svlangProjectPreflight", "svlangAuditPreset", "svlangAllTargetBaseline"):
        check(feature, capabilities.get(feature), True)
    check("project scope", before.get("root"), str(root))
    clean = {top.as_uri(): [], child.as_uri(): []}
    check("top alone resolves unopened child", first, {top.as_uri(): []})
    check("opening child keeps both files clean", both, clean)
    check("closing child keeps parent clean and clears child", closed, clean)
    check("parent stays clean after saved child changes", saved, {top.as_uri(): []})
    check("definition jumps to child module",
          [(loc["uri"], loc["range"]["start"]) for loc in definition],
          [(child.as_uri(), position(CHILD, "gate_byte"))])
    for key, line in [("drivers", ".out_byte(routed)"), ("loads", "assign result = routed;")]:
        check(f"routed {key}", [(hit["uri"], hit["lineText"]) for hit in trace[key]], [(top.as_uri(), line)])

    hits = [(rule["rule"], hit["uri"], hit["range"]["start"])
            for domain in before["domains"] for rule in domain["rules"] for hit in rule["hits"]]
    check("inferred latch in child", hits, [("RTL-SYN-005", child.as_uri(), position(CHILD, "out_byte ="))])
    for stage, result, warnings, affected in [("before repair", before, 1, 1), ("after repair", after, 0, 0)]:
        check(f"{stage} errors and warnings", (result["errors"], result["warnings"]), (0, warnings))
        check(f"{stage} filesChecked", result.get("filesChecked"), 2)
        check(f"{stage} filesWithFindings", result.get("filesWithFindings"), affected)
    check("no generated settings or files", {p for p in root.rglob("*") if p.is_file()}, {top, child})
    return failures


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", default=os.environ.get("SVLANG_BIN") or default_binary())
    binary = Path(parser.parse_args().binary).resolve()
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        rtl = root / "rtl"
        rtl.mkdir()
        top, child = rtl / "top.sv", rtl / "gate_byte.sv"
        top.write_text(TOP)
        child.write_text(CHILD)
        with subprocess.Popen([binary, "lsp"], cwd=root, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
            try:
                failures = exercise(Client(proc), root, top, child)
                if proc.wait(timeout=10):
                    raise RuntimeError(f"svlang lsp exited with {proc.returncode}")
            finally:
                if proc.poll() is None:
                    proc.kill()
    if failures:
        raise SystemExit(f"{len(failures)} LSP workflow check(s) failed")


if __name__ == "__main__":
    main()
