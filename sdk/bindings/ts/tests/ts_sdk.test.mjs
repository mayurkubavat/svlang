// @ts-check
import assert from "node:assert/strict";
import { describe, it } from "node:test";

import {
  MCP_PROTOCOL_VERSION,
  McpClient,
  SvlangMcpClient,
  McpRpcError,
  McpToolError,
  WcpClient,
  WcpCodec,
  WcpMessageType,
  WcpProtocolError,
  encodeWcpMessage,
  parseWcpMessage,
  parseWcpResponse,
  resolveSvlangBinary,
} from "../src/index.mjs";

const SV_HIER_SRC = [
  "module core(input logic [7:0] d_in, output logic [7:0] d_out);",
  "  assign d_out = d_in + 8'd1;",
  "endmodule",
  "module aon(input logic [7:0] x, output logic [7:0] y);",
  "  assign y = ~x;",
  "endmodule",
  "module top(input logic [7:0] din, output logic [7:0] dout);",
  "  logic [7:0] mid;",
  "  core u_core(.d_in(din), .d_out(mid));",
  "  aon u_aon(.x(mid), .y(dout));",
  "endmodule",
  "",
].join("\n");

const UPF_SRC = [
  "upf_version 3.1",
  "create_power_domain PD_TOP -include_scope",
  "create_power_domain PD_CORE -elements {u_core}",
  "create_power_switch SW_CORE -domain PD_CORE -input_supply_port {in VDD} -output_supply_port {out VDD_CORE} -control_port {ctrl pwr_en}",
  "set_isolation ISO_CORE -domain PD_CORE -clamp_value 0 -applies_to outputs",
  "",
].join("\n");

const SYSTEMC_SRC = [
  "SC_MODULE(DmaEngine) {",
  "  sc_in<bool> clk;",
  "  tlm::tlm_initiator_socket<64> dma_m;",
  "  tlm::tlm_target_socket<32> csr_s;",
  "  sc_signal<bool> irq_pending;",
  "  SC_CTOR(DmaEngine) { SC_THREAD(transfer_loop); }",
  "};",
  "",
].join("\n");

const LINT_SV_SRC = [
  "module lint_m(input logic clk, input logic d, output reg q);",
  "  always_ff @(posedge clk) q <= d;",
  "endmodule",
  "",
].join("\n");

