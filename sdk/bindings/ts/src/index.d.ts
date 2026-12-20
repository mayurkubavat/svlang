/** Supported MCP protocol revision negotiated with `svlang-cpp mcp`. */
export declare const MCP_PROTOCOL_VERSION: "2026-07-28";
/** Semantic version string of the `@svlang/sdk` TypeScript package. */
export declare const SDK_VERSION: string;

// =============================================================================
// MCP Client Types (svlang-cpp mcp — MCP 2026-07-28)
// =============================================================================

/** Incremental cache durability tier assigned to a virtual source file. */
export type Durability = "low" | "medium" | "high";
/** Safety classification controlling whether an edit may be auto-applied. */
export type FixSafety = "safe" | "unsafe" | "display_only";
/** Diagnostic severity reported for a lint finding. */
export type LintSeverity = "info" | "warning" | "error";
/** Capability advertised by a registered microkernel plugin. */
export type PluginCapability =
  | "frontend"
  | "overlay_schema"
  | "pass"
  | "backend"
  | "sidecar"
  | "projection";

/** Lifecycle state of a long-running asynchronous MCP task. */
export type McpTaskStatus =
  | "working"
  | "input_required"
  | "completed"
  | "failed"
  | "cancelled";

/** Common per-request timeout and cancellation options. */
export interface McpRequestOptions {
  /** Maximum milliseconds to wait before rejecting with a timeout error. */
  timeoutMs?: number;
  /** Cooperative cancellation signal; emits `notifications/cancelled`. */
  signal?: AbortSignal;
}

/** Asynchronous task scheduling hints passed to `tools/call`. */
export interface McpTaskRequestOptions {
  /** Task retention time-to-live in milliseconds. */
  ttl?: number;
  /** Suggested polling interval in milliseconds. */
  pollInterval?: number;
}

/** Options controlling an MCP `tools/call` invocation. */
export interface McpToolCallOptions extends McpRequestOptions {
  /** Optional asynchronous task parameters for long-running tools. */
  task?: McpTaskRequestOptions;
  /** When `false`, return `isError: true` payloads instead of throwing. */
  throwOnError?: boolean;
}

/** Configuration options for spawning a `svlang-cpp mcp` child process. */
export interface McpClientOptions {
  /** Explicit path to the `svlang-cpp` executable. */
  binPath?: string;
  /** CLI arguments passed to `svlang-cpp` (defaults to `["mcp"]`). */
  args?: string[];
  /** Working directory for the spawned MCP server process. */
  cwd?: string;
  /** Environment variables passed to the spawned MCP server process. */
  env?: Record<string, string | undefined>;
  /** Default request timeout in milliseconds (defaults to `30000`). */
  defaultTimeoutMs?: number;
}

/** Options passed to {@link McpClient.connect} to spawn and initialize a session. */
export interface McpConnectOptions extends McpClientOptions {
  /** MCP protocol version string to advertise during `initialize`. */
  protocolVersion?: string;
  /** Client identity metadata sent in the `initialize` request. */
  clientInfo?: { name: string; version: string };
}

/** Parameters for the MCP `initialize` JSON-RPC handshake. */
export interface McpInitializeParams extends McpRequestOptions {
  /** MCP protocol version requested by the client. */
  protocolVersion?: string;
  /** Client name and version metadata. */
  clientInfo?: { name: string; version: string };
  /** Client capability declarations. */
  capabilities?: Record<string, unknown>;
  /** Whether to automatically send `notifications/initialized` (default `true`). */
  sendInitializedNotification?: boolean;
}

/** Server response returned by the MCP `initialize` handshake. */
export interface McpInitializeResult {
  /** Negotiated MCP protocol version. */
  protocolVersion: string;
  /** Server name and version metadata. */
  serverInfo: {
    name: string;
    version: string;
  };
  /** Capabilities advertised by the MCP server. */
  capabilities: {
    tools?: Record<string, unknown>;
    experimental?: {
      "io.modelcontextprotocol/tasks"?: Record<string, unknown>;
      [key: string]: unknown;
    };
    [key: string]: unknown;
  };
}

/** Tool descriptor returned by `tools/list`. */
export interface McpToolSpec {
  /** Unique MCP tool name. */
  name: string;
  /** Human-readable description of the tool. */
  description: string;
  /** JSON Schema describing accepted tool arguments. */
  inputSchema: Record<string, unknown>;
  /** Optional JSON Schema describing structured output. */
  outputSchema?: Record<string, unknown>;
  /** Optional behavioral hints such as `readOnlyHint`. */
  annotations?: {
    readOnlyHint?: boolean;
    [key: string]: unknown;
  };
}

/** Content item included in an MCP tool response. */
export interface McpContentBlock {
  /** Content block discriminator (for example `"text"`). */
  type: "text" | string;
  /** Text payload when `type === "text"`. */
  text?: string;
}

/** Progress and completion record for an asynchronous MCP task. */
export interface McpTaskRecord<TResult = unknown> {
  /** Unique server-assigned task identifier. */
  taskId: string;
  /** Name of the MCP tool executing this task. */
  toolName: string;
  /** Current lifecycle status of the task. */
  status: McpTaskStatus;
  /** Completion percentage in `[0, 100]`. */
  progressPercent: number;
  /** Human-readable status summary. */
  statusMessage: string;
  /** Retention time-to-live in milliseconds. */
  ttl: number;
  /** Suggested poll interval in milliseconds. */
  pollInterval: number;
  /** Monotonic creation sequence number. */
  createdSeq: number;
  /** Monotonic last-update sequence number. */
  updatedSeq: number;
  /** Completed tool payload when `status === "completed"`, else `null`. */
  result: TResult | null;
  /** Failure message when `status === "failed"`, else `null`. */
  error: string | null;
}

/** Envelope returned by {@link McpClient.callTool}. */
export interface McpToolCallResult<T = unknown> {
  /** `true` when tool execution failed at the domain layer. */
  isError: boolean;
  /** Unstructured display content blocks. */
  content: McpContentBlock[];
  /** Typed structured JSON payload returned by the tool. */
  structuredContent: T;
  /** Optional task record when invoked asynchronously. */
  task?: McpTaskRecord<T>;
  /** Optional task identifier shorthand. */
  taskId?: string;
}

/** Options for opening an in-memory incremental workspace. */
export interface WorkspaceOpenOptions extends McpRequestOptions {
  /** Idle workspace time-to-live in milliseconds (camelCase alias). */
  ttlMs?: number;
  /** Idle workspace time-to-live in milliseconds (snake_case wire key). */
  ttl_ms?: number;
  /** Arena allocator chunk size in bytes (camelCase alias). */
  arenaChunkBytes?: number;
  /** Arena allocator chunk size in bytes (snake_case wire key). */
  arena_chunk_bytes?: number;
}

/** Result returned by `workspace_open`. */
export interface WorkspaceOpenResult {
  /** Server-assigned opaque workspace identifier. */
  workspace_id: string;
  /** Initial VFS revision number. */
  revision: number;
  /** Active idle time-to-live in milliseconds. */
  ttl_ms: number;
}

/** Result returned by `workspace_set_file`. */
export interface WorkspaceSetFileResult {
  /** Target workspace identifier. */
  workspace_id: string;
  /** Virtual file path updated in the workspace. */
  path: string;
  /** New monotonically increasing workspace revision. */
  revision: number;
  /** Durability tier stored for this file. */
  durability: Durability;
  /** UTF-8 byte length stored. */
  bytes: number;
}

/** Result returned by `workspace_remove_file`. */
export interface WorkspaceRemoveFileResult {
  /** Target workspace identifier. */
  workspace_id: string;
  /** Virtual file path removed. */
  path: string;
  /** Whether the file existed prior to removal. */
  removed: boolean;
  /** Workspace revision after the operation. */
  revision: number;
}

