export declare const MCP_PROTOCOL_VERSION: "2026-07-28";
export declare const SDK_VERSION: string;

// =============================================================================
// MCP Client Types (svlang-cpp mcp — MCP 2026-07-28)
// =============================================================================

export type Durability = "low" | "medium" | "high";
export type FixSafety = "safe" | "unsafe" | "display_only";
export type LintSeverity = "info" | "warning" | "error";
export type PluginCapability =
  | "frontend"
  | "overlay_schema"
  | "pass"
  | "backend"
  | "sidecar"
  | "projection";

export type McpTaskStatus =
  | "working"
  | "input_required"
  | "completed"
  | "failed"
  | "cancelled";

export interface McpRequestOptions {
  timeoutMs?: number;
  signal?: AbortSignal;
}

export interface McpTaskRequestOptions {
  ttl?: number;
  pollInterval?: number;
}

export interface McpToolCallOptions extends McpRequestOptions {
  task?: McpTaskRequestOptions;
  throwOnError?: boolean;
}

export interface McpClientOptions {
  binPath?: string;
  args?: string[];
  cwd?: string;
  env?: Record<string, string | undefined>;
  defaultTimeoutMs?: number;
}

export interface McpConnectOptions extends McpClientOptions {
  protocolVersion?: string;
  clientInfo?: { name: string; version: string };
}

export interface McpInitializeParams extends McpRequestOptions {
  protocolVersion?: string;
  clientInfo?: { name: string; version: string };
  capabilities?: Record<string, unknown>;
  sendInitializedNotification?: boolean;
}

export interface McpInitializeResult {
  protocolVersion: string;
  serverInfo: {
    name: string;
    version: string;
  };
  capabilities: {
    tools?: Record<string, unknown>;
    experimental?: {
      "io.modelcontextprotocol/tasks"?: Record<string, unknown>;
      [key: string]: unknown;
    };
    [key: string]: unknown;
  };
}

export interface McpToolSpec {
  name: string;
  description: string;
  inputSchema: Record<string, unknown>;
  outputSchema?: Record<string, unknown>;
  annotations?: {
    readOnlyHint?: boolean;
    [key: string]: unknown;
  };
}

export interface McpContentBlock {
  type: "text" | string;
  text?: string;
}

export interface McpTaskRecord<TResult = unknown> {
  taskId: string;
  toolName: string;
  status: McpTaskStatus;
  progressPercent: number;
  statusMessage: string;
  ttl: number;
  pollInterval: number;
  createdSeq: number;
  updatedSeq: number;
  result: TResult | null;
  error: string | null;
}

export interface McpToolCallResult<T = unknown> {
  isError: boolean;
  content: McpContentBlock[];
  structuredContent: T;
  task?: McpTaskRecord<T>;
  taskId?: string;
}

export interface WorkspaceOpenOptions extends McpRequestOptions {
  ttlMs?: number;
  ttl_ms?: number;
  arenaChunkBytes?: number;
  arena_chunk_bytes?: number;
}

export interface WorkspaceOpenResult {
  workspace_id: string;
  revision: number;
  ttl_ms: number;
}

export interface WorkspaceSetFileResult {
  workspace_id: string;
  path: string;
  revision: number;
  durability: Durability;
  bytes: number;
}

export interface WorkspaceRemoveFileResult {
  workspace_id: string;
  path: string;
  removed: boolean;
  revision: number;
}

export interface WorkspaceStatusOptions extends McpRequestOptions {
  budgetBytes?: number;
  budget_bytes?: number;
}

export interface WorkspaceQueryStats {
  total_queries: number;
  cache_hits: number;
  early_cutoffs: number;
  recomputations: number;
  cancelled_queries: number;
  revisions_committed: number;
  cache_size: number;
}

export interface WorkspaceStatusResult {
  workspace_id: string;
  revision: number;
  file_count: number;
  files: string[];
  truncated: boolean;
  durability_changed_at: {
    low: number;
    medium: number;
    high: number;
  };
  query_stats: WorkspaceQueryStats;
}

