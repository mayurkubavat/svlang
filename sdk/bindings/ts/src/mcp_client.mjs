// @ts-check
import { spawn } from "node:child_process";
import { existsSync } from "node:fs";
import path from "node:path";
import { createInterface } from "node:readline";
import { fileURLToPath } from "node:url";

export const MCP_PROTOCOL_VERSION = "2026-07-28";
export const SDK_VERSION = "0.10.4";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const MAX_STDERR_BYTES = 16 * 1024;
const CLOSE_GRACE_MS = 2000;

/**
 * Error thrown when the MCP server returns a JSON-RPC 2.0 error object
 * (e.g. `-32700`, `-32600`, `-32601`, `-32602`) or a transport/timeout error occurs.
 */
export class McpRpcError extends Error {
  /**
   * @param {number} code
   * @param {string} rpcMessage
   * @param {{ data?: unknown, method?: string, requestId?: number | string, aborted?: boolean, cause?: unknown }} [meta]
   */
  constructor(code, rpcMessage, meta = {}) {
    const prefix = meta.method ? `MCP RPC error (${code}) in ${meta.method}` : `MCP RPC error (${code})`;
    super(`${prefix}: ${rpcMessage}`, meta.cause !== undefined ? { cause: meta.cause } : undefined);
    this.name = "McpRpcError";
    /** @type {number} */
    this.code = code;
    /** @type {string} */
    this.rpcMessage = rpcMessage;
    /** @type {unknown} */
    this.data = meta.data;
    /** @type {string | undefined} */
    this.method = meta.method;
    /** @type {number | string | undefined} */
    this.requestId = meta.requestId;
    /** @type {boolean} */
    this.aborted = Boolean(meta.aborted);
  }
}

/**
 * Error thrown when an MCP `tools/call` succeeds at the JSON-RPC layer
 * but returns an execution error (`isError: true`).
 */
export class McpToolError extends Error {
  /**
   * @param {string} toolName
   * @param {{ isError: boolean, content?: Array<{ type: string, text?: string }>, structuredContent?: any, task?: any }} rawResult
   */
  constructor(toolName, rawResult) {
    const sc = rawResult?.structuredContent;
    const code =
      sc && typeof sc === "object" && sc.error && typeof sc.error.code === "string"
        ? sc.error.code
        : "E_TOOL_ERROR";
    const errMsg =
      sc && typeof sc === "object" && sc.error && typeof sc.error.message === "string"
        ? sc.error.message
        : rawResult?.content?.[0]?.text || `tool '${toolName}' returned isError=true`;
    super(`MCP tool '${toolName}' failed [${code}]: ${errMsg}`);
    this.name = "McpToolError";
    /** @type {string} */
    this.toolName = toolName;
    /** @type {string} */
    this.code = code;
    /** @type {any} */
    this.structuredContent = sc;
    /** @type {string} */
    this.text = rawResult?.content?.[0]?.text ?? errMsg;
    /** @type {any} */
    this.rawResult = rawResult;
  }
}

/**
 * Locate the compiled `svlang-cpp` binary in priority order:
 *   1. Explicit `binPath` argument
 *   2. `SVLANG_CPP_BIN` environment variable
 *   3. Sibling `sdk/build/{release,dev}/apps/cli/svlang-cpp`
 *   4. `svlang-cpp` on `PATH`
 *
 * @param {string} [binPath]
 * @returns {string}
 */
export function resolveSvlangBinary(binPath) {
  if (typeof binPath === "string" && binPath.trim().length > 0) {
    return binPath.trim();
  }
  const envBin = process.env.SVLANG_CPP_BIN;
  if (typeof envBin === "string" && envBin.trim().length > 0) {
    return envBin.trim();
  }

  const exeName = process.platform === "win32" ? "svlang-cpp.exe" : "svlang-cpp";
  const sdkRoot = path.resolve(__dirname, "..", "..", "..");
  const candidates = [
    path.join(sdkRoot, "build", "release", "apps", "cli", exeName),
    path.join(sdkRoot, "build", "dev", "apps", "cli", exeName),
  ];
  for (const candidate of candidates) {
    if (existsSync(candidate)) {
      return candidate;
    }
  }
  return exeName;
}

/**
 * @param {Record<string, unknown>} obj
 * @returns {Record<string, unknown>}
 */
function stripUndefined(obj) {
  /** @type {Record<string, unknown>} */
  const out = {};
  for (const [k, v] of Object.entries(obj)) {
    if (v !== undefined) {
      out[k] = v;
    }
  }
  return out;
}

/**
 * Extract a human-readable cancellation reason string from an `AbortSignal`.
 *
 * @param {AbortSignal} signal
 * @returns {string}
 */
function abortReasonText(signal) {
  const r = signal.reason;
  if (typeof r === "string" && r.length > 0) {
    return r;
  }
  if (r instanceof Error && r.message.length > 0) {
    return r.message;
  }
  return "cancelled by client";
}