/** Options for querying incremental workspace status. */
export interface WorkspaceStatusOptions extends McpRequestOptions {
  /** Maximum response byte budget (camelCase alias). */
  budgetBytes?: number;
  /** Maximum response byte budget (snake_case wire key). */
  budget_bytes?: number;
}

/** Incremental query cache counters for a workspace. */
export interface WorkspaceQueryStats {
  /** Total incremental queries executed. */
  total_queries: number;
  /** Queries satisfied directly from cache. */
  cache_hits: number;
  /** Queries stopped early via unchanged fingerprints. */
  early_cutoffs: number;
  /** Queries recomputed due to dirty dependencies. */
  recomputations: number;
  /** Queries cancelled by superseding writes. */
  cancelled_queries: number;
  /** Number of committed workspace revisions. */
  revisions_committed: number;
  /** Current number of cached query entries. */
  cache_size: number;
}

/** Snapshot of workspace files, revision, and cache statistics. */
export interface WorkspaceStatusResult {
  /** Workspace identifier. */
  workspace_id: string;
  /** Current workspace revision. */
  revision: number;
  /** Total number of virtual files in the workspace. */
  file_count: number;
  /** Listed virtual file paths (bounded by byte budget). */
  files: string[];
  /** `true` if `files` was truncated to fit `budget_bytes`. */
  truncated: boolean;
  /** Revision watermarks at which each durability tier last changed. */
  durability_changed_at: {
    low: number;
    medium: number;
    high: number;
  };
  /** Incremental query cache statistics. */
  query_stats: WorkspaceQueryStats;
}

/** Result returned by `workspace_close`. */
export interface WorkspaceCloseResult {
  /** Closed workspace identifier. */
  workspace_id: string;
  /** `true` if the workspace was open and released. */
  closed: boolean;
}

/** Options for elaborating a workspace snapshot into a multi-domain graph. */
export interface BuildGraphOptions extends McpRequestOptions {
  /** Optional top-level module name (camelCase alias). */
  topModule?: string;
  /** Optional top-level module name (snake_case wire key). */
  top_module?: string;
  /** Whether to execute registered graph passes (camelCase alias). */
  runPasses?: boolean;
  /** Whether to execute registered graph passes (snake_case wire key). */
  run_passes?: boolean;
  /** Optional async task options for large elaborations. */
  task?: McpTaskRequestOptions;
}

/** Summary metadata returned by `design_build_graph`. */
export interface BuildGraphResult {
  /** Server-assigned cached graph identifier. */
  graph_id: string;
  /** Owning workspace identifier. */
  workspace_id: string;
  /** Workspace revision from which this graph was built. */
  revision: number;
  /** Total elaborated entities across all domains. */
  entity_count: number;
  /** Total structural and cross-domain edges. */
  edge_count: number;
  /** Number of detected power domain crossings. */
  power_crossing_count: number;
  /** Number of applied overlay layers. */
  layer_count: number;
  /** Number of source files processed. */
  files_processed: number;
  /** Optional task record when invoked asynchronously. */
  task?: McpTaskRecord<BuildGraphResult>;
}

/** Pagination and filtering options for `design_entities`. */
export interface ListEntitiesOptions extends McpRequestOptions {
  /** Starting entity cursor offset. */
  cursor?: number;
  /** Maximum number of entities per page. */
  limit?: number;
  /** Filter by entity kind (for example `"signal"` or `"module"`). */
  kind?: string;
  /** Glob pattern restricting entity hierarchical paths (camelCase alias). */
  pathGlob?: string;
  /** Glob pattern restricting entity hierarchical paths (snake_case wire key). */
  path_glob?: string;
  /** Maximum response byte budget (camelCase alias). */
  budgetBytes?: number;
  /** Maximum response byte budget (snake_case wire key). */
  budget_bytes?: number;
}

/** Single node in a multi-domain elaborated design graph. */
export interface DesignEntity {
  /** Numeric entity identifier within the graph. */
  id: number;
  /** Parent entity ID, or `null` for root entities. */
  parent: number | null;
  /** Structural kind string (module, instance, port, signal, register, etc.). */
  kind: string;
  /** Local identifier name. */
  name: string;
  /** Canonical hierarchical path. */
  path: string;
  /** Packed bit width (`0` for non-bit-vector entities). */
  width: number;
  /** Whether the underlying packed type is signed. */
  is_signed: boolean;
  /** Originating domain tag (`sv`, `upf`, `rdl`, `systemc`, etc.). */
  domain: string;
}

/** Paginated response returned by `design_entities`. */
export interface ListEntitiesResult {
  /** Source graph identifier. */
  graph_id: string;
  /** Total entities in the graph before filtering. */
  total: number;
  /** Number of entities matching filter criteria. */
  matched: number;
  /** Starting cursor offset of this page. */
  cursor: number;
  /** Cursor for the next page, or `null` when complete. */
  next_cursor: number | null;
  /** `true` if results were bounded by byte budget or page limit. */
  truncated: boolean;
  /** Entities in the current page. */
  entities: DesignEntity[];
}

/** Traversal bounds for structural fanin and fanout cone queries. */
export interface ConeQueryOptions extends McpRequestOptions {
  /** Maximum BFS depth (camelCase alias). */
  maxDepth?: number;
  /** Maximum BFS depth (snake_case wire key). */
  max_depth?: number;
  /** Maximum nodes returned (camelCase alias). */
  maxNodes?: number;
  /** Maximum nodes returned (snake_case wire key). */
  max_nodes?: number;
  /** Maximum response byte budget (camelCase alias). */
  budgetBytes?: number;
  /** Maximum response byte budget (snake_case wire key). */
  budget_bytes?: number;
}

/** Object form identifying the root entity and bounds for a cone query. */
export interface ConeTargetOptions extends ConeQueryOptions {
  /** Target entity ID (camelCase alias). */
  entityId?: number;
  /** Target entity ID (snake_case wire key). */
  entity_id?: number;
  /** Target hierarchical path. */
  path?: string;
}

/** Node entry within a returned fanin or fanout cone slice. */
export interface ConeNode {
  /** Numeric entity identifier. */
  id: number;
  /** Entity kind string. */
  kind: string;
  /** Canonical hierarchical path. */
  path: string;
  /** Originating domain tag. */
  domain: string;
}

/** Directed edge within a returned fanin or fanout cone slice. */
export interface ConeEdge {
  /** Source entity ID. */
  src: number;
  /** Destination entity ID. */
  dst: number;
  /** Edge relationship kind. */
  kind: string;
}

/** Result returned by `design_fanin_cone` and `design_fanout_cone`. */
export interface ConeSliceResult {
  /** Numeric ID of the cone root entity. */
  root: number;
  /** Canonical hierarchical path of the cone root entity. */
  root_path: string;
  /** Visited nodes in the cone slice. */
  nodes: ConeNode[];
  /** Directed edges connecting visited nodes. */
  edges: ConeEdge[];
  /** `true` if traversal stopped early due to depth, node, or byte bounds. */
  truncated: boolean;
}

/** Options for explaining overlay provenance on an entity property. */
export interface ExplainOverlayOptions extends McpRequestOptions {
  /** Target entity ID (camelCase alias). */
  entityId?: number;
  /** Target entity ID (snake_case wire key). */
  entity_id?: number;
  /** Target hierarchical path. */
  path?: string;
  /** Overlay schema identifier. */
  schema: string;
  /** Property name within `schema`. */
  property: string;
}