export interface WorkspaceCloseResult {
  workspace_id: string;
  closed: boolean;
}

export interface BuildGraphOptions extends McpRequestOptions {
  topModule?: string;
  top_module?: string;
  runPasses?: boolean;
  run_passes?: boolean;
  task?: McpTaskRequestOptions;
}

export interface BuildGraphResult {
  graph_id: string;
  workspace_id: string;
  revision: number;
  entity_count: number;
  edge_count: number;
  power_crossing_count: number;
  layer_count: number;
  files_processed: number;
  task?: McpTaskRecord<BuildGraphResult>;
}

export interface ListEntitiesOptions extends McpRequestOptions {
  cursor?: number;
  limit?: number;
  kind?: string;
  pathGlob?: string;
  path_glob?: string;
  budgetBytes?: number;
  budget_bytes?: number;
}

export interface DesignEntity {
  id: number;
  parent: number | null;
  kind: string;
  name: string;
  path: string;
  width: number;
  is_signed: boolean;
  domain: string;
}

export interface ListEntitiesResult {
  graph_id: string;
  total: number;
  matched: number;
  cursor: number;
  next_cursor: number | null;
  truncated: boolean;
  entities: DesignEntity[];
}

export interface ConeQueryOptions extends McpRequestOptions {
  maxDepth?: number;
  max_depth?: number;
  maxNodes?: number;
  max_nodes?: number;
  budgetBytes?: number;
  budget_bytes?: number;
}

export interface ConeTargetOptions extends ConeQueryOptions {
  entityId?: number;
  entity_id?: number;
  path?: string;
}

export interface ConeNode {
  id: number;
  kind: string;
  path: string;
  domain: string;
}

export interface ConeEdge {
  src: number;
  dst: number;
  kind: string;
}

export interface ConeSliceResult {
  root: number;
  root_path: string;
  nodes: ConeNode[];
  edges: ConeEdge[];
  truncated: boolean;
}

export interface ExplainOverlayOptions extends McpRequestOptions {
  entityId?: number;
  entity_id?: number;
  path?: string;
  schema: string;
  property: string;
}

export interface OverlaySourceLoc {
  file: number;
  line: number;
  column: number;
}

export interface OverlayOpinion {
  layer_id: number;
  layer_name: string;
  precedence: string;
  value: boolean | number | string | string[] | null;
  source_loc: OverlaySourceLoc;
  note: string;
}

export interface OverlayExplanationResult {
  entity: number;
  schema: string;
  property: string;
  winner: OverlayOpinion | null;
  shadowed: OverlayOpinion[];
}

export type DesignGraph = BuildGraphResult;
export type OverlayExplanation = OverlayExplanationResult;
export type AtomicChangePreview = RefactorPreviewResult;

export interface PowerCrossingsOptions extends McpRequestOptions {
  onlyUnisolated?: boolean;
  only_unisolated?: boolean;
  budgetBytes?: number;
  budget_bytes?: number;
}

export interface PowerCrossing {
  src: number;
  src_path: string;
  dst: number;
  dst_path: string;
  src_domain: string;
  dst_domain: string;
  has_isolation: boolean;
  isolation_rule: string;
}

export interface PowerCrossingsResult {
  graph_id: string;
  total: number;
  unisolated_count: number;
  truncated: boolean;
  crossings: PowerCrossing[];
}

export interface LintFileOptions extends McpRequestOptions {
  select?: string[];
  ignore?: string[];
  respectWaivers?: boolean;
  respect_waivers?: boolean;
  budgetBytes?: number;
  budget_bytes?: number;
}

export interface LintFinding {
  rule_id: string;
  severity: LintSeverity;
  file: string;
  line: number;
  column: number;
  length: number;
  message: string;
  has_fix: boolean;
  fix_safety: FixSafety | "none";
}