/**
 * Normalize a cone target (entity_id number, hierarchical path string, or options object).
 *
 * @param {string} graphId
 * @param {string | number | Record<string, any>} target
 * @param {Record<string, any>} [opts]
 */
function buildConeArgs(graphId, target, opts = {}) {
  /** @type {Record<string, unknown>} */
  const args = { graph_id: graphId };
  /** @type {Record<string, any>} */
  let mergedOpts = opts ?? {};

  if (typeof target === "number") {
    args.entity_id = target;
  } else if (typeof target === "string") {
    args.path = target;
  } else if (target && typeof target === "object") {
    mergedOpts = { ...target, ...opts };
    const entityId = mergedOpts.entity_id ?? mergedOpts.entityId;
    if (entityId !== undefined) {
      args.entity_id = entityId;
    }
    if (mergedOpts.path !== undefined) {
      args.path = mergedOpts.path;
    }
  }

  const maxDepth = mergedOpts.max_depth ?? mergedOpts.maxDepth;
  const maxNodes = mergedOpts.max_nodes ?? mergedOpts.maxNodes;
  const budgetBytes = mergedOpts.budget_bytes ?? mergedOpts.budgetBytes;
  if (maxDepth !== undefined) args.max_depth = maxDepth;
  if (maxNodes !== undefined) args.max_nodes = maxNodes;
  if (budgetBytes !== undefined) args.budget_bytes = budgetBytes;

  return {
    args,
    callOpts: {
      timeoutMs: mergedOpts.timeoutMs,
      signal: mergedOpts.signal,
    },
  };
}

/**
 * Zero-dependency async/await client for the `svlang-cpp mcp` 2026-07-28 stdio JSON-RPC 2.0 server.
 */
export class McpClient {
  /** @type {string} */
  #binPath;
  /** @type {string[]} */
  #args;
  /** @type {string | undefined} */
  #cwd;
  /** @type {Record<string, string | undefined> | undefined} */
  #env;
  /** @type {number} */
  #defaultTimeoutMs;
  /** @type {import("node:child_process").ChildProcessWithoutNullStreams | null} */
  #proc = null;
  /** @type {import("node:readline").Interface | null} */
  #rl = null;
  /** @type {number} */
  #nextId = 1;
  /** @type {Map<number, { resolve: (val: any) => void, reject: (err: Error) => void, cleanup: () => void, method: string }>} */
  #pending = new Map();
  /** @type {string[]} */
  #stderrChunks = [];
  /** @type {number} */
  #stderrBytes = 0;
  /** @type {boolean} */
  #closed = false;
  /** @type {Promise<void> | null} */
  #closingPromise = null;
  /** @type {Error | null} */
  #transportError = null;

  /**
   * @param {{
   *   binPath?: string,
   *   args?: string[],
   *   cwd?: string,
   *   env?: Record<string, string | undefined>,
   *   defaultTimeoutMs?: number,
   * }} [options]
   */
  constructor(options = {}) {
    this.#binPath = resolveSvlangBinary(options.binPath);
    this.#args = Array.isArray(options.args) ? [...options.args] : ["mcp"];
    this.#cwd = options.cwd;
    this.#env = options.env;
    this.#defaultTimeoutMs =
      typeof options.defaultTimeoutMs === "number" && options.defaultTimeoutMs > 0
        ? options.defaultTimeoutMs
        : 30_000;
  }

  /**
   * Create, spawn, and initialize a connected `McpClient`.
   *
   * @param {{
   *   binPath?: string,
   *   args?: string[],
   *   cwd?: string,
   *   env?: Record<string, string | undefined>,
   *   defaultTimeoutMs?: number,
   *   protocolVersion?: string,
   *   clientInfo?: { name: string, version: string },
   * }} [options]
   * @returns {Promise<McpClient>}
   */
  static async connect(options = {}) {
    const client = new McpClient(options);
    try {
      await client.initialize({
        protocolVersion: options.protocolVersion,
        clientInfo: options.clientInfo,
      });
      return client;
    } catch (err) {
      await client.close();
      throw err;
    }
  }

  /** @returns {string} */
  get binPath() {
    return this.#binPath;
  }

  /** @returns {boolean} */
  get isRunning() {
    return this.#proc !== null && !this.#closed && this.#proc.exitCode === null && !this.#proc.killed;
  }

  /** @returns {string} */
  get stderrOutput() {
    return this.#stderrChunks.join("");
  }

  /** @returns {import("node:child_process").ChildProcessWithoutNullStreams} */
  #ensureStarted() {
    if (this.#closed) {
      throw new McpRpcError(-32000, "McpClient is already closed");
    }
    if (this.#transportError) {
      throw this.#transportError;
    }
    if (this.#proc) {
      return this.#proc;
    }