/** Source location recorded for an overlay opinion. */
export interface OverlaySourceLoc {
  /** Internal file table index. */
  file: number;
  /** 1-based line number. */
  line: number;
  /** 1-based column number. */
  column: number;
}

/** Single layered opinion contributing to an overlay property value. */
export interface OverlayOpinion {
  /** Numeric overlay layer identifier. */
  layer_id: number;
  /** Human-readable overlay layer name. */
  layer_name: string;
  /** Precedence tier name. */
  precedence: string;
  /** Typed property value attached by this layer. */
  value: boolean | number | string | string[] | null;
  /** Originating source location of the opinion. */
  source_loc: OverlaySourceLoc;
  /** Optional diagnostic or provenance note. */
  note: string;
}

/** Provenance resolution result returned by `design_explain_overlay`. */
export interface OverlayExplanationResult {
  /** Target entity numeric ID. */
  entity: number;
  /** Overlay schema identifier. */
  schema: string;
  /** Overlay property name. */
  property: string;
  /** Highest-precedence winning opinion, or `null` if unset. */
  winner: OverlayOpinion | null;
  /** Lower-precedence opinions shadowed by `winner`. */
  shadowed: OverlayOpinion[];
}

/** Alias for {@link BuildGraphResult}. */
export type DesignGraph = BuildGraphResult;
/** Alias for {@link OverlayExplanationResult}. */
export type OverlayExplanation = OverlayExplanationResult;
/** Alias for {@link RefactorPreviewResult}. */
export type AtomicChangePreview = RefactorPreviewResult;

/** Options for querying UPF power domain crossings. */
export interface PowerCrossingsOptions extends McpRequestOptions {
  /** Return only crossings lacking isolation (camelCase alias). */
  onlyUnisolated?: boolean;
  /** Return only crossings lacking isolation (snake_case wire key). */
  only_unisolated?: boolean;
  /** Maximum response byte budget (camelCase alias). */
  budgetBytes?: number;
  /** Maximum response byte budget (snake_case wire key). */
  budget_bytes?: number;
}

/** Single signal crossing between two power domains. */
export interface PowerCrossing {
  /** Driver entity ID. */
  src: number;
  /** Driver hierarchical path. */
  src_path: string;
  /** Receiver entity ID. */
  dst: number;
  /** Receiver hierarchical path. */
  dst_path: string;
  /** Source power domain name. */
  src_domain: string;
  /** Destination power domain name. */
  dst_domain: string;
  /** Whether a UPF isolation strategy covers this crossing. */
  has_isolation: boolean;
  /** Name of the matching isolation strategy, if any. */
  isolation_rule: string;
}

/** Result returned by `design_power_crossings`. */
export interface PowerCrossingsResult {
  /** Source graph identifier. */
  graph_id: string;
  /** Total crossings detected. */
  total: number;
  /** Count of crossings missing isolation. */
  unisolated_count: number;
  /** `true` if `crossings` was bounded by `budget_bytes`. */
  truncated: boolean;
  /** Detected power domain crossings. */
  crossings: PowerCrossing[];
}

/** Options for running static lint rules on a virtual file. */
export interface LintFileOptions extends McpRequestOptions {
  /** Explicit list of rule IDs or prefix wildcards to enable. */
  select?: string[];
  /** Explicit list of rule IDs or prefix wildcards to ignore. */
  ignore?: string[];
  /** Honor inline and project waivers (camelCase alias). */
  respectWaivers?: boolean;
  /** Honor inline and project waivers (snake_case wire key). */
  respect_waivers?: boolean;
  /** Maximum response byte budget (camelCase alias). */
  budgetBytes?: number;
  /** Maximum response byte budget (snake_case wire key). */
  budget_bytes?: number;
}

/** Single lint diagnostic emitted by `lint_file`. */
export interface LintFinding {
  /** Rule identifier (for example `"RTL-SYN-005"`). */
  rule_id: string;
  /** Diagnostic severity. */
  severity: LintSeverity;
  /** Virtual file path. */
  file: string;
  /** 1-based line number. */
  line: number;
  /** 1-based column number. */
  column: number;
  /** Byte/character span length. */
  length: number;
  /** Human-readable diagnostic text. */
  message: string;
  /** Whether an automated fix is available. */
  has_fix: boolean;
  /** Safety classification of the fix, or `"none"`. */
  fix_safety: FixSafety | "none";
}

/** Result returned by `lint_file`. */
export interface LintFileResult {
  /** Owning workspace identifier. */
  workspace_id: string;
  /** Linted virtual file path. */
  path: string;
  /** Workspace revision analyzed. */
  revision: number;
  /** Total reported findings. */
  total_findings: number;
  /** Number of error-severity findings. */
  error_count: number;
  /** Number of warning-severity findings. */
  warning_count: number;
  /** Number of suppressed/waived findings. */
  waived_count: number;
  /** `true` if `findings` was bounded by `budget_bytes`. */
  truncated: boolean;
  /** Reported findings for this file. */
  findings: LintFinding[];
}

/** Byte-range edit specification for an atomic refactor transaction. */
export interface RefactorEditInput {
  /** Target virtual file path. */
  path: string;
  /** Zero-based start byte offset (snake_case wire key). */
  byte_offset?: number;
  /** Zero-based start byte offset (camelCase alias). */
  byteOffset?: number;
  /** Byte length to replace (snake_case wire key). */
  byte_length?: number;
  /** Byte length to replace (camelCase alias). */
  byteLength?: number;
  /** Replacement UTF-8 source text. */
  replacement: string;
  /** Safety classification of this edit. */
  safety?: FixSafety;
  /** Attributing rule ID (snake_case wire key). */
  rule_id?: string;
  /** Attributing rule ID (camelCase alias). */
  ruleId?: string;
  /** Optional human-readable explanation for the edit. */
  rationale?: string;
}

/** Options for previewing an atomic multi-file refactor transaction. */
export interface RefactorPreviewOptions extends McpRequestOptions {
  /** Descriptive title for the refactor batch. */
  title?: string;
  /** Explicit byte-range edits to preview. */
  edits?: RefactorEditInput[];
  /** Auto-collect fixes from linting this virtual file (camelCase alias). */
  fromLintFile?: string;
  /** Auto-collect fixes from linting this virtual file (snake_case wire key). */
  from_lint_file?: string;
  /** Rules selected when building edits from `fromLintFile`. */
  select?: string[];
  /** Restrict collected fixes to these rule IDs (camelCase alias). */
  onlyRules?: string[];
  /** Restrict collected fixes to these rule IDs (snake_case wire key). */
  only_rules?: string[];
  /** Allow edits marked `"unsafe"` (camelCase alias). */
  allowUnsafe?: boolean;
  /** Allow edits marked `"unsafe"` (snake_case wire key). */
  allow_unsafe?: boolean;
  /** Reject edits that fall inside macro expansions (camelCase alias). */
  rejectMacroDrops?: boolean;
  /** Reject edits that fall inside macro expansions (snake_case wire key). */
  reject_macro_drops?: boolean;
  /** Re-parse edited files to reject syntax regressions (camelCase alias). */
  verifyParse?: boolean;
  /** Re-parse edited files to reject syntax regressions (snake_case wire key). */
  verify_parse?: boolean;
  /** Enforce all-or-nothing commit semantics (camelCase alias). */
  atomicAllOrNothing?: boolean;
  /** Enforce all-or-nothing commit semantics (snake_case wire key). */
  atomic_all_or_nothing?: boolean;
  /** Maximum response byte budget (camelCase alias). */
  budgetBytes?: number;
  /** Maximum response byte budget (snake_case wire key). */
  budget_bytes?: number;
}