export interface LintFileResult {
  workspace_id: string;
  path: string;
  revision: number;
  total_findings: number;
  error_count: number;
  warning_count: number;
  waived_count: number;
  truncated: boolean;
  findings: LintFinding[];
}

export interface RefactorEditInput {
  path: string;
  byte_offset?: number;
  byteOffset?: number;
  byte_length?: number;
  byteLength?: number;
  replacement: string;
  safety?: FixSafety;
  rule_id?: string;
  ruleId?: string;
  rationale?: string;
}

export interface RefactorPreviewOptions extends McpRequestOptions {
  title?: string;
  edits?: RefactorEditInput[];
  fromLintFile?: string;
  from_lint_file?: string;
  select?: string[];
  onlyRules?: string[];
  only_rules?: string[];
  allowUnsafe?: boolean;
  allow_unsafe?: boolean;
  rejectMacroDrops?: boolean;
  reject_macro_drops?: boolean;
  verifyParse?: boolean;
  verify_parse?: boolean;
  atomicAllOrNothing?: boolean;
  atomic_all_or_nothing?: boolean;
  budgetBytes?: number;
  budget_bytes?: number;
}

export interface RefactorFilePreview {
  path: string;
  applied_edits: number;
  syntax_valid_before: boolean;
  syntax_valid_after: boolean;
  unified_diff: string;
}

export interface RefactorEditConflict {
  path: string;
  reason: string;
  byte_offset: number;
  byte_length: number;
  rule_id: string;
}

export interface RefactorPreviewResult {
  change_id: string;
  workspace_id: string;
  base_revision: number;
  ok: boolean;
  title: string;
  files: RefactorFilePreview[];
  conflicts: RefactorEditConflict[];
  combined_unified_diff: string;
  truncated: boolean;
}

export interface RefactorApplyResult {
  change_id: string;
  workspace_id: string;
  applied: boolean;
  previous_revision: number;
  revision: number;
  files_modified: string[];
  total_edits_applied: number;
}

export interface ListPluginsOptions extends McpRequestOptions {
  capability?: PluginCapability;
}

export interface PluginDescriptor {
  id: string;
  name: string;
  version: string;
  abi_version: number;
  is_builtin: boolean;
  capabilities: PluginCapability[];
  extensions: string[];
  overlay_schemas: string[];
  mcp_tools: string[];
}

export interface PluginsListResult {
  count: number;
  plugins: PluginDescriptor[];
}

export interface CancelledNotificationParams {
  taskId?: string;
  requestId?: string | number;
  reason?: string;
}

export declare class McpRpcError extends Error {
  readonly code: number;
  readonly rpcMessage: string;
  readonly data: unknown;
  readonly method: string | undefined;
  readonly requestId: number | string | undefined;
  readonly aborted: boolean;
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

export declare class McpToolError extends Error {
  readonly toolName: string;
  readonly code: string;
  readonly structuredContent: unknown;
  readonly text: string;
  readonly rawResult: McpToolCallResult<unknown>;
  constructor(toolName: string, rawResult: McpToolCallResult<unknown>);
}

export declare function resolveSvlangBinary(binPath?: string): string;

export declare class McpClient implements AsyncDisposable {
  constructor(options?: McpClientOptions);
  static connect(options?: McpConnectOptions): Promise<McpClient>;

  readonly binPath: string;
  readonly isRunning: boolean;
  readonly stderrOutput: string;

  request<T = unknown>(
    method: string,
    params?: Record<string, unknown>,
    options?: McpRequestOptions,
  ): Promise<T>;
  notify(method: string, params?: Record<string, unknown>): void;

  initialize(params?: McpInitializeParams): Promise<McpInitializeResult>;
  ping(options?: McpRequestOptions): Promise<Record<string, never>>;
  listTools(options?: McpRequestOptions): Promise<McpToolSpec[]>;
  callTool<T = unknown>(
    name: string,
    args?: Record<string, unknown>,
    options?: McpToolCallOptions,
  ): Promise<McpToolCallResult<T>>;