describe("@svlang/sdk McpClient (live svlang-cpp mcp)", () => {
  it("1) initialize (protocolVersion === '2026-07-28'), ping, and deterministic sorted listTools()", async () => {
    const bin = resolveSvlangBinary();
    assert.ok(bin.includes("svlang-cpp"), `expected resolved svlang-cpp binary, got ${bin}`);

    await using client = new McpClient({ binPath: bin });
    const init = await client.initialize();
    assert.equal(init.protocolVersion, MCP_PROTOCOL_VERSION);
    assert.equal(init.protocolVersion, "2026-07-28");
    assert.equal(init.serverInfo.name, "svlang-sdk");
    assert.ok(init.capabilities?.experimental?.["io.modelcontextprotocol/tasks"]);

    const pong = await client.ping();
    assert.deepEqual(pong, {});

    const tools = await client.listTools();
    assert.equal(tools.length, 15, "expected 15 built-in MCP tools");

    const names = tools.map((t) => t.name);
    const sorted = [...names].sort((a, b) => (a < b ? -1 : a > b ? 1 : 0));
    assert.deepEqual(names, sorted, "tools/list must be deterministically sorted by name");

    for (const required of [
      "design_build_graph",
      "design_entities",
      "design_fanin_cone",
      "design_fanout_cone",
      "lint_file",
      "overlay_explain",
      "plugins_list",
      "power_crossings",
      "refactor_apply",
      "refactor_preview",
      "workspace_close",
      "workspace_open",
      "workspace_remove_file",
      "workspace_set_file",
      "workspace_status",
    ]) {
      assert.ok(names.includes(required), `missing expected MCP tool '${required}'`);
    }
  });

  it("2) listPlugins() confirms svlang.frontend.systemc is live and supports capability filtering", async () => {
    await using client = await McpClient.connect();
    const all = await client.listPlugins();
    assert.ok(all.count >= 4, `expected at least 4 built-in plugins, got ${all.count}`);

    const ids = all.plugins.map((p) => p.id);
    const sortedIds = [...ids].sort((a, b) => (a < b ? -1 : a > b ? 1 : 0));
    assert.deepEqual(ids, sortedIds, "plugins_list must return plugins in deterministic sorted id order");

    const sc = all.plugins.find((p) => p.id === "svlang.frontend.systemc");
    assert.ok(sc, "svlang.frontend.systemc plugin must be registered in svlang-cpp mcp");
    assert.ok(sc.capabilities.includes("frontend"));
    assert.ok(sc.capabilities.includes("overlay_schema"));
    assert.ok(sc.extensions.includes(".sc.h"));
    assert.ok(sc.overlay_schemas.includes("sc.object"));

    const passes = await client.listPlugins("pass");
    assert.equal(passes.count, 1);
    assert.equal(passes.plugins[0].id, "svlang.pass.power_crossings");
  });

  it("3) full DB-free multi-domain workflow: SV + UPF + SystemC .sc.h -> graph -> entities -> cones -> overlay -> power -> lint", async () => {
    await using client = await McpClient.connect();

    const ws = await client.openWorkspace({ ttlMs: 120_000 });
    assert.ok(ws.workspace_id.startsWith("ws-"));
    assert.equal(ws.revision, 0);

    const fSv = await client.setFile(ws.workspace_id, "rtl/top.sv", SV_HIER_SRC, "low");
    assert.equal(fSv.revision, 1);
    assert.equal(fSv.durability, "low");

    const fUpf = await client.setFile(ws.workspace_id, "pwr/top.upf", UPF_SRC, "medium");
    assert.equal(fUpf.revision, 2);
    assert.equal(fUpf.durability, "medium");

    const fSc = await client.setFile(ws.workspace_id, "ip/dma.sc.h", SYSTEMC_SRC, "high");
    assert.equal(fSc.revision, 3);
    assert.equal(fSc.durability, "high");

    const fLint = await client.setFile(ws.workspace_id, "rtl/lint_m.sv", LINT_SV_SRC, "low");
    assert.equal(fLint.revision, 4);

    const status = await client.workspaceStatus(ws.workspace_id);
    assert.equal(status.revision, 4);
    assert.equal(status.file_count, 4);
    assert.ok(status.files.includes("ip/dma.sc.h"));

    const graph = await client.buildGraph(ws.workspace_id, "top");
    assert.ok(graph.graph_id.startsWith("graph-"));
    assert.equal(graph.workspace_id, ws.workspace_id);
    assert.equal(graph.files_processed, 4);
    assert.ok(graph.entity_count > 0);
    assert.ok(graph.edge_count > 0);
    assert.ok(graph.power_crossing_count > 0);

    // Paginated listEntities using the (workspaceId, graphId, opts) signature
    const page1 = await client.listEntities(ws.workspace_id, graph.graph_id, {
      cursor: 0,
      limit: 3,
    });
    assert.equal(page1.cursor, 0);
    assert.equal(page1.entities.length, 3);
    assert.equal(page1.next_cursor, 3);
    assert.equal(page1.truncated, true);

    // Second page using the (graphId, opts) overload
    const page2 = await client.listEntities(graph.graph_id, {
      cursor: page1.next_cursor ?? 3,
      limit: 3,
    });
    assert.equal(page2.cursor, 3);
    assert.ok(page2.entities.length > 0);
    assert.notEqual(page2.entities[0].id, page1.entities[0].id);

    // Fanin & fanout cones
    const fanin = await client.faninCone(graph.graph_id, "/top/dout", {
      maxDepth: 8,
      maxNodes: 32,
      budgetBytes: 4096,
    });
    assert.equal(fanin.root_path, "/top/dout");
    const faninPaths = fanin.nodes.map((n) => n.path);
    assert.ok(faninPaths.includes("/top/mid"), `expected /top/mid in fanin: ${faninPaths}`);
    assert.ok(faninPaths.includes("/top/din"), `expected /top/din in fanin: ${faninPaths}`);

    const fanout = await client.fanoutCone(graph.graph_id, "/top/din", {
      maxDepth: 8,
      maxNodes: 32,
    });
    assert.equal(fanout.root_path, "/top/din");
    assert.ok(fanout.nodes.some((n) => n.path === "/top/dout"));

    // Overlay provenance
    const expl = await client.explainOverlay(
      graph.graph_id,
      "/top/u_core",
      "upf.power_domain",
      "domain",
    );
    assert.equal(expl.schema, "upf.power_domain");
    assert.equal(expl.property, "domain");
    assert.ok(expl.winner, "expected winning UPF power_domain opinion");
    assert.equal(expl.winner.layer_name, "upf");
    assert.equal(expl.winner.value, "PD_CORE");

    // Power domain crossings
    const crossings = await client.powerCrossings(graph.graph_id);
    assert.ok(crossings.total > 0);
    assert.ok(
      crossings.crossings.some(
        (c) =>
          (c.src_domain === "PD_CORE" || c.dst_domain === "PD_CORE") &&
          c.isolation_rule === "ISO_CORE",
      ),
      "expected PD_CORE crossing covered by ISO_CORE",
    );

    // Static linter
    const lint = await client.lintFile(ws.workspace_id, "rtl/lint_m.sv");
    assert.ok(lint.total_findings >= 1);
    const banFinding = lint.findings.find((f) => f.rule_id === "SVL-BAN-001");
    assert.ok(banFinding, "expected SVL-BAN-001 finding on output reg q");
    assert.equal(banFinding.has_fix, true);
    assert.equal(banFinding.fix_safety, "safe");

    // Remove file + close workspace + verify McpToolError on closed workspace
    const rm = await client.removeFile(ws.workspace_id, "ip/dma.sc.h");
    assert.equal(rm.removed, true);

    const closed = await client.closeWorkspace(ws.workspace_id);
    assert.equal(closed.closed, true);

    await assert.rejects(
      () => client.workspaceStatus(ws.workspace_id),
      (err) => {
        assert.ok(err instanceof McpToolError);
        assert.equal(err.code, "E_WORKSPACE_NOT_FOUND");
        return true;
      },
    );
  });

  it("4) two-phase transactional refactorPreview -> refactorApply (including conflict rejection on bad syntax)", async () => {
    await using client = await McpClient.connect();
    const ws = await client.openWorkspace();
    await client.setFile(ws.workspace_id, "m.sv", LINT_SV_SRC, "low");

    // Bad syntax edit must fail preview (`ok: false`) and be rejected by refactorApply
    const bodyOffset = LINT_SV_SRC.indexOf("always_ff");
    assert.ok(bodyOffset > 0);
    const badPrev = await client.refactorPreview(ws.workspace_id, {
      title: "corrupt-syntax",
      edits: [
        {
          path: "m.sv",
          byteOffset: bodyOffset,
          byteLength: 34,
          replacement: "always_ff @@@ broken",
        },
      ],
    });
    assert.equal(badPrev.ok, false);
    assert.ok(
      badPrev.conflicts.some((c) => c.reason.includes("introduces_parse_error")),
      `expected introduces_parse_error conflict, got ${JSON.stringify(badPrev.conflicts)}`,
    );

    await assert.rejects(
      () => client.refactorApply(ws.workspace_id, badPrev.change_id),
      (err) => {
        assert.ok(err instanceof McpToolError);
        assert.equal(err.code, "E_CHANGE_PREVIEW_FAILED");
        return true;
      },
    );

    // Confirm workspace was never mutated by preview or rejected apply
    const statusMid = await client.workspaceStatus(ws.workspace_id);
    assert.equal(statusMid.revision, 1);

    // Valid lint-backed refactorPreview -> refactorApply
    const goodPrev = await client.refactorPreview(ws.workspace_id, {
      title: "fix-reg-to-logic",
      fromLintFile: "m.sv",
      onlyRules: ["SVL-BAN-*"],
    });
    assert.equal(goodPrev.ok, true);
    assert.ok(goodPrev.change_id.startsWith("chg-"));
    assert.ok(goodPrev.combined_unified_diff.includes("output logic q"));

    const applied = await client.refactorApply(ws.workspace_id, goodPrev.change_id);
    assert.equal(applied.applied, true);
    assert.equal(applied.previous_revision, 1);
    assert.equal(applied.revision, 2);
    assert.deepEqual(applied.files_modified, ["m.sv"]);
    assert.ok(applied.total_edits_applied >= 1);

    // Re-linting confirms SVL-BAN-001 is resolved
    const lintAfter = await client.lintFile(ws.workspace_id, "m.sv");
    assert.equal(
      lintAfter.findings.some((f) => f.rule_id === "SVL-BAN-001"),
      false,
      "SVL-BAN-001 should be cleared after transactional refactorApply",
    );
  });

  it("5) 2026-07-28 MCP Tasks (buildGraph task upgrade, getTask, listTasks, sendCancelled) + unknown tool -32602 error", async () => {
    await using client = await McpClient.connect();

    // Initially empty task list
    const initialTasks = await client.listTasks();
    assert.deepEqual(initialTasks, []);

    // Upgrade design_build_graph to a 2026-07-28 MCP Task
    const ws = await client.openWorkspace();
    await client.setFile(ws.workspace_id, "t.sv", SV_HIER_SRC, "low");
    const built = await client.buildGraph(ws.workspace_id, "top", {
      task: { ttl: 60_000, pollInterval: 200 },
    });
    assert.ok(built.task, "expected task metadata on async-upgraded design_build_graph");
    assert.ok(built.task.taskId.startsWith("task-"));
    assert.equal(built.task.toolName, "design_build_graph");
    assert.equal(built.task.status, "completed");

    const fetched = await client.getTask(built.task.taskId);
    assert.equal(fetched.taskId, built.task.taskId);
    assert.equal(fetched.status, "completed");

    const tasks = await client.listTasks();
    assert.equal(tasks.length, 1);
    assert.equal(tasks[0].taskId, built.task.taskId);

    // Fire-and-forget cancellation notification should not disrupt the stdio session
    client.sendCancelled(built.task.taskId, "test cleanup");
    assert.deepEqual(await client.ping(), {});

    // Unknown tool must raise McpRpcError with JSON-RPC code -32602
    await assert.rejects(
      () => client.callTool("nonexistent_tool_xyz", {}),
      (err) => {
        assert.ok(err instanceof McpRpcError);
        assert.equal(err.code, -32602);
        return true;
      },
    );

    // Unknown taskId in tasks/get must also raise McpRpcError(-32602)
    await assert.rejects(
      () => client.getTask("task-does-not-exist"),
      (err) => {
        assert.ok(err instanceof McpRpcError);
        assert.equal(err.code, -32602);
        return true;
      },
    );

    // cancelTask on completed task returns current task record; unknown task throws -32602
    const cancelCompleted = await client.cancelTask(built.task.taskId, "already done");
    assert.equal(cancelCompleted.taskId, built.task.taskId);
    assert.equal(cancelCompleted.status, "completed");

    await assert.rejects(
      () => client.cancelTask("task-does-not-exist", "cancel missing"),
      (err) => {
        assert.ok(err instanceof McpRpcError);
        assert.equal(err.code, -32602);
        return true;
      },
    );
  });

  it("6) cooperative AbortSignal -> notifications/cancelled and ergonomic aliases (SvlangMcpClient, previewRefactor/applyRefactor)", async () => {
    assert.equal(SvlangMcpClient, McpClient);
    assert.equal(WcpCodec, WcpClient);

    await using client = await SvlangMcpClient.connect();

    // 1. Pre-aborted AbortSignal rejects immediately with McpRpcError(-32800, aborted=true)
    const preAborted = new AbortController();
    preAborted.abort("user-cancelled-pre");
    await assert.rejects(
      () => client.ping({ signal: preAborted.signal }),
      (err) => {
        assert.ok(err instanceof McpRpcError);
        assert.equal(err.code, -32800);
        assert.equal(err.aborted, true);
        assert.ok(err.message.includes("user-cancelled-pre"));
        return true;
      },
    );

    // 2. In-flight AbortSignal emits notifications/cancelled and rejects cleanly while keeping session alive
    const inFlight = new AbortController();
    const pendingReq = client.ping({ signal: inFlight.signal });
    inFlight.abort("user-cancelled-inflight");
    await assert.rejects(
      () => pendingReq,
      (err) => {
        assert.ok(err instanceof McpRpcError);
        assert.equal(err.code, -32800);
        assert.equal(err.aborted, true);
        assert.ok(err.message.includes("user-cancelled-inflight"));
        return true;
      },
    );

    // Session remains healthy after cooperative cancellation
    assert.deepEqual(await client.ping(), {});

    // 3. Ergonomic previewRefactor / applyRefactor aliases end-to-end
    const ws = await client.openWorkspace();
    await client.setFile(ws.workspace_id, "alias_m.sv", LINT_SV_SRC, "low");
    const prev = await client.previewRefactor(ws.workspace_id, {
      title: "alias-fix",
      fromLintFile: "alias_m.sv",
      onlyRules: ["SVL-BAN-*"],
    });
    assert.equal(prev.ok, true);
    const applied = await client.applyRefactor(ws.workspace_id, prev.change_id);
    assert.equal(applied.applied, true);
    assert.equal(applied.revision, 2);
  });
});