/** Per-file diff and syntax verification status inside a refactor preview. */
export interface RefactorFilePreview {
  /** Virtual file path. */
  path: string;
  /** Number of edits applied to this file. */
  applied_edits: number;
  /** Whether the file parsed cleanly before edits. */
  syntax_valid_before: boolean;
  /** Whether the file parsed cleanly after edits. */
  syntax_valid_after: boolean;
  /** Unified diff for this file. */
  unified_diff: string;
}

/** Conflict preventing an edit from being applied cleanly. */
export interface RefactorEditConflict {
  /** Target virtual file path. */
  path: string;
  /** Human-readable conflict description. */
  reason: string;
  /** Start byte offset of the conflicting edit. */
  byte_offset: number;
  /** Byte length of the conflicting edit. */
  byte_length: number;
  /** Rule ID associated with the edit. */
  rule_id: string;
}

/** Result returned by `refactor_preview`. */
export interface RefactorPreviewResult {
  /** Opaque staged transaction ID for {@link McpClient.refactorApply}. */
  change_id: string;
  /** Owning workspace identifier. */
  workspace_id: string;
  /** Workspace revision against which the preview was computed. */
  base_revision: number;
  /** `true` if all edits succeeded without conflicts or syntax errors. */
  ok: boolean;
  /** Transaction title. */
  title: string;
  /** Per-file preview details. */
  files: RefactorFilePreview[];
  /** Conflicts blocking clean application. */
  conflicts: RefactorEditConflict[];
  /** Combined unified diff across all touched files. */
  combined_unified_diff: string;
  /** `true` if diffs were truncated to fit `budget_bytes`. */
  truncated: boolean;
}

/** Result returned by `refactor_apply`. */
export interface RefactorApplyResult {
  /** Applied transaction identifier. */
  change_id: string;
  /** Owning workspace identifier. */
  workspace_id: string;
  /** `true` when the transaction committed to the workspace. */
  applied: boolean;
  /** Workspace revision before commit. */
  previous_revision: number;
  /** Workspace revision after commit. */
  revision: number;
  /** Virtual file paths updated by this transaction. */
  files_modified: string[];
  /** Total number of byte-range edits committed. */
  total_edits_applied: number;
}

/** Options for filtering registered plugins returned by `plugins_list`. */
export interface ListPluginsOptions extends McpRequestOptions {
  /** Optional capability filter. */
  capability?: PluginCapability;
}

/** Manifest entry describing a built-in or C ABI plugin. */
export interface PluginDescriptor {
  /** Unique plugin identifier. */
  id: string;
  /** Display name. */
  name: string;
  /** Semantic version string. */
  version: string;
  /** Plugin SPI ABI version number. */
  abi_version: number;
  /** `true` for built-in plugins compiled into the SDK. */
  is_builtin: boolean;
  /** Capabilities advertised by the plugin. */
  capabilities: PluginCapability[];
  /** File extensions handled by the plugin. */
  extensions: string[];
  /** Overlay schemas registered by the plugin. */
  overlay_schemas: string[];
  /** MCP tools exposed by the plugin. */
  mcp_tools: string[];
}

/** Result returned by `plugins_list`. */
export interface PluginsListResult {
  /** Total number of matching plugins. */
  count: number;
  /** Registered plugin manifests. */
  plugins: PluginDescriptor[];
}

/** Parameters sent with an MCP `notifications/cancelled` notification. */
export interface CancelledNotificationParams {
  /** Optional asynchronous task ID to cancel. */
  taskId?: string;
  /** Optional JSON-RPC request ID to cancel. */
  requestId?: string | number;
  /** Optional human-readable cancellation reason. */
  reason?: string;
}

/** Error thrown on JSON-RPC 2.0 protocol, transport, timeout, or abort failures. */
export declare class McpRpcError extends Error {
  /** Numeric JSON-RPC or client transport error code. */
  readonly code: number;
  /** Error message returned by the server or transport layer. */
  readonly rpcMessage: string;
  /** Optional structured error payload. */
  readonly data: unknown;
  /** JSON-RPC method associated with the failure, if known. */
  readonly method: string | undefined;
  /** Correlated JSON-RPC request ID, if known. */
  readonly requestId: number | string | undefined;
  /** `true` if caused by client-side `AbortSignal` cancellation. */
  readonly aborted: boolean;
  /**
   * Construct a JSON-RPC or transport error.
   *
   * @param code - Numeric JSON-RPC error code.
   * @param rpcMessage - Human-readable error message.
   * @param meta - Optional correlation metadata and error cause.
   */
  constructor(
    code: number,
    rpcMessage: string,
    meta?: {
      data?: unknown;
      method?: string;
      requestId?: number | string;
      aborted?: boolean;
      cause?: unknown;
    },
  );
}

/** Error thrown when `tools/call` succeeds at JSON-RPC level but reports `isError: true`. */
export declare class McpToolError extends Error {
  /** Invoked MCP tool name. */
  readonly toolName: string;
  /** Domain error code extracted from `structuredContent`, or `"E_TOOL_ERROR"`. */
  readonly code: string;
  /** Raw `structuredContent` returned by the tool. */
  readonly structuredContent: unknown;
  /** First text content block or fallback message. */
  readonly text: string;
  /** Complete raw tool call result payload. */
  readonly rawResult: McpToolCallResult<unknown>;
  /**
   * Construct an MCP domain tool error.
   *
   * @param toolName - Name of the failing MCP tool.
   * @param rawResult - Raw `tools/call` result with `isError: true`.
   */
  constructor(toolName: string, rawResult: McpToolCallResult<unknown>);
}

/**
 * Resolve the path to the `svlang-cpp` executable.
 *
 * Checks `binPath`, `SVLANG_CPP_BIN`, sibling `sdk/build/{release,dev}`, and `PATH`.
 *
 * @param binPath - Optional explicit executable path.
 * @returns Resolved binary path or executable name.
 */
export declare function resolveSvlangBinary(binPath?: string): string;

/** Zero-dependency async/await client for the `svlang-cpp mcp` stdio server. */
export declare class McpClient implements AsyncDisposable {
  /**
   * Create an unstarted MCP client configured to spawn `svlang-cpp mcp`.
   *
   * @param options - Binary path, arguments, environment, and timeout defaults.
   */
  constructor(options?: McpClientOptions);

  /**
   * Spawn `svlang-cpp mcp`, perform the `initialize` handshake, and return a ready client.
   *
   * @param options - Spawn and initialization options.
   * @returns Connected {@link McpClient} instance.
   */
  static connect(options?: McpConnectOptions): Promise<McpClient>;

  /** Resolved path to the `svlang-cpp` executable. */
  readonly binPath: string;
  /** `true` while the underlying `svlang-cpp mcp` process is alive. */
  readonly isRunning: boolean;
  /** Captured diagnostic stderr output from the child process (capped at 16 KiB). */
  readonly stderrOutput: string;

  /**
   * Send a correlated JSON-RPC 2.0 request and resolve with its `result`.
   *
   * @param method - JSON-RPC method name.
   * @param params - Optional request parameters object.
   * @param options - Timeout and cancellation options.
   * @returns Parsed JSON-RPC `result` value.
   */
  request<T = unknown>(
    method: string,
    params?: Record<string, unknown>,
    options?: McpRequestOptions,
  ): Promise<T>;

  /**
   * Send a fire-and-forget JSON-RPC 2.0 notification.
   *
   * @param method - Notification method name.
   * @param params - Optional notification parameters object.
   */
  notify(method: string, params?: Record<string, unknown>): void;

  /**
   * Perform the MCP `initialize` handshake and send `notifications/initialized`.
   *
   * @param params - Protocol version, client info, and capabilities.
   * @returns Server capabilities and negotiated protocol metadata.
   */
  initialize(params?: McpInitializeParams): Promise<McpInitializeResult>;