  openWorkspace(options?: WorkspaceOpenOptions): Promise<WorkspaceOpenResult>;
  setFile(
    workspaceId: string,
    filePath: string,
    content: string,
    durability?: Durability,
    options?: McpRequestOptions,
  ): Promise<WorkspaceSetFileResult>;
  removeFile(
    workspaceId: string,
    filePath: string,
    options?: McpRequestOptions,
  ): Promise<WorkspaceRemoveFileResult>;
  workspaceStatus(
    workspaceId: string,
    options?: WorkspaceStatusOptions,
  ): Promise<WorkspaceStatusResult>;
  closeWorkspace(
    workspaceId: string,
    options?: McpRequestOptions,
  ): Promise<WorkspaceCloseResult>;

  buildGraph(
    workspaceId: string,
    topModule?: string,
    options?: Omit<BuildGraphOptions, "topModule" | "top_module">,
  ): Promise<BuildGraphResult>;
  buildGraph(workspaceId: string, options?: BuildGraphOptions): Promise<BuildGraphResult>;

  listEntities(
    workspaceId: string,
    graphId: string,
    opts?: ListEntitiesOptions,
  ): Promise<ListEntitiesResult>;
  listEntities(graphId: string, opts?: ListEntitiesOptions): Promise<ListEntitiesResult>;

  faninCone(
    graphId: string,
    target: string | number | ConeTargetOptions,
    opts?: ConeQueryOptions,
  ): Promise<ConeSliceResult>;
  fanoutCone(
    graphId: string,
    target: string | number | ConeTargetOptions,
    opts?: ConeQueryOptions,
  ): Promise<ConeSliceResult>;

  explainOverlay(
    graphId: string,
    target: string | number,
    schema: string,
    property: string,
    opts?: McpRequestOptions,
  ): Promise<OverlayExplanationResult>;
  explainOverlay(
    graphId: string,
    opts: ExplainOverlayOptions,
  ): Promise<OverlayExplanationResult>;

  powerCrossings(
    graphId: string,
    opts?: PowerCrossingsOptions,
  ): Promise<PowerCrossingsResult>;

  lintFile(
    workspaceId: string,
    filePath: string,
    opts?: LintFileOptions,
  ): Promise<LintFileResult>;

  refactorPreview(
    workspaceId: string,
    opts: RefactorPreviewOptions,
  ): Promise<RefactorPreviewResult>;
  previewRefactor(
    workspaceId: string,
    opts: RefactorPreviewOptions,
  ): Promise<RefactorPreviewResult>;
  refactorApply(
    workspaceId: string,
    changeId: string,
    opts?: McpRequestOptions,
  ): Promise<RefactorApplyResult>;
  applyRefactor(
    workspaceId: string,
    changeId: string,
    opts?: McpRequestOptions,
  ): Promise<RefactorApplyResult>;

  listPlugins(
    capabilityOrOptions?: PluginCapability | ListPluginsOptions,
  ): Promise<PluginsListResult>;

  getTask<TResult = unknown>(
    taskId: string,
    options?: McpRequestOptions,
  ): Promise<McpTaskRecord<TResult>>;
  cancelTask<TResult = unknown>(
    taskId: string,
    reason?: string,
    options?: McpRequestOptions,
  ): Promise<McpTaskRecord<TResult>>;
  listTasks(options?: McpRequestOptions): Promise<McpTaskRecord[]>;
  sendCancelled(
    taskOrRequestId: string | number | CancelledNotificationParams,
    reason?: string,
  ): void;