describe("@svlang/sdk WcpClient (command framing & response parsing)", () => {
  it("7) builds, encodes, and parses WCP commands, responses, events, errors, and chunked streams", () => {
    const wcp = new WcpClient({ delimiter: "\0" });

    const greet = wcp.greeting();
    assert.equal(greet.type, WcpMessageType.GREETING);
    assert.equal(greet.version, "0");
    assert.ok(greet.commands.includes("highlight_cone"));

    assert.deepEqual(wcp.getItemList(), {
      type: "command",
      command: "get_item_list",
    });

    assert.deepEqual(wcp.addVariables(["top.u_core.d_in", "top.mid"]), {
      type: "command",
      command: "add_variables",
      variables: ["top.u_core.d_in", "top.mid"],
    });

    assert.deepEqual(wcp.removeItems([1, "item-2"]), {
      type: "command",
      command: "remove_items",
      items: [1, "item-2"],
    });

    assert.deepEqual(wcp.setViewportTo(1250n), {
      type: "command",
      command: "set_viewport_to",
      timestamp: 1250,
    });

    assert.deepEqual(wcp.setCursor(640), {
      type: "command",
      command: "set_cursor",
      timestamp: 640,
    });

    const coneCmd = wcp.highlightCone("/top/dout", ["/top/mid", "/top/din"], {
      direction: "fanin",
      color: "#ff9900",
      depth: 4,
    });
    assert.deepEqual(coneCmd, {
      type: "command",
      command: "highlight_cone",
      root: "/top/dout",
      signals: ["/top/mid", "/top/din"],
      direction: "fanin",
      color: "#ff9900",
      depth: 4,
    });

    // Bridge helper from MCP ConeSliceResult -> WCP highlight_cone
    const bridged = wcp.highlightConeFromSlice(
      {
        root_path: "/top/dout",
        nodes: [
          { path: "/top/dout" },
          { path: "/top/mid" },
          { path: "/top/din" },
        ],
      },
      { direction: "fanin" },
    );
    assert.deepEqual(bridged.signals, ["/top/dout", "/top/mid", "/top/din"]);

    const markersCmd = wcp.addMarkers([
      { time: 100, name: "reset_release", moveFocus: true },
      { time: 500n, name: "assertion_fail", move_focus: false },
    ]);
    assert.deepEqual(markersCmd, {
      type: "command",
      command: "add_markers",
      markers: [
        { time: 100, name: "reset_release", move_focus: true },
        { time: 500, name: "assertion_fail", move_focus: false },
      ],
    });

    // Null-delimited wire framing + round-trip parsing
    const wire = wcp.encode(coneCmd);
    assert.ok(wire.endsWith("\0"));
    const parsedCmd = parseWcpMessage(wire);
    assert.deepEqual(parsedCmd, coneCmd);

    // Response parsing
    const respWire = encodeWcpMessage(
      { type: "response", command: "get_item_list", ids: [10, 11] },
      "\n",
    );
    const resp = parseWcpResponse(respWire);
    assert.equal(resp.command, "get_item_list");
    assert.deepEqual(resp.ids, [10, 11]);

    // Error response throws WcpProtocolError
    assert.throws(
      () =>
        wcp.parseResponse(
          JSON.stringify({
            type: "error",
            error: "unknown_variable",
            arguments: ["top.bad"],
            message: "Signal top.bad not found in waveform",
          }),
        ),
      (err) => {
        assert.ok(err instanceof WcpProtocolError);
        assert.equal(err.errorCode, "unknown_variable");
        assert.deepEqual(err.arguments, ["top.bad"]);
        return true;
      },
    );

    // Chunked stream parsing across split null-byte and newline frames
    const streamPayload =
      `${JSON.stringify({ type: "greeting", version: "0", commands: ["get_item_list"] })}\0` +
      `${JSON.stringify({ type: "event", event: "waveforms_loaded", source: "sim.fst" })}\n`;
    const part1 = streamPayload.slice(0, 25);
    const part2 = streamPayload.slice(25);
    assert.deepEqual(wcp.feed(part1), []);
    const decoded = wcp.feed(part2);
    assert.equal(decoded.length, 2);
    assert.equal(decoded[0].type, "greeting");
    assert.equal(decoded[1].type, "event");
    assert.equal(decoded[1].event, "waveforms_loaded");
  });
});