    const proc = spawn(this.#binPath, this.#args, {
      stdio: ["pipe", "pipe", "pipe"],
      cwd: this.#cwd,
      env: this.#env ?? process.env,
    });
    this.#proc = proc;

    proc.stdin.on("error", (err) => {
      if (!this.#closed) {
        this.#failAllPending(new McpRpcError(-32000, `stdin write error: ${err.message}`));
      }
    });

    proc.stderr.setEncoding("utf8");
    proc.stderr.on("data", (chunk) => {
      if (this.#stderrBytes < MAX_STDERR_BYTES) {
        const text = String(chunk);
        this.#stderrChunks.push(text);
        this.#stderrBytes += text.length;
      }
    });

    const rl = createInterface({ input: proc.stdout, crlfDelay: Infinity });
    this.#rl = rl;
    rl.on("line", (line) => {
      this.#handleLine(line);
    });

    proc.on("error", (err) => {
      const rpcErr = new McpRpcError(
        -32000,
        `failed to spawn '${this.#binPath}': ${err.message}`,
      );
      this.#transportError = rpcErr;
      this.#failAllPending(rpcErr);
    });

    proc.on("exit", (code, signal) => {
      this.#rl?.close();
      this.#rl = null;
      if (!this.#closed) {
        const detail = this.stderrOutput.trim();
        const suffix = detail ? ` (stderr: ${detail})` : "";
        const rpcErr = new McpRpcError(
          -32000,
          `svlang-cpp mcp exited unexpectedly (code=${code ?? "null"}, signal=${signal ?? "null"})${suffix}`,
        );
        this.#transportError = rpcErr;
        this.#failAllPending(rpcErr);
      }
    });

    return proc;
  }

  /** @param {string} line */
  #handleLine(line) {
    const trimmed = line.trim();
    if (trimmed.length === 0) {
      return;
    }
    /** @type {any} */
    let msg;
    try {
      msg = JSON.parse(trimmed);
    } catch {
      // Ignore malformed non-JSON line on stdout rather than crashing the event loop.
      return;
    }
    if (!msg || typeof msg !== "object" || !Object.prototype.hasOwnProperty.call(msg, "id")) {
      return;
    }
    const id = msg.id;
    const entry = this.#pending.get(id);
    if (!entry) {
      return;
    }
    this.#pending.delete(id);
    entry.cleanup();
    if (msg.error && typeof msg.error === "object") {
      entry.reject(
        new McpRpcError(
          typeof msg.error.code === "number" ? msg.error.code : -32603,
          typeof msg.error.message === "string" ? msg.error.message : "JSON-RPC error",
          {
            data: msg.error.data,
            method: entry.method,
            requestId: id,
          },
        ),
      );
      return;
    }
    entry.resolve(msg.result);
  }

  /** @param {Error} err */
  #failAllPending(err) {
    for (const [id, entry] of this.#pending.entries()) {
      this.#pending.delete(id);
      entry.cleanup();
      entry.reject(err);
    }
  }

  /**
   * Send a correlated JSON-RPC 2.0 request and await its `result`.
   *
   * Supports cooperative cancellation via `options.signal` (`AbortSignal`), which
   * emits a `notifications/cancelled` frame referencing the in-flight `requestId`
   * and rejects with `McpRpcError(-32800, ..., { aborted: true })`.
   *
   * @template [T=any]
   * @param {string} method
   * @param {Record<string, unknown>} [params]
   * @param {{ timeoutMs?: number, signal?: AbortSignal }} [options]
   * @returns {Promise<T>}
   */
  request(method, params, options = {}) {
    const signal = options?.signal;
    if (signal?.aborted) {
      return Promise.reject(
        new McpRpcError(-32800, abortReasonText(signal), {
          method,
          aborted: true,
          cause: signal.reason,
        }),
      );
    }

    const proc = this.#ensureStarted();
    const id = this.#nextId++;
    const timeoutMs =
      typeof options?.timeoutMs === "number" && options.timeoutMs > 0
        ? options.timeoutMs
        : this.#defaultTimeoutMs;

    /** @type {Record<string, unknown>} */
    const frame = {
      jsonrpc: "2.0",
      id,
      method,
    };
    if (params !== undefined) {
      frame.params = params;
    }

    return new Promise((resolve, reject) => {
      /** @type {(() => void) | null} */
      let onAbort = null;

      const cleanup = () => {
        clearTimeout(timer);
        if (signal && onAbort) {
          signal.removeEventListener("abort", onAbort);
          onAbort = null;
        }
      };

      const timer = setTimeout(() => {
        if (this.#pending.delete(id)) {
          cleanup();
          reject(
            new McpRpcError(-32001, `request timed out after ${timeoutMs}ms`, {
              method,
              requestId: id,
            }),
          );
        }
      }, timeoutMs);

      if (signal) {
        onAbort = () => {
          if (!this.#pending.delete(id)) {
            return;
          }
          cleanup();
          const reason = abortReasonText(signal);
          try {
            if (this.isRunning) {
              this.notify("notifications/cancelled", { requestId: id, reason });
            }
          } catch {
            // Best-effort cancellation notification; ignore if transport is already closed.
          }
          reject(
            new McpRpcError(-32800, reason, {
              method,
              requestId: id,
              aborted: true,
              cause: signal.reason,
            }),
          );
        };
        signal.addEventListener("abort", onAbort, { once: true });
      }

      this.#pending.set(id, { resolve, reject, cleanup, method });
      try {
        proc.stdin.write(`${JSON.stringify(frame)}\n`);
      } catch (err) {
        this.#pending.delete(id);
        cleanup();
        reject(
          new McpRpcError(
            -32000,
            `failed to write JSON-RPC request: ${err instanceof Error ? err.message : String(err)}`,
            { method, requestId: id },
          ),
        );
      }
    });
  }

  /**
   * Send a JSON-RPC 2.0 notification (no `id`, no response expected).
   *
   * @param {string} method
   * @param {Record<string, unknown>} [params]
   */
  notify(method, params) {
    const proc = this.#ensureStarted();
    /** @type {Record<string, unknown>} */
    const frame = {
      jsonrpc: "2.0",
      method,
    };
    if (params !== undefined) {
      frame.params = params;
    }
    proc.stdin.write(`${JSON.stringify(frame)}\n`);
  }

  // ---------------------------------------------------------------------------
  // MCP 2026-07-28 Lifecycle & Discovery
  // ---------------------------------------------------------------------------

  /**
   * Perform the MCP `initialize` handshake and send `notifications/initialized`.
   *
   * @param {{
   *   protocolVersion?: string,
   *   clientInfo?: { name: string, version: string },
   *   capabilities?: Record<string, unknown>,
   *   sendInitializedNotification?: boolean,
   *   timeoutMs?: number,
   *   signal?: AbortSignal,
   * }} [params]
   */
  async initialize(params = {}) {
    const result = await this.request(
      "initialize",
      {
        protocolVersion: params.protocolVersion ?? MCP_PROTOCOL_VERSION,
        clientInfo: params.clientInfo ?? { name: "@svlang/sdk", version: SDK_VERSION },
        capabilities: params.capabilities ?? {},
      },
      { timeoutMs: params.timeoutMs, signal: params.signal },
    );
    if (params.sendInitializedNotification !== false) {
      this.notify("notifications/initialized", {});
    }
    return result;
  }

  /**
   * Send a lightweight MCP `ping` heartbeat.
   *
   * @param {{ timeoutMs?: number, signal?: AbortSignal }} [options]
   */
  async ping(options = {}) {
    return this.request("ping", undefined, options);
  }

  /**
   * List all registered MCP tools in deterministic sorted name order.
   *
   * @param {{ timeoutMs?: number, signal?: AbortSignal }} [options]
   */
  async listTools(options = {}) {
    const res = await this.request("tools/list", {}, options);
    return Array.isArray(res?.tools) ? res.tools : [];
  }

  /**
   * Invoke an MCP tool via `tools/call`.
   *
   * Throws `McpRpcError` on JSON-RPC protocol/schema errors (e.g. `-32602`) and
   * throws `McpToolError` when `isError === true` unless `options.throwOnError === false`.
   *
   * @param {string} name
   * @param {Record<string, unknown>} [args]
   * @param {{
   *   timeoutMs?: number,
   *   signal?: AbortSignal,
   *   task?: { ttl?: number, pollInterval?: number },
   *   throwOnError?: boolean,
   * }} [options]
   */
  async callTool(name, args = {}, options = {}) {
    /** @type {Record<string, unknown>} */
    const params = {
      name,
      arguments: args ?? {},
    };
    if (options.task && typeof options.task === "object") {
      params.task = stripUndefined({
        ttl: options.task.ttl,
        pollInterval: options.task.pollInterval,
      });
    }
    const result = await this.request("tools/call", params, {
      timeoutMs: options.timeoutMs,
      signal: options.signal,
    });
    if (result?.isError === true && options.throwOnError !== false) {
      throw new McpToolError(name, result);
    }
    return result;
  }

  // ---------------------------------------------------------------------------
  // High-Level Workspace, Graph, Lint, Refactor & Plugin Helpers
  // ---------------------------------------------------------------------------

  /**
   * Open a new DB-free in-memory `AnalysisHost` workspace.
   *
   * @param {{ ttlMs?: number, ttl_ms?: number, arenaChunkBytes?: number, arena_chunk_bytes?: number, timeoutMs?: number, signal?: AbortSignal }} [options]
   */
  async openWorkspace(options = {}) {
    const args = stripUndefined({
      ttl_ms: options.ttl_ms ?? options.ttlMs,
      arena_chunk_bytes: options.arena_chunk_bytes ?? options.arenaChunkBytes,
    });
    const res = await this.callTool("workspace_open", args, {
      timeoutMs: options.timeoutMs,
      signal: options.signal,
    });
    return res.structuredContent;
  }

  /**
   * Insert or update an in-memory virtual source file (SV/SVH/V/UPF/SystemC `.sc.h`/etc.).
   *
   * @param {string} workspaceId
   * @param {string} filePath
   * @param {string} content
   * @param {"low" | "medium" | "high"} [durability]
   * @param {{ timeoutMs?: number, signal?: AbortSignal }} [options]
   */
  async setFile(workspaceId, filePath, content, durability = "low", options = {}) {
    const args = stripUndefined({
      workspace_id: workspaceId,
      path: filePath,
      content,
      durability,
    });
    const res = await this.callTool("workspace_set_file", args, {
      timeoutMs: options.timeoutMs,
      signal: options.signal,
    });
    return res.structuredContent;
  }

  /**
   * Remove a virtual file from an open workspace.
   *
   * @param {string} workspaceId
   * @param {string} filePath
   * @param {{ timeoutMs?: number, signal?: AbortSignal }} [options]
   */
  async removeFile(workspaceId, filePath, options = {}) {
    const res = await this.callTool(
      "workspace_remove_file",
      { workspace_id: workspaceId, path: filePath },
      { timeoutMs: options.timeoutMs, signal: options.signal },
    );
    return res.structuredContent;
  }

  /**
   * Inspect workspace revision, virtual files, durability watermarks, and Salsa query stats.
   *
   * @param {string} workspaceId
   * @param {{ budgetBytes?: number, budget_bytes?: number, timeoutMs?: number, signal?: AbortSignal }} [options]
   */
  async workspaceStatus(workspaceId, options = {}) {
    const args = stripUndefined({
      workspace_id: workspaceId,
      budget_bytes: options.budget_bytes ?? options.budgetBytes,
    });
    const res = await this.callTool("workspace_status", args, {
      timeoutMs: options.timeoutMs,
      signal: options.signal,
    });
    return res.structuredContent;
  }

  /**
   * Close an open workspace and release cached DesignGraphs and pending refactor previews.
   *
   * @param {string} workspaceId
   * @param {{ timeoutMs?: number, signal?: AbortSignal }} [options]
   */
  async closeWorkspace(workspaceId, options = {}) {
    const res = await this.callTool(
      "workspace_close",
      { workspace_id: workspaceId },
      { timeoutMs: options.timeoutMs, signal: options.signal },
    );
    return res.structuredContent;
  }

  /**
   * Build and cache an immutable multi-domain `DesignGraph` from the workspace snapshot.
   *
   * Supports both `buildGraph(workspaceId, topModule, opts)` and `buildGraph(workspaceId, opts)`.
   *
   * @param {string} workspaceId
   * @param {string | { topModule?: string, top_module?: string, runPasses?: boolean, run_passes?: boolean, task?: { ttl?: number, pollInterval?: number }, timeoutMs?: number, signal?: AbortSignal }} [topModuleOrOptions]
   * @param {{ runPasses?: boolean, run_passes?: boolean, task?: { ttl?: number, pollInterval?: number }, timeoutMs?: number, signal?: AbortSignal }} [options]
   */
  async buildGraph(workspaceId, topModuleOrOptions, options = {}) {
    /** @type {Record<string, any>} */
    let opts = options ?? {};
    /** @type {string | undefined} */
    let topModule;
    if (typeof topModuleOrOptions === "string") {
      topModule = topModuleOrOptions;
    } else if (topModuleOrOptions && typeof topModuleOrOptions === "object") {
      opts = { ...topModuleOrOptions, ...options };
      topModule = opts.top_module ?? opts.topModule;
    }

    const args = stripUndefined({
      workspace_id: workspaceId,
      top_module: topModule && topModule.length > 0 ? topModule : undefined,
      run_passes: opts.run_passes ?? opts.runPasses,
    });
    const res = await this.callTool("design_build_graph", args, {
      task: opts.task,
      timeoutMs: opts.timeoutMs,
      signal: opts.signal,
    });
    if (res.task) {
      return { ...res.structuredContent, task: res.task };
    }
    return res.structuredContent;
  }

  /**
   * Paginated, byte-budgeted entity listing from a cached `DesignGraph`.
   *
   * Supports both `listEntities(workspaceId, graphId, opts)` and `listEntities(graphId, opts)`.
   *
   * @param {string} workspaceIdOrGraphId
   * @param {string | { cursor?: number, limit?: number, kind?: string, pathGlob?: string, path_glob?: string, budgetBytes?: number, budget_bytes?: number, timeoutMs?: number, signal?: AbortSignal }} [graphIdOrOpts]
   * @param {{ cursor?: number, limit?: number, kind?: string, pathGlob?: string, path_glob?: string, budgetBytes?: number, budget_bytes?: number, timeoutMs?: number, signal?: AbortSignal }} [opts]
   */
  async listEntities(workspaceIdOrGraphId, graphIdOrOpts, opts) {
    /** @type {string} */
    let graphId;
    /** @type {Record<string, any>} */
    let options;
    if (typeof graphIdOrOpts === "string") {
      graphId = graphIdOrOpts;
      options = opts ?? {};
    } else {
      graphId = workspaceIdOrGraphId;
      options = graphIdOrOpts ?? {};
    }

    const args = stripUndefined({
      graph_id: graphId,
      cursor: options.cursor,
      limit: options.limit,
      kind: options.kind,
      path_glob: options.path_glob ?? options.pathGlob,
      budget_bytes: options.budget_bytes ?? options.budgetBytes,
    });
    const res = await this.callTool("design_entities", args, {
      timeoutMs: options.timeoutMs,
      signal: options.signal,
    });
    return res.structuredContent;
  }

  /**
   * Compute a bounded BFS fanin cone for an `entity_id` or hierarchical `path`.
   *
   * @param {string} graphId
   * @param {string | number | { entityId?: number, entity_id?: number, path?: string, maxDepth?: number, max_depth?: number, maxNodes?: number, max_nodes?: number, budgetBytes?: number, budget_bytes?: number, timeoutMs?: number, signal?: AbortSignal }} target
   * @param {{ maxDepth?: number, max_depth?: number, maxNodes?: number, max_nodes?: number, budgetBytes?: number, budget_bytes?: number, timeoutMs?: number, signal?: AbortSignal }} [opts]
   */
  async faninCone(graphId, target, opts = {}) {
    const { args, callOpts } = buildConeArgs(graphId, target, opts);
    const res = await this.callTool("design_fanin_cone", args, callOpts);
    return res.structuredContent;
  }

  /**
   * Compute a bounded BFS fanout cone for an `entity_id` or hierarchical `path`.
   *
   * @param {string} graphId
   * @param {string | number | { entityId?: number, entity_id?: number, path?: string, maxDepth?: number, max_depth?: number, maxNodes?: number, max_nodes?: number, budgetBytes?: number, budget_bytes?: number, timeoutMs?: number, signal?: AbortSignal }} target
   * @param {{ maxDepth?: number, max_depth?: number, maxNodes?: number, max_nodes?: number, budgetBytes?: number, budget_bytes?: number, timeoutMs?: number, signal?: AbortSignal }} [opts]
   */
  async fanoutCone(graphId, target, opts = {}) {
    const { args, callOpts } = buildConeArgs(graphId, target, opts);
    const res = await this.callTool("design_fanout_cone", args, callOpts);
    return res.structuredContent;
  }

  /**
   * Explain OpenUSD-style layered overlay provenance for `(entity_id | path, schema, property)`.
   *
   * Supports both `explainOverlay(graphId, target, schema, property, opts)` and
   * `explainOverlay(graphId, { path?, entityId?, schema, property, timeoutMs?, signal? })`.
   *
   * @param {string} graphId
   * @param {string | number | { path?: string, entityId?: number, entity_id?: number, schema: string, property: string, timeoutMs?: number, signal?: AbortSignal }} targetOrOpts
   * @param {string} [schema]
   * @param {string} [property]
   * @param {{ timeoutMs?: number, signal?: AbortSignal }} [opts]
   */
  async explainOverlay(graphId, targetOrOpts, schema, property, opts = {}) {
    /** @type {Record<string, unknown>} */
    const args = { graph_id: graphId };
    let timeoutMs = opts?.timeoutMs;
    let signal = opts?.signal;

    if (typeof targetOrOpts === "string") {
      args.path = targetOrOpts;
      args.schema = schema;
      args.property = property;
    } else if (typeof targetOrOpts === "number") {
      args.entity_id = targetOrOpts;
      args.schema = schema;
      args.property = property;
    } else if (targetOrOpts && typeof targetOrOpts === "object") {
      const entityId = targetOrOpts.entity_id ?? targetOrOpts.entityId;
      if (entityId !== undefined) args.entity_id = entityId;
      if (targetOrOpts.path !== undefined) args.path = targetOrOpts.path;
      args.schema = targetOrOpts.schema;
      args.property = targetOrOpts.property;
      timeoutMs = targetOrOpts.timeoutMs ?? timeoutMs;
      signal = targetOrOpts.signal ?? signal;
    }

    const res = await this.callTool("overlay_explain", stripUndefined(args), { timeoutMs, signal });
    return res.structuredContent;
  }

  /**
   * List UPF cross-power-domain `drives` edges and isolation coverage.
   *
   * @param {string} graphId
   * @param {{ onlyUnisolated?: boolean, only_unisolated?: boolean, budgetBytes?: number, budget_bytes?: number, timeoutMs?: number, signal?: AbortSignal }} [opts]
   */
  async powerCrossings(graphId, opts = {}) {
    const args = stripUndefined({
      graph_id: graphId,
      only_unisolated: opts.only_unisolated ?? opts.onlyUnisolated,
      budget_bytes: opts.budget_bytes ?? opts.budgetBytes,
    });
    const res = await this.callTool("power_crossings", args, {
      timeoutMs: opts.timeoutMs,
      signal: opts.signal,
    });
    return res.structuredContent;
  }

  /**
   * Run the pure-C++23 `sv::lint` static linter on a virtual workspace file.
   *
   * @param {string} workspaceId
   * @param {string} filePath
   * @param {{ select?: string[], ignore?: string[], respectWaivers?: boolean, respect_waivers?: boolean, budgetBytes?: number, budget_bytes?: number, timeoutMs?: number, signal?: AbortSignal }} [opts]
   */
  async lintFile(workspaceId, filePath, opts = {}) {
    const args = stripUndefined({
      workspace_id: workspaceId,
      path: filePath,
      select: opts.select,
      ignore: opts.ignore,
      respect_waivers: opts.respect_waivers ?? opts.respectWaivers,
      budget_bytes: opts.budget_bytes ?? opts.budgetBytes,
    });
    const res = await this.callTool("lint_file", args, {
      timeoutMs: opts.timeoutMs,
      signal: opts.signal,
    });
    return res.structuredContent;
  }

  /**
   * Phase 1 of two-phase transactional refactoring: dry-run `AtomicChange` preview over an
   * immutable `AnalysisSnapshot` (never mutates the workspace).
   *
   * @param {string} workspaceId
   * @param {{
   *   title?: string,
   *   edits?: Array<{
   *     path: string,
   *     byte_offset?: number,
   *     byteOffset?: number,
   *     byte_length?: number,
   *     byteLength?: number,
   *     replacement: string,
   *     safety?: "safe" | "unsafe" | "display_only",
   *     rule_id?: string,
   *     ruleId?: string,
   *     rationale?: string,
   *   }>,
   *   fromLintFile?: string,
   *   from_lint_file?: string,
   *   select?: string[],
   *   onlyRules?: string[],
   *   only_rules?: string[],
   *   allowUnsafe?: boolean,
   *   allow_unsafe?: boolean,
   *   rejectMacroDrops?: boolean,
   *   reject_macro_drops?: boolean,
   *   verifyParse?: boolean,
   *   verify_parse?: boolean,
   *   atomicAllOrNothing?: boolean,
   *   atomic_all_or_nothing?: boolean,
   *   budgetBytes?: number,
   *   budget_bytes?: number,
   *   timeoutMs?: number,
   *   signal?: AbortSignal,
   * }} opts
   */
  async refactorPreview(workspaceId, opts = {}) {
    const normalizedEdits = Array.isArray(opts.edits)
      ? opts.edits.map((e) =>
          stripUndefined({
            path: e.path,
            byte_offset: e.byte_offset ?? e.byteOffset,
            byte_length: e.byte_length ?? e.byteLength,
            replacement: e.replacement,
            safety: e.safety,
            rule_id: e.rule_id ?? e.ruleId,
            rationale: e.rationale,
          }),
        )
      : undefined;

    const args = stripUndefined({
      workspace_id: workspaceId,
      title: opts.title,
      edits: normalizedEdits,
      from_lint_file: opts.from_lint_file ?? opts.fromLintFile,
      select: opts.select,
      only_rules: opts.only_rules ?? opts.onlyRules,
      allow_unsafe: opts.allow_unsafe ?? opts.allowUnsafe,
      reject_macro_drops: opts.reject_macro_drops ?? opts.rejectMacroDrops,
      verify_parse: opts.verify_parse ?? opts.verifyParse,
      atomic_all_or_nothing: opts.atomic_all_or_nothing ?? opts.atomicAllOrNothing,
      budget_bytes: opts.budget_bytes ?? opts.budgetBytes,
    });
    const res = await this.callTool("refactor_preview", args, {
      timeoutMs: opts.timeoutMs,
      signal: opts.signal,
    });
    return res.structuredContent;
  }

  /**
   * Ergonomic alias for `refactorPreview(workspaceId, opts)`.
   *
   * @param {string} workspaceId
   * @param {Parameters<McpClient["refactorPreview"]>[1]} [opts]
   */
  previewRefactor(workspaceId, opts = {}) {
    return this.refactorPreview(workspaceId, opts);
  }

  /**
   * Phase 2 of two-phase transactional refactoring: commit a validated `change_id` atomically.
   *
   * @param {string} workspaceId
   * @param {string} changeId
   * @param {{ timeoutMs?: number, signal?: AbortSignal }} [opts]
   */
  async refactorApply(workspaceId, changeId, opts = {}) {
    const res = await this.callTool(
      "refactor_apply",
      { workspace_id: workspaceId, change_id: changeId },
      { timeoutMs: opts.timeoutMs, signal: opts.signal },
    );
    return res.structuredContent;
  }

  /**
   * Ergonomic alias for `refactorApply(workspaceId, changeId, opts)`.
   *
   * @param {string} workspaceId
   * @param {string} changeId
   * @param {{ timeoutMs?: number, signal?: AbortSignal }} [opts]
   */
  applyRefactor(workspaceId, changeId, opts = {}) {
    return this.refactorApply(workspaceId, changeId, opts);
  }

  /**
   * List all registered 6-SPI plugins in deterministic sorted id order.
   *
   * @param {"frontend" | "overlay_schema" | "pass" | "backend" | "sidecar" | "projection" | { capability?: "frontend" | "overlay_schema" | "pass" | "backend" | "sidecar" | "projection", timeoutMs?: number, signal?: AbortSignal }} [capabilityOrOptions]
   */
  async listPlugins(capabilityOrOptions) {
    /** @type {string | undefined} */
    let capability;
    /** @type {number | undefined} */
    let timeoutMs;
    /** @type {AbortSignal | undefined} */
    let signal;
    if (typeof capabilityOrOptions === "string") {
      capability = capabilityOrOptions;
    } else if (capabilityOrOptions && typeof capabilityOrOptions === "object") {
      capability = capabilityOrOptions.capability;
      timeoutMs = capabilityOrOptions.timeoutMs;
      signal = capabilityOrOptions.signal;
    }
    const args = stripUndefined({ capability });
    const res = await this.callTool("plugins_list", args, { timeoutMs, signal });
    return res.structuredContent;
  }

  // ---------------------------------------------------------------------------
  // 2026-07-28 MCP Tasks (`io.modelcontextprotocol/tasks`)
  // ---------------------------------------------------------------------------

  /**
   * Fetch durable status and result of a 2026-07-28 MCP Task (`tasks/get`).
   *
   * @param {string} taskId
   * @param {{ timeoutMs?: number, signal?: AbortSignal }} [options]
   */
  async getTask(taskId, options = {}) {
    return this.request("tasks/get", { taskId }, options);
  }

  /**
   * Cancel a 2026-07-28 MCP Task (`tasks/cancel`).
   *
   * @param {string} taskId
   * @param {string} [reason]
   * @param {{ timeoutMs?: number, signal?: AbortSignal }} [options]
   */
  async cancelTask(taskId, reason, options = {}) {
    return this.request("tasks/cancel", stripUndefined({ taskId, reason }), options);
  }

  /**
   * List all tracked 2026-07-28 MCP Tasks (`tasks/list`).
   *
   * @param {{ timeoutMs?: number, signal?: AbortSignal }} [options]
   */
  async listTasks(options = {}) {
    const res = await this.request("tasks/list", {}, options);
    return Array.isArray(res?.tasks) ? res.tasks : [];
  }

  /**
   * Send a fire-and-forget `notifications/cancelled` JSON-RPC notification.
   *
   * @param {string | number | { taskId?: string, requestId?: string | number, reason?: string }} taskOrRequestId
   * @param {string} [reason]
   */
  sendCancelled(taskOrRequestId, reason) {
    /** @type {Record<string, unknown>} */
    let params;
    if (taskOrRequestId && typeof taskOrRequestId === "object") {
      params = stripUndefined({
        taskId: taskOrRequestId.taskId,
        requestId: taskOrRequestId.requestId,
        reason: taskOrRequestId.reason ?? reason,
      });
    } else if (typeof taskOrRequestId === "string" && taskOrRequestId.startsWith("task-")) {
      params = stripUndefined({ taskId: taskOrRequestId, reason });
    } else {
      params = stripUndefined({ requestId: taskOrRequestId, reason });
    }
    this.notify("notifications/cancelled", params);
  }

  // ---------------------------------------------------------------------------
  // Lifecycle Cleanup & Explicit Resource Management (`await using`)
  // ---------------------------------------------------------------------------

  /**
   * Gracefully shut down the `svlang-cpp mcp` child process and release resources.
   *
   * @returns {Promise<void>}
   */
  close() {
    if (this.#closingPromise) {
      return this.#closingPromise;
    }
    this.#closed = true;
    this.#failAllPending(new McpRpcError(-32000, "McpClient closed"));

    const proc = this.#proc;
    this.#proc = null;

    if (this.#rl) {
      this.#rl.close();
      this.#rl = null;
    }

    if (!proc || proc.exitCode !== null || proc.signalCode !== null) {
      this.#closingPromise = Promise.resolve();
      return this.#closingPromise;
    }

    this.#closingPromise = new Promise((resolve) => {
      let settled = false;
      const done = () => {
        if (!settled) {
          settled = true;
          clearTimeout(killTimer);
          resolve();
        }
      };

      proc.once("exit", done);
      proc.once("close", done);

      try {
        proc.stdin.end();
      } catch {
        // Ignore already-closed stdin.
      }

      const killTimer = setTimeout(() => {
        if (proc.exitCode === null && proc.signalCode === null) {
          try {
            proc.kill("SIGTERM");
          } catch {
            // Process already gone.
          }
          setTimeout(() => {
            if (proc.exitCode === null && proc.signalCode === null) {
              try {
                proc.kill("SIGKILL");
              } catch {
                // Process already gone.
              }
            }
            done();
          }, 500).unref();
        } else {
          done();
        }
      }, CLOSE_GRACE_MS);
      killTimer.unref();
    });

    return this.#closingPromise;
  }

  /** @returns {Promise<void>} */
  async [Symbol.asyncDispose]() {
    await this.close();
  }
}

/** Ergonomic alias for `McpClient`. */
export const SvlangMcpClient = McpClient;