  /**
   * Send a lightweight MCP `ping` heartbeat.
   *
   * @param options - Timeout and cancellation options.
   * @returns Empty object on server response.
   */
  ping(options?: McpRequestOptions): Promise<Record<string, never>>;

  /**
   * Retrieve all registered MCP tools in deterministic sorted order.
   *
   * @param options - Timeout and cancellation options.
   * @returns Array of tool specifications.
   */
  listTools(options?: McpRequestOptions): Promise<McpToolSpec[]>;

  /**
   * Invoke an MCP tool via `tools/call`.
   *
   * @param name - Registered MCP tool name.
   * @param args - Tool argument payload.
   * @param options - Task, error handling, timeout, and cancellation options.
   * @returns Structured tool call result envelope.
   */
  callTool<T = unknown>(
    name: string,
    args?: Record<string, unknown>,
    options?: McpToolCallOptions,
  ): Promise<McpToolCallResult<T>>;

  /**
   * Open a new in-memory incremental `AnalysisHost` workspace.
   *
   * @param options - TTL, arena chunk size, and request options.
   * @returns New workspace metadata including `workspace_id`.
   */
  openWorkspace(options?: WorkspaceOpenOptions): Promise<WorkspaceOpenResult>;

  /**
   * Insert or update a virtual file inside an open workspace.
   *
   * @param workspaceId - Target workspace ID.
   * @param filePath - Virtual file path.
   * @param content - UTF-8 source text.
   * @param durability - Incremental cache durability tier (default `"low"`).
   * @param options - Timeout and cancellation options.
   * @returns Updated revision and byte count metadata.
   */
  setFile(
    workspaceId: string,
    filePath: string,
    content: string,
    durability?: Durability,
    options?: McpRequestOptions,
  ): Promise<WorkspaceSetFileResult>;

  /**
   * Remove a virtual file from an open workspace.
   *
   * @param workspaceId - Target workspace ID.
   * @param filePath - Virtual file path to remove.
   * @param options - Timeout and cancellation options.
   * @returns Removal status and new revision.
   */
  removeFile(
    workspaceId: string,
    filePath: string,
    options?: McpRequestOptions,
  ): Promise<WorkspaceRemoveFileResult>;

  /**
   * Inspect workspace revision, files, durability watermarks, and query stats.
   *
   * @param workspaceId - Target workspace ID.
   * @param options - Byte budget and request options.
   * @returns Workspace status summary.
   */
  workspaceStatus(
    workspaceId: string,
    options?: WorkspaceStatusOptions,
  ): Promise<WorkspaceStatusResult>;

  /**
   * Close an open workspace and release cached graphs and staged refactors.
   *
   * @param workspaceId - Target workspace ID.
   * @param options - Timeout and cancellation options.
   * @returns Closure confirmation.
   */
  closeWorkspace(
    workspaceId: string,
    options?: McpRequestOptions,
  ): Promise<WorkspaceCloseResult>;

  /**
   * Elaborate the workspace snapshot into a cached multi-domain `DesignGraph`.
   *
   * @param workspaceId - Target workspace ID.
   * @param topModule - Optional top-level module name.
   * @param options - Pass execution, task, and request options.
   * @returns Built graph summary including `graph_id`.
   */
  buildGraph(
    workspaceId: string,
    topModule?: string,
    options?: Omit<BuildGraphOptions, "topModule" | "top_module">,
  ): Promise<BuildGraphResult>;
  /**
   * Elaborate the workspace snapshot into a cached multi-domain `DesignGraph`.
   *
   * @param workspaceId - Target workspace ID.
   * @param options - Top module, pass execution, task, and request options.
   * @returns Built graph summary including `graph_id`.
   */
  buildGraph(workspaceId: string, options?: BuildGraphOptions): Promise<BuildGraphResult>;

  /**
   * List paginated entities from a cached `DesignGraph`.
   *
   * @param workspaceId - Owning workspace ID.
   * @param graphId - Target graph ID.
   * @param opts - Pagination, filter, and budget options.
   * @returns Page of matching design entities.
   */
  listEntities(
    workspaceId: string,
    graphId: string,
    opts?: ListEntitiesOptions,
  ): Promise<ListEntitiesResult>;
  /**
   * List paginated entities from a cached `DesignGraph`.
   *
   * @param graphId - Target graph ID.
   * @param opts - Pagination, filter, and budget options.
   * @returns Page of matching design entities.
   */
  listEntities(graphId: string, opts?: ListEntitiesOptions): Promise<ListEntitiesResult>;

  /**
   * Compute a bounded structural fanin cone around an entity ID or path.
   *
   * @param graphId - Target graph ID.
   * @param target - Entity ID, hierarchical path, or target options object.
   * @param opts - Depth, node, and byte budget limits.
   * @returns Fanin cone nodes and directed edges.
   */
  faninCone(
    graphId: string,
    target: string | number | ConeTargetOptions,
    opts?: ConeQueryOptions,
  ): Promise<ConeSliceResult>;

  /**
   * Compute a bounded structural fanout cone around an entity ID or path.
   *
   * @param graphId - Target graph ID.
   * @param target - Entity ID, hierarchical path, or target options object.
   * @param opts - Depth, node, and byte budget limits.
   * @returns Fanout cone nodes and directed edges.
   */
  fanoutCone(
    graphId: string,
    target: string | number | ConeTargetOptions,
    opts?: ConeQueryOptions,
  ): Promise<ConeSliceResult>;

  /**
   * Explain overlay provenance for a property on a design entity.
   *
   * @param graphId - Target graph ID.
   * @param target - Entity ID or canonical hierarchical path.
   * @param schema - Overlay schema identifier.
   * @param property - Overlay property name.
   * @param opts - Timeout and cancellation options.
   * @returns Winning and shadowed overlay opinions.
   */
  explainOverlay(
    graphId: string,
    target: string | number,
    schema: string,
    property: string,
    opts?: McpRequestOptions,
  ): Promise<OverlayExplanationResult>;
  /**
   * Explain overlay provenance using an options object.
   *
   * @param graphId - Target graph ID.
   * @param opts - Target entity, schema, property, and request options.
   * @returns Winning and shadowed overlay opinions.
   */
  explainOverlay(
    graphId: string,
    opts: ExplainOverlayOptions,
  ): Promise<OverlayExplanationResult>;

  /**
   * Query inter-domain UPF power crossings detected on `graphId`.
   *
   * @param graphId - Target graph ID.
   * @param opts - Unisolated filter and budget options.
   * @returns Power crossing summary and entries.
   */
  powerCrossings(
    graphId: string,
    opts?: PowerCrossingsOptions,
  ): Promise<PowerCrossingsResult>;

  /**
   * Run static lint rules on a virtual file inside `workspaceId`.
   *
   * @param workspaceId - Target workspace ID.
   * @param filePath - Virtual file path to lint.
   * @param opts - Rule selection, waiver, and budget options.
   * @returns Lint findings and summary counts.
   */
  lintFile(
    workspaceId: string,
    filePath: string,
    opts?: LintFileOptions,
  ): Promise<LintFileResult>;

  /**
   * Preview an atomic multi-file refactor without mutating the workspace.
   *
   * @param workspaceId - Target workspace ID.
   * @param opts - Explicit edits or lint-derived fix options.
   * @returns Staged preview with unified diffs, conflicts, and `change_id`.
   */
  refactorPreview(
    workspaceId: string,
    opts: RefactorPreviewOptions,
  ): Promise<RefactorPreviewResult>;