  close(): Promise<void>;
  [Symbol.asyncDispose](): Promise<void>;
}

export type SvlangMcpClient = McpClient;
export declare const SvlangMcpClient: typeof McpClient;

// =============================================================================
// Waveform Control Protocol (WCP) Types — Surfer / SV++.app / sv::dap_wcp
// =============================================================================

export declare const WCP_VERSION: "0";
export declare const DEFAULT_WCP_COMMANDS: readonly string[];

export declare const WcpMessageType: Readonly<{
  GREETING: "greeting";
  COMMAND: "command";
  RESPONSE: "response";
  EVENT: "event";
  ERROR: "error";
}>;

export type WcpWireDelimiter = "\0" | "\n" | "";
export type WcpItemId = string | number;
export type WcpConeDirection = "fanin" | "fanout" | "both";

export interface WcpMarkerInput {
  time: number | bigint;
  name?: string;
  move_focus?: boolean;
  moveFocus?: boolean;
}

export interface WcpMarkerWire {
  time: number;
  name?: string;
  move_focus?: boolean;
}

export interface WcpHighlightConeOptions {
  direction?: WcpConeDirection;
  color?: string;
  depth?: number;
}

export interface WcpHighlightConeInput extends WcpHighlightConeOptions {
  root: string;
  signals: readonly string[];
}

export interface WcpGreetingMessage {
  type: "greeting";
  version: string;
  commands: string[];
}

export interface WcpGetItemListCommand {
  type: "command";
  command: "get_item_list";
}

export interface WcpGetItemInfoCommand {
  type: "command";
  command: "get_item_info";
  ids: WcpItemId[];
}

export interface WcpAddVariablesCommand {
  type: "command";
  command: "add_variables";
  variables: string[];
}

export interface WcpAddScopeCommand {
  type: "command";
  command: "add_scope";
  scope: string;
  recursive: boolean;
}

export interface WcpRemoveItemsCommand {
  type: "command";
  command: "remove_items";
  items: WcpItemId[];
}

export interface WcpSetViewportToCommand {
  type: "command";
  command: "set_viewport_to";
  timestamp: number;
}

export interface WcpSetViewportRangeCommand {
  type: "command";
  command: "set_viewport_range";
  start: number;
  end: number;
}

export interface WcpSetCursorCommand {
  type: "command";
  command: "set_cursor";
  timestamp: number;
}

export interface WcpHighlightConeCommand {
  type: "command";
  command: "highlight_cone";
  root: string;
  signals: string[];
  direction: WcpConeDirection;
  color?: string;
  depth?: number;
}

export interface WcpAddMarkersCommand {
  type: "command";
  command: "add_markers";
  markers: WcpMarkerWire[];
}

export interface WcpFocusItemCommand {
  type: "command";
  command: "focus_item";
  id: WcpItemId;
}

export interface WcpSetItemColorCommand {
  type: "command";
  command: "set_item_color";
  id: WcpItemId;
  color: string;
}

export interface WcpLoadCommand {
  type: "command";
  command: "load";
  source: string;
}

export interface WcpClearCommand {
  type: "command";
  command: "clear";
}

export interface WcpShutdownCommand {
  type: "command";
  command: "shutdown";
}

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

export interface WcpResponseMessage {
  type: "response";
  command: string;
  ids?: WcpItemId[];
  results?: unknown[];
  [key: string]: unknown;
}

export interface WcpEventMessage {
  type: "event";
  event: string;
  source?: string;
  variable?: string;
  [key: string]: unknown;
}

export interface WcpErrorMessage {
  type: "error";
  error: string;
  arguments: string[];
  message: string;
}

export type WcpMessage =
  | WcpGreetingMessage
  | WcpCommand
  | WcpResponseMessage
  | WcpEventMessage
  | WcpErrorMessage;

export interface WcpClientOptions {
  delimiter?: WcpWireDelimiter;
  version?: string;
  commands?: readonly string[];
}

export declare class WcpProtocolError extends Error {
  readonly errorCode: string;
  readonly arguments: string[];
  readonly raw: unknown;
  constructor(
    errorCode: string,
    message: string,
    meta?: { arguments?: string[]; raw?: unknown },
  );
}

export declare function buildGreeting(
  commands?: readonly string[],
  version?: string,
): WcpGreetingMessage;
export declare function buildGetItemList(): WcpGetItemListCommand;
export declare function buildGetItemInfo(ids: readonly WcpItemId[]): WcpGetItemInfoCommand;
export declare function buildAddVariables(variables: readonly string[]): WcpAddVariablesCommand;
export declare function buildAddScope(scope: string, recursive?: boolean): WcpAddScopeCommand;
export declare function buildRemoveItems(items: readonly WcpItemId[]): WcpRemoveItemsCommand;
export declare function buildSetViewportTo(timestamp: number | bigint): WcpSetViewportToCommand;
export declare function buildSetViewportRange(
  start: number | bigint,
  end: number | bigint,
): WcpSetViewportRangeCommand;
export declare function buildSetCursor(timestamp: number | bigint): WcpSetCursorCommand;
export declare function buildHighlightCone(
  root: string,
  signals: readonly string[],
  options?: WcpHighlightConeOptions,
): WcpHighlightConeCommand;
export declare function buildHighlightCone(
  opts: WcpHighlightConeInput,
): WcpHighlightConeCommand;
export declare function buildAddMarkers(
  markers: readonly WcpMarkerInput[],
): WcpAddMarkersCommand;
export declare function buildFocusItem(id: WcpItemId): WcpFocusItemCommand;
export declare function buildSetItemColor(
  id: WcpItemId,
  color: string,
): WcpSetItemColorCommand;
export declare function buildLoad(source: string): WcpLoadCommand;
export declare function buildClear(): WcpClearCommand;
export declare function buildShutdown(): WcpShutdownCommand;

export declare function encodeWcpMessage(
  message: WcpMessage | Record<string, unknown>,
  delimiter?: WcpWireDelimiter,
): string;
export declare function parseWcpMessage(
  raw: string | Record<string, unknown>,
): WcpMessage;
export declare function parseWcpResponse(
  raw: string | Record<string, unknown>,
): WcpResponseMessage;

export declare class WcpClient {
  constructor(options?: WcpClientOptions);
  readonly delimiter: WcpWireDelimiter;