  /**
   * Ergonomic alias for {@link McpClient.refactorPreview}.
   *
   * @param workspaceId - Target workspace ID.
   * @param opts - Explicit edits or lint-derived fix options.
   * @returns Staged preview with unified diffs, conflicts, and `change_id`.
   */
  previewRefactor(
    workspaceId: string,
    opts: RefactorPreviewOptions,
  ): Promise<RefactorPreviewResult>;

  /**
   * Commit a conflict-free staged refactor transaction to `workspaceId`.
   *
   * @param workspaceId - Target workspace ID.
   * @param changeId - Staged `change_id` returned by `refactorPreview`.
   * @param opts - Timeout and cancellation options.
   * @returns Commit confirmation and new workspace revision.
   */
  refactorApply(
    workspaceId: string,
    changeId: string,
    opts?: McpRequestOptions,
  ): Promise<RefactorApplyResult>;

  /**
   * Ergonomic alias for {@link McpClient.refactorApply}.
   *
   * @param workspaceId - Target workspace ID.
   * @param changeId - Staged `change_id` returned by `refactorPreview`.
   * @param opts - Timeout and cancellation options.
   * @returns Commit confirmation and new workspace revision.
   */
  applyRefactor(
    workspaceId: string,
    changeId: string,
    opts?: McpRequestOptions,
  ): Promise<RefactorApplyResult>;

  /**
   * List registered built-in and C ABI plugins, optionally filtered by capability.
   *
   * @param capabilityOrOptions - Capability string or options object.
   * @returns Matching plugin manifests.
   */
  listPlugins(
    capabilityOrOptions?: PluginCapability | ListPluginsOptions,
  ): Promise<PluginsListResult>;

  /**
   * Poll status and result of an asynchronous MCP task.
   *
   * @param taskId - Task identifier.
   * @param options - Timeout and cancellation options.
   * @returns Current task record.
   */
  getTask<TResult = unknown>(
    taskId: string,
    options?: McpRequestOptions,
  ): Promise<McpTaskRecord<TResult>>;

  /**
   * Request cancellation of an in-flight asynchronous MCP task.
   *
   * @param taskId - Task identifier.
   * @param reason - Optional cancellation reason.
   * @param options - Timeout and cancellation options.
   * @returns Updated task record.
   */
  cancelTask<TResult = unknown>(
    taskId: string,
    reason?: string,
    options?: McpRequestOptions,
  ): Promise<McpTaskRecord<TResult>>;

  /**
   * List active and recently completed MCP tasks.
   *
   * @param options - Timeout and cancellation options.
   * @returns Array of task records.
   */
  listTasks(options?: McpRequestOptions): Promise<McpTaskRecord[]>;

  /**
   * Emit an MCP `notifications/cancelled` frame for a task or request ID.
   *
   * @param taskOrRequestId - Task ID, request ID, or explicit parameter object.
   * @param reason - Optional cancellation reason string.
   */
  sendCancelled(
    taskOrRequestId: string | number | CancelledNotificationParams,
    reason?: string,
  ): void;

  /** Gracefully close stdin and terminate the spawned `svlang-cpp mcp` process. */
  close(): Promise<void>;
  /** Async disposal hook forwarding to {@link McpClient.close}. */
  [Symbol.asyncDispose](): Promise<void>;
}

/** Type alias for {@link McpClient}. */
export type SvlangMcpClient = McpClient;
/** Constructor alias for {@link McpClient}. */
export declare const SvlangMcpClient: typeof McpClient;

// =============================================================================
// Waveform Control Protocol (WCP) Types
// =============================================================================

/** Protocol version string advertised in WCP greeting frames. */
export declare const WCP_VERSION: "0";
/** Default set of WCP command names supported by the client codec. */
export declare const DEFAULT_WCP_COMMANDS: readonly string[];

/** Frozen enumeration of WCP frame `type` discriminator values. */
export declare const WcpMessageType: Readonly<{
  GREETING: "greeting";
  COMMAND: "command";
  RESPONSE: "response";
  EVENT: "event";
  ERROR: "error";
}>;

/** Wire delimiter appended to encoded WCP JSON frames. */
export type WcpWireDelimiter = "\0" | "\n" | "";
/** Identifier referencing a displayed waveform item. */
export type WcpItemId = string | number;
/** Structural cone direction highlighted in waveform cross-probing. */
export type WcpConeDirection = "fanin" | "fanout" | "both";

/** Marker specification accepted by {@link buildAddMarkers}. */
export interface WcpMarkerInput {
  /** Simulation timestamp (non-negative finite number or safe bigint). */
  time: number | bigint;
  /** Optional display label for the marker. */
  name?: string;
  /** Whether to move waveform focus to this marker (snake_case wire key). */
  move_focus?: boolean;
  /** Whether to move waveform focus to this marker (camelCase alias). */
  moveFocus?: boolean;
}

/** Normalized wire representation of a WCP timeline marker. */
export interface WcpMarkerWire {
  /** Integer simulation timestamp. */
  time: number;
  /** Optional display label. */
  name?: string;
  /** Optional focus flag. */
  move_focus?: boolean;
}

/** Optional display parameters for WCP structural cone highlighting. */
export interface WcpHighlightConeOptions {
  /** Cone direction (`"fanin"`, `"fanout"`, or `"both"`). */
  direction?: WcpConeDirection;
  /** Optional highlight color string. */
  color?: string;
  /** Optional cone traversal depth metadata. */
  depth?: number;
}

/** Object input accepted by {@link buildHighlightCone}. */
export interface WcpHighlightConeInput extends WcpHighlightConeOptions {
  /** Root hierarchical signal path. */
  root: string;
  /** Signal paths included in the highlighted cone. */
  signals: readonly string[];
}

/** WCP session handshake greeting frame. */
export interface WcpGreetingMessage {
  /** Frame discriminator (`"greeting"`). */
  type: "greeting";
  /** Protocol version string. */
  version: string;
  /** List of supported command names. */
  commands: string[];
}

/** WCP command requesting all currently displayed waveform item IDs. */
export interface WcpGetItemListCommand {
  /** Frame discriminator (`"command"`). */
  type: "command";
  /** Command name (`"get_item_list"`). */
  command: "get_item_list";
}

/** WCP command requesting metadata for specific waveform items. */
export interface WcpGetItemInfoCommand {
  /** Frame discriminator (`"command"`). */
  type: "command";
  /** Command name (`"get_item_info"`). */
  command: "get_item_info";
  /** Target waveform item IDs. */
  ids: WcpItemId[];
}

/** WCP command adding hierarchical signal paths to the waveform view. */
export interface WcpAddVariablesCommand {
  /** Frame discriminator (`"command"`). */
  type: "command";
  /** Command name (`"add_variables"`). */
  command: "add_variables";
  /** Hierarchical signal paths to add. */
  variables: string[];
}

/** WCP command adding all signals under a hierarchical scope. */
export interface WcpAddScopeCommand {
  /** Frame discriminator (`"command"`). */
  type: "command";
  /** Command name (`"add_scope"`). */
  command: "add_scope";
  /** Hierarchical scope path. */
  scope: string;
  /** Whether to descend recursively into child scopes. */
  recursive: boolean;
}

/** WCP command removing displayed items by ID. */
export interface WcpRemoveItemsCommand {
  /** Frame discriminator (`"command"`). */
  type: "command";
  /** Command name (`"remove_items"`). */
  command: "remove_items";
  /** Item IDs to remove. */
  items: WcpItemId[];
}

/** WCP command centering the waveform viewport on a timestamp. */
export interface WcpSetViewportToCommand {
  /** Frame discriminator (`"command"`). */
  type: "command";
  /** Command name (`"set_viewport_to"`). */
  command: "set_viewport_to";
  /** Target simulation timestamp. */
  timestamp: number;
}

/** WCP command zooming the waveform viewport to `[start, end]`. */
export interface WcpSetViewportRangeCommand {
  /** Frame discriminator (`"command"`). */
  type: "command";
  /** Command name (`"set_viewport_range"`). */
  command: "set_viewport_range";
  /** Range start timestamp. */
  start: number;
  /** Range end timestamp. */
  end: number;
}

/** WCP command moving the active waveform cursor to a timestamp. */
export interface WcpSetCursorCommand {
  /** Frame discriminator (`"command"`). */
  type: "command";
  /** Command name (`"set_cursor"`). */
  command: "set_cursor";
  /** Target cursor timestamp. */
  timestamp: number;
}

/** WCP command highlighting a structural fanin/fanout signal cone. */
export interface WcpHighlightConeCommand {
  /** Frame discriminator (`"command"`). */
  type: "command";
  /** Command name (`"highlight_cone"`). */
  command: "highlight_cone";
  /** Root signal path. */
  root: string;
  /** Signal paths belonging to the cone. */
  signals: string[];
  /** Cone direction. */
  direction: WcpConeDirection;
  /** Optional highlight color. */
  color?: string;
  /** Optional depth metadata. */
  depth?: number;
}

/** WCP command placing one or more named timeline markers. */
export interface WcpAddMarkersCommand {
  /** Frame discriminator (`"command"`). */
  type: "command";
  /** Command name (`"add_markers"`). */
  command: "add_markers";
  /** Normalized marker definitions. */
  markers: WcpMarkerWire[];
}

/** WCP command focusing a displayed waveform item. */
export interface WcpFocusItemCommand {
  /** Frame discriminator (`"command"`). */
  type: "command";
  /** Command name (`"focus_item"`). */
  command: "focus_item";
  /** Target item ID. */
  id: WcpItemId;
}

/** WCP command assigning a display color to a waveform item. */
export interface WcpSetItemColorCommand {
  /** Frame discriminator (`"command"`). */
  type: "command";
  /** Command name (`"set_item_color"`). */
  command: "set_item_color";
  /** Target item ID. */
  id: WcpItemId;
  /** Color specification string. */
  color: string;
}

/** WCP command loading a waveform file or URI. */
export interface WcpLoadCommand {
  /** Frame discriminator (`"command"`). */
  type: "command";
  /** Command name (`"load"`). */
  command: "load";
  /** Waveform file path or source URI. */
  source: string;
}

/** WCP command clearing all displayed items from the waveform view. */
export interface WcpClearCommand {
  /** Frame discriminator (`"command"`). */
  type: "command";
  /** Command name (`"clear"`). */
  command: "clear";
}

/** WCP command requesting graceful shutdown of the waveform server. */
export interface WcpShutdownCommand {
  /** Frame discriminator (`"command"`). */
  type: "command";
  /** Command name (`"shutdown"`). */
  command: "shutdown";
}

/** Union of all typed WCP client command frames. */
export type WcpCommand =
  | WcpGetItemListCommand
  | WcpGetItemInfoCommand
  | WcpAddVariablesCommand
  | WcpAddScopeCommand
  | WcpRemoveItemsCommand
  | WcpSetViewportToCommand
  | WcpSetViewportRangeCommand
  | WcpSetCursorCommand
  | WcpHighlightConeCommand
  | WcpAddMarkersCommand
  | WcpFocusItemCommand
  | WcpSetItemColorCommand
  | WcpLoadCommand
  | WcpClearCommand
  | WcpShutdownCommand;

/** Server response frame returned for a WCP command. */
export interface WcpResponseMessage {
  /** Frame discriminator (`"response"`). */
  type: "response";
  /** Name of the command being answered. */
  command: string;
  /** Optional item IDs created or affected. */
  ids?: WcpItemId[];
  /** Optional command-specific result payload list. */
  results?: unknown[];
  [key: string]: unknown;
}

/** Unsolicited event notification emitted by a WCP server. */
export interface WcpEventMessage {
  /** Frame discriminator (`"event"`). */
  type: "event";
  /** Event identifier (for example `"waveforms_loaded"`). */
  event: string;
  /** Optional waveform source path. */
  source?: string;
  /** Optional affected variable path. */
  variable?: string;
  [key: string]: unknown;
}

/** Error frame emitted by a WCP server. */
export interface WcpErrorMessage {
  /** Frame discriminator (`"error"`). */
  type: "error";
  /** Machine-readable WCP error code. */
  error: string;
  /** Contextual error arguments. */
  arguments: string[];
  /** Human-readable error message. */
  message: string;
}

/** Union of all valid WCP protocol message frames. */
export type WcpMessage =
  | WcpGreetingMessage
  | WcpCommand
  | WcpResponseMessage
  | WcpEventMessage
  | WcpErrorMessage;

/** Configuration options for {@link WcpClient}. */
export interface WcpClientOptions {
  /** Default frame delimiter used by {@link WcpClient.encode} (default `"\0"`). */
  delimiter?: WcpWireDelimiter;
  /** WCP protocol version string (default `"0"`). */
  version?: string;
  /** Supported command list advertised by {@link WcpClient.greeting}. */
  commands?: readonly string[];
}

/** Error thrown on malformed WCP frames or server `type: "error"` responses. */
export declare class WcpProtocolError extends Error {
  /** Machine-readable WCP error code. */
  readonly errorCode: string;
  /** Contextual error arguments from the server frame. */
  readonly arguments: string[];
  /** Raw offending frame string or object. */
  readonly raw: unknown;
  /**
   * Construct a WCP protocol error.
   *
   * @param errorCode - Machine-readable error code.
   * @param message - Human-readable error description.
   * @param meta - Optional error arguments and raw frame payload.
   */
  constructor(
    errorCode: string,
    message: string,
    meta?: { arguments?: string[]; raw?: unknown },
  );
}

/**
 * Build a WCP `greeting` message.
 *
 * @param commands - Supported command names.
 * @param version - WCP version string.
 * @returns Typed greeting frame.
 */
export declare function buildGreeting(
  commands?: readonly string[],
  version?: string,
): WcpGreetingMessage;

/**
 * Build a WCP `get_item_list` command frame.
 *
 * @returns Typed `get_item_list` command.
 */
export declare function buildGetItemList(): WcpGetItemListCommand;

/**
 * Build a WCP `get_item_info` command frame.
 *
 * @param ids - Waveform item IDs to query.
 * @returns Typed `get_item_info` command.
 */
export declare function buildGetItemInfo(ids: readonly WcpItemId[]): WcpGetItemInfoCommand;

/**
 * Build a WCP `add_variables` command frame.
 *
 * @param variables - Hierarchical signal paths to add.
 * @returns Typed `add_variables` command.
 */
export declare function buildAddVariables(variables: readonly string[]): WcpAddVariablesCommand;

/**
 * Build a WCP `add_scope` command frame.
 *
 * @param scope - Hierarchical scope path.
 * @param recursive - Whether to add descendant scopes recursively.
 * @returns Typed `add_scope` command.
 */
export declare function buildAddScope(scope: string, recursive?: boolean): WcpAddScopeCommand;

/**
 * Build a WCP `remove_items` command frame.
 *
 * @param items - Waveform item IDs to remove.
 * @returns Typed `remove_items` command.
 */
export declare function buildRemoveItems(items: readonly WcpItemId[]): WcpRemoveItemsCommand;

/**
 * Build a WCP `set_viewport_to` command frame.
 *
 * @param timestamp - Non-negative simulation timestamp.
 * @returns Typed `set_viewport_to` command.
 */