  greeting(): WcpGreetingMessage;
  getItemList(): WcpGetItemListCommand;
  getItemInfo(ids: readonly WcpItemId[]): WcpGetItemInfoCommand;
  addVariables(variables: readonly string[]): WcpAddVariablesCommand;
  addScope(scope: string, recursive?: boolean): WcpAddScopeCommand;
  removeItems(items: readonly WcpItemId[]): WcpRemoveItemsCommand;
  setViewportTo(timestamp: number | bigint): WcpSetViewportToCommand;
  setViewportRange(start: number | bigint, end: number | bigint): WcpSetViewportRangeCommand;
  setCursor(timestamp: number | bigint): WcpSetCursorCommand;
  highlightCone(
    root: string,
    signals: readonly string[],
    options?: WcpHighlightConeOptions,
  ): WcpHighlightConeCommand;
  highlightCone(opts: WcpHighlightConeInput): WcpHighlightConeCommand;
  highlightConeFromSlice(
    cone: Pick<ConeSliceResult, "root_path" | "nodes">,
    options?: WcpHighlightConeOptions,
  ): WcpHighlightConeCommand;
  addMarkers(markers: readonly WcpMarkerInput[]): WcpAddMarkersCommand;
  focusItem(id: WcpItemId): WcpFocusItemCommand;
  setItemColor(id: WcpItemId, color: string): WcpSetItemColorCommand;
  load(source: string): WcpLoadCommand;
  clear(): WcpClearCommand;
  shutdown(): WcpShutdownCommand;

  encode(message: WcpMessage | Record<string, unknown>, delimiter?: WcpWireDelimiter): string;
  parseMessage(raw: string | Record<string, unknown>): WcpMessage;
  parseResponse(raw: string | Record<string, unknown>): WcpResponseMessage;
  feed(chunk: string | Uint8Array): WcpMessage[];
  resetBuffer(): void;
}

export type WcpCodec = WcpClient;
export declare const WcpCodec: typeof WcpClient;