export declare function buildSetViewportTo(timestamp: number | bigint): WcpSetViewportToCommand;

/**
 * Build a WCP `set_viewport_range` command frame.
 *
 * @param start - Range start timestamp.
 * @param end - Range end timestamp.
 * @returns Typed `set_viewport_range` command.
 */
export declare function buildSetViewportRange(
  start: number | bigint,
  end: number | bigint,
): WcpSetViewportRangeCommand;

/**
 * Build a WCP `set_cursor` command frame.
 *
 * @param timestamp - Target simulation cursor timestamp.
 * @returns Typed `set_cursor` command.
 */
export declare function buildSetCursor(timestamp: number | bigint): WcpSetCursorCommand;

/**
 * Build a WCP `highlight_cone` command frame from positional arguments.
 *
 * @param root - Root hierarchical signal path.
 * @param signals - Signal paths included in the cone.
 * @param options - Optional direction, color, and depth metadata.
 * @returns Typed `highlight_cone` command.
 */
export declare function buildHighlightCone(
  root: string,
  signals: readonly string[],
  options?: WcpHighlightConeOptions,
): WcpHighlightConeCommand;
/**
 * Build a WCP `highlight_cone` command frame from an options object.
 *
 * @param opts - Root path, signal list, and display options.
 * @returns Typed `highlight_cone` command.
 */
export declare function buildHighlightCone(
  opts: WcpHighlightConeInput,
): WcpHighlightConeCommand;

/**
 * Build a WCP `add_markers` command frame.
 *
 * @param markers - Marker descriptors with timestamps and optional labels.
 * @returns Typed `add_markers` command.
 */
export declare function buildAddMarkers(
  markers: readonly WcpMarkerInput[],
): WcpAddMarkersCommand;

/**
 * Build a WCP `focus_item` command frame.
 *
 * @param id - Waveform item ID to focus.
 * @returns Typed `focus_item` command.
 */
export declare function buildFocusItem(id: WcpItemId): WcpFocusItemCommand;

/**
 * Build a WCP `set_item_color` command frame.
 *
 * @param id - Waveform item ID.
 * @param color - Display color string.
 * @returns Typed `set_item_color` command.
 */
export declare function buildSetItemColor(
  id: WcpItemId,
  color: string,
): WcpSetItemColorCommand;

/**
 * Build a WCP `load` command frame.
 *
 * @param source - Waveform file path or URI.
 * @returns Typed `load` command.
 */
export declare function buildLoad(source: string): WcpLoadCommand;

/**
 * Build a WCP `clear` command frame.
 *
 * @returns Typed `clear` command.
 */
export declare function buildClear(): WcpClearCommand;

/**
 * Build a WCP `shutdown` command frame.
 *
 * @returns Typed `shutdown` command.
 */
export declare function buildShutdown(): WcpShutdownCommand;

/**
 * Serialize a WCP frame to JSON followed by `delimiter`.
 *
 * @param message - WCP frame object to encode.
 * @param delimiter - Wire frame terminator (default `"\0"`).
 * @returns Encoded wire frame string.
 */
export declare function encodeWcpMessage(
  message: WcpMessage | Record<string, unknown>,
  delimiter?: WcpWireDelimiter,
): string;

/**
 * Parse and validate a single WCP JSON frame or object.
 *
 * @param raw - Raw JSON frame string or parsed object.
 * @returns Validated {@link WcpMessage}.
 */
export declare function parseWcpMessage(
  raw: string | Record<string, unknown>,
): WcpMessage;

/**
 * Parse a WCP server response frame, throwing {@link WcpProtocolError} on errors.
 *
 * @param raw - Raw JSON frame string or parsed object.
 * @returns Validated {@link WcpResponseMessage}.
 */
export declare function parseWcpResponse(
  raw: string | Record<string, unknown>,
): WcpResponseMessage;

/** Stateful Waveform Control Protocol (WCP) command builder, framer, and stream parser. */
export declare class WcpClient {
  /**
   * Create a WCP client codec with optional delimiter, version, and command list.
   *
   * @param options - Codec configuration options.
   */
  constructor(options?: WcpClientOptions);
  /** Configured default wire frame delimiter. */
  readonly delimiter: WcpWireDelimiter;

  /** Build a WCP `greeting` frame using this client's version and command list. */
  greeting(): WcpGreetingMessage;
  /** Build a WCP `get_item_list` command. */
  getItemList(): WcpGetItemListCommand;
  /** Build a WCP `get_item_info` command for `ids`. */
  getItemInfo(ids: readonly WcpItemId[]): WcpGetItemInfoCommand;
  /** Build a WCP `add_variables` command for hierarchical signal paths. */
  addVariables(variables: readonly string[]): WcpAddVariablesCommand;
  /** Build a WCP `add_scope` command for `scope`. */
  addScope(scope: string, recursive?: boolean): WcpAddScopeCommand;
  /** Build a WCP `remove_items` command for `items`. */
  removeItems(items: readonly WcpItemId[]): WcpRemoveItemsCommand;
  /** Build a WCP `set_viewport_to` command centered on `timestamp`. */
  setViewportTo(timestamp: number | bigint): WcpSetViewportToCommand;
  /** Build a WCP `set_viewport_range` command spanning `[start, end]`. */
  setViewportRange(start: number | bigint, end: number | bigint): WcpSetViewportRangeCommand;
  /** Build a WCP `set_cursor` command targeting `timestamp`. */
  setCursor(timestamp: number | bigint): WcpSetCursorCommand;
  /** Build a WCP `highlight_cone` command from positional arguments. */
  highlightCone(
    root: string,
    signals: readonly string[],
    options?: WcpHighlightConeOptions,
  ): WcpHighlightConeCommand;
  /** Build a WCP `highlight_cone` command from an options object. */
  highlightCone(opts: WcpHighlightConeInput): WcpHighlightConeCommand;
  /** Convert an MCP {@link ConeSliceResult} into a WCP `highlight_cone` command. */
  highlightConeFromSlice(
    cone: Pick<ConeSliceResult, "root_path" | "nodes">,
    options?: WcpHighlightConeOptions,
  ): WcpHighlightConeCommand;
  /** Build a WCP `add_markers` command. */
  addMarkers(markers: readonly WcpMarkerInput[]): WcpAddMarkersCommand;
  /** Build a WCP `focus_item` command. */
  focusItem(id: WcpItemId): WcpFocusItemCommand;
  /** Build a WCP `set_item_color` command. */
  setItemColor(id: WcpItemId, color: string): WcpSetItemColorCommand;
  /** Build a WCP `load` command. */
  load(source: string): WcpLoadCommand;
  /** Build a WCP `clear` command. */
  clear(): WcpClearCommand;
  /** Build a WCP `shutdown` command. */
  shutdown(): WcpShutdownCommand;

  /** Encode a WCP frame with this client's configured wire delimiter. */
  encode(message: WcpMessage | Record<string, unknown>, delimiter?: WcpWireDelimiter): string;
  /** Parse and validate any WCP message frame. */
  parseMessage(raw: string | Record<string, unknown>): WcpMessage;
  /** Parse a WCP response frame, throwing {@link WcpProtocolError} on error frames. */
  parseResponse(raw: string | Record<string, unknown>): WcpResponseMessage;
  /** Feed an incoming UTF-8 or byte chunk and return all complete decoded messages. */
  feed(chunk: string | Uint8Array): WcpMessage[];
  /** Clear any buffered incomplete frame bytes. */
  resetBuffer(): void;
}

/** Type alias for {@link WcpClient}. */
export type WcpCodec = WcpClient;
/** Constructor alias for {@link WcpClient}. */
export declare const WcpCodec: typeof WcpClient;
