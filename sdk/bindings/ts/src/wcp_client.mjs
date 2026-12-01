// @ts-check

export const WCP_VERSION = "0";

export const WcpMessageType = Object.freeze({
  GREETING: "greeting",
  COMMAND: "command",
  RESPONSE: "response",
  EVENT: "event",
  ERROR: "error",
});

export const DEFAULT_WCP_COMMANDS = Object.freeze([
  "get_item_list",
  "get_item_info",
  "add_variables",
  "add_scope",
  "remove_items",
  "set_viewport_to",
  "set_viewport_range",
  "set_cursor",
  "highlight_cone",
  "add_markers",
  "focus_item",
  "set_item_color",
  "load",
  "clear",
  "shutdown",
]);

/**
 * Error thrown when a WCP frame is malformed or the server returns a `type: "error"` message.
 */
export class WcpProtocolError extends Error {
  /**
   * @param {string} errorCode
   * @param {string} message
   * @param {{ arguments?: string[], raw?: unknown }} [meta]
   */
  constructor(errorCode, message, meta = {}) {
    super(`WCP error [${errorCode}]: ${message}`);
    this.name = "WcpProtocolError";
    /** @type {string} */
    this.errorCode = errorCode;
    /** @type {string[]} */
    this.arguments = Array.isArray(meta.arguments) ? [...meta.arguments] : [];
    /** @type {unknown} */
    this.raw = meta.raw;
  }
}

/**
 * Normalize a WCP timestamp (`number` or `bigint`) into a JSON-safe integer.
 *
 * @param {number | bigint} value
 * @param {string} fieldName
 * @returns {number}
 */
function normalizeTimestamp(value, fieldName) {
  if (typeof value === "bigint") {
    if (value < 0n || value > BigInt(Number.MAX_SAFE_INTEGER)) {
      throw new RangeError(`${fieldName} bigint must be in [0, Number.MAX_SAFE_INTEGER]`);
    }
    return Number(value);
  }
  if (typeof value !== "number" || !Number.isFinite(value) || value < 0) {
    throw new TypeError(`${fieldName} must be a non-negative finite number`);
  }
  return Math.trunc(value);
}

/**
 * Build a WCP `greeting` message.
 *
 * @param {readonly string[]} [commands]
 * @param {string} [version]
 */
export function buildGreeting(commands = DEFAULT_WCP_COMMANDS, version = WCP_VERSION) {
  return {
    type: WcpMessageType.GREETING,
    version,
    commands: [...commands],
  };
}

/** Build a WCP `get_item_list` command. */
export function buildGetItemList() {
  return {
    type: WcpMessageType.COMMAND,
    command: "get_item_list",
  };
}

/**
 * Build a WCP `get_item_info` command.
 * @param {readonly (string | number)[]} ids
 */
export function buildGetItemInfo(ids) {
  if (!Array.isArray(ids)) {
    throw new TypeError("ids must be an array");
  }
  return {
    type: WcpMessageType.COMMAND,
    command: "get_item_info",
    ids: [...ids],
  };
}

/**
 * Build a WCP `add_variables` command.
 * @param {readonly string[]} variables
 */
export function buildAddVariables(variables) {
  if (!Array.isArray(variables)) {
    throw new TypeError("variables must be an array of hierarchical signal paths");
  }
  return {
    type: WcpMessageType.COMMAND,
    command: "add_variables",
    variables: variables.map((v) => String(v)),
  };
}

/**
 * Build a WCP `add_scope` command.
 * @param {string} scope
 * @param {boolean} [recursive]
 */
export function buildAddScope(scope, recursive = false) {
  return {
    type: WcpMessageType.COMMAND,
    command: "add_scope",
    scope: String(scope),
    recursive: Boolean(recursive),
  };
}

/**
 * Build a WCP `remove_items` command.
 * @param {readonly (string | number)[]} items
 */
export function buildRemoveItems(items) {
  if (!Array.isArray(items)) {
    throw new TypeError("items must be an array of item IDs");
  }
  return {
    type: WcpMessageType.COMMAND,
    command: "remove_items",
    items: [...items],
  };
}

/**
 * Build a WCP `set_viewport_to` command.
 * @param {number | bigint} timestamp
 */
export function buildSetViewportTo(timestamp) {
  return {
    type: WcpMessageType.COMMAND,
    command: "set_viewport_to",
    timestamp: normalizeTimestamp(timestamp, "timestamp"),
  };
}

/**
 * Build a WCP `set_viewport_range` command.
 * @param {number | bigint} start
 * @param {number | bigint} end
 */
export function buildSetViewportRange(start, end) {
  return {
    type: WcpMessageType.COMMAND,
    command: "set_viewport_range",
    start: normalizeTimestamp(start, "start"),
    end: normalizeTimestamp(end, "end"),
  };
}

/**
 * Build a WCP `set_cursor` command (Surfer / SV++.app / `sv::dap_wcp::WcpAdapter`).
 * @param {number | bigint} timestamp
 */
export function buildSetCursor(timestamp) {
  return {
    type: WcpMessageType.COMMAND,
    command: "set_cursor",
    timestamp: normalizeTimestamp(timestamp, "timestamp"),
  };
}

/**
 * Build a WCP `highlight_cone` command for structural fanin/fanout cone cross-probing.
 *
 * Accepts either `(root, signals, options)` or `({ root, signals, direction?, color?, depth? })`.
 *
 * @param {string | { root: string, signals: readonly string[], direction?: "fanin" | "fanout" | "both", color?: string, depth?: number }} rootOrOpts
 * @param {readonly string[]} [signals]
 * @param {{ direction?: "fanin" | "fanout" | "both", color?: string, depth?: number }} [options]
 */
export function buildHighlightCone(rootOrOpts, signals, options = {}) {
  /** @type {string} */
  let root;
  /** @type {readonly string[]} */
  let sigList;
  /** @type {{ direction?: "fanin" | "fanout" | "both", color?: string, depth?: number }} */
  let opts;

  if (rootOrOpts && typeof rootOrOpts === "object") {
    root = String(rootOrOpts.root);
    sigList = rootOrOpts.signals;
    opts = rootOrOpts;
  } else {
    root = String(rootOrOpts);
    sigList = signals ?? [];
    opts = options ?? {};
  }

  if (!Array.isArray(sigList)) {
    throw new TypeError("signals must be an array of hierarchical signal paths");
  }

  /** @type {Record<string, unknown>} */
  const cmd = {
    type: WcpMessageType.COMMAND,
    command: "highlight_cone",
    root,
    signals: sigList.map((s) => String(s)),
    direction: opts.direction ?? "fanin",
  };
  if (typeof opts.color === "string" && opts.color.length > 0) {
    cmd.color = opts.color;
  }
  if (typeof opts.depth === "number") {
    cmd.depth = opts.depth;
  }
  return cmd;
}

/**
 * Build a WCP `add_markers` command.
 *
 * @param {readonly Array<{ time: number | bigint, name?: string, move_focus?: boolean, moveFocus?: boolean }>} markers
 */
export function buildAddMarkers(markers) {
  if (!Array.isArray(markers)) {
    throw new TypeError("markers must be an array");
  }
  return {
    type: WcpMessageType.COMMAND,
    command: "add_markers",
    markers: markers.map((m, idx) => {
      if (!m || typeof m !== "object") {
        throw new TypeError(`markers[${idx}] must be an object`);
      }
      /** @type {Record<string, unknown>} */
      const item = {
        time: normalizeTimestamp(m.time, `markers[${idx}].time`),
      };
      if (m.name !== undefined) {
        item.name = String(m.name);
      }
      const moveFocus = m.move_focus ?? m.moveFocus;
      if (moveFocus !== undefined) {
        item.move_focus = Boolean(moveFocus);
      }
      return item;
    }),
  };
}

/**
 * Build a WCP `focus_item` command.
 * @param {string | number} id
 */
export function buildFocusItem(id) {
  return {
    type: WcpMessageType.COMMAND,
    command: "focus_item",
    id,
  };
}

/**
 * Build a WCP `set_item_color` command.
 * @param {string | number} id
 * @param {string} color
 */
export function buildSetItemColor(id, color) {
  return {
    type: WcpMessageType.COMMAND,
    command: "set_item_color",
    id,
    color: String(color),
  };
}

/**
 * Build a WCP `load` command.
 * @param {string} source
 */
export function buildLoad(source) {
  return {
    type: WcpMessageType.COMMAND,
    command: "load",
    source: String(source),
  };
}

/** Build a WCP `clear` command. */
export function buildClear() {
  return {
    type: WcpMessageType.COMMAND,
    command: "clear",
  };
}

/** Build a WCP `shutdown` command. */
export function buildShutdown() {
  return {
    type: WcpMessageType.COMMAND,
    command: "shutdown",
  };
}

/**
 * Serialize a WCP message with the requested wire delimiter (`"\0"` for Surfer TCP, `"\n"` for JSONL).
 *
 * @param {Record<string, unknown>} message
 * @param {"\0" | "\n" | ""} [delimiter]
 * @returns {string}
 */
export function encodeWcpMessage(message, delimiter = "\0") {
  return `${JSON.stringify(message)}${delimiter}`;
}

/**
 * Parse and validate a single WCP JSON frame (string or parsed object).
 *
 * @param {string | Record<string, any>} raw
 * @returns {any}
 */
export function parseWcpMessage(raw) {
  /** @type {any} */
  let obj;
  if (typeof raw === "string") {
    const cleaned = raw.replace(/\0+$/g, "").trim();
    if (cleaned.length === 0) {
      throw new WcpProtocolError("E_EMPTY_FRAME", "empty WCP message frame", { raw });
    }
    try {
      obj = JSON.parse(cleaned);
    } catch (err) {
      throw new WcpProtocolError(
        "E_PARSE_ERROR",
        `invalid WCP JSON: ${err instanceof Error ? err.message : String(err)}`,
        { raw },
      );
    }
  } else if (raw && typeof raw === "object") {
    obj = raw;
  } else {
    throw new WcpProtocolError("E_INVALID_MESSAGE", "WCP message must be a JSON string or object", {
      raw,
    });
  }

  if (!obj || typeof obj !== "object" || typeof obj.type !== "string") {
    throw new WcpProtocolError("E_INVALID_MESSAGE", "WCP message missing string 'type'", {
      raw: obj,
    });
  }

  switch (obj.type) {
    case WcpMessageType.GREETING:
      if (typeof obj.version !== "string" || !Array.isArray(obj.commands)) {
        throw new WcpProtocolError(
          "E_INVALID_GREETING",
          "WCP greeting requires string 'version' and array 'commands'",
          { raw: obj },
        );
      }
      return {
        type: WcpMessageType.GREETING,
        version: obj.version,
        commands: obj.commands.map(/** @param {unknown} c */ (c) => String(c)),
      };

    case WcpMessageType.COMMAND:
      if (typeof obj.command !== "string" || obj.command.length === 0) {
        throw new WcpProtocolError(
          "E_INVALID_COMMAND",
          "WCP command requires non-empty string 'command'",
          { raw: obj },
        );
      }
      return { ...obj };

    case WcpMessageType.RESPONSE:
      if (typeof obj.command !== "string" || obj.command.length === 0) {
        throw new WcpProtocolError(
          "E_INVALID_RESPONSE",
          "WCP response requires non-empty string 'command'",
          { raw: obj },
        );
      }
      return { ...obj };

    case WcpMessageType.EVENT:
      if (typeof obj.event !== "string" || obj.event.length === 0) {
        throw new WcpProtocolError(
          "E_INVALID_EVENT",
          "WCP event requires non-empty string 'event'",
          { raw: obj },
        );
      }
      return { ...obj };

    case WcpMessageType.ERROR:
      return {
        type: WcpMessageType.ERROR,
        error: typeof obj.error === "string" ? obj.error : "unknown_error",
        arguments: Array.isArray(obj.arguments)
          ? obj.arguments.map(/** @param {unknown} a */ (a) => String(a))
          : [],
        message: typeof obj.message === "string" ? obj.message : "WCP server error",
      };

    default:
      throw new WcpProtocolError("E_UNKNOWN_TYPE", `unknown WCP message type '${obj.type}'`, {
        raw: obj,
      });
  }
}

/**
 * Parse a WCP server response frame, throwing `WcpProtocolError` on `type: "error"`
 * or non-response frames.
 *
 * @param {string | Record<string, any>} raw
 * @returns {any}
 */
export function parseWcpResponse(raw) {
  const msg = parseWcpMessage(raw);
  if (msg.type === WcpMessageType.ERROR) {
    throw new WcpProtocolError(msg.error, msg.message, {
      arguments: msg.arguments,
      raw: msg,
    });
  }
  if (msg.type !== WcpMessageType.RESPONSE) {
    throw new WcpProtocolError(
      "E_UNEXPECTED_MESSAGE",
      `expected WCP response, received '${msg.type}'`,
      { raw: msg },
    );
  }
  return msg;
}

/**
 * Pure-JSON Waveform Control Protocol (WCP) command builder, wire framer, and stream parser
 * compatible with Surfer, `SV++.app`, and `sv::dap_wcp::WcpAdapter`.
 */
export class WcpClient {
  /** @type {"\0" | "\n" | ""} */
  #delimiter;
  /** @type {string} */
  #version;
  /** @type {string[]} */
  #commands;
  /** @type {string} */
  #buffer = "";

  /**
   * @param {{
   *   delimiter?: "\0" | "\n" | "",
   *   version?: string,
   *   commands?: readonly string[],
   * }} [options]
   */
  constructor(options = {}) {
    this.#delimiter = options.delimiter ?? "\0";
    this.#version = options.version ?? WCP_VERSION;
    this.#commands = options.commands ? [...options.commands] : [...DEFAULT_WCP_COMMANDS];
  }

  /** @returns {"\0" | "\n" | ""} */
  get delimiter() {
    return this.#delimiter;
  }

  greeting() {
    return buildGreeting(this.#commands, this.#version);
  }

  getItemList() {
    return buildGetItemList();
  }

  /** @param {readonly (string | number)[]} ids */
  getItemInfo(ids) {
    return buildGetItemInfo(ids);
  }

  /** @param {readonly string[]} variables */
  addVariables(variables) {
    return buildAddVariables(variables);
  }

  /**
   * @param {string} scope
   * @param {boolean} [recursive]
   */
  addScope(scope, recursive = false) {
    return buildAddScope(scope, recursive);
  }

  /** @param {readonly (string | number)[]} items */
  removeItems(items) {
    return buildRemoveItems(items);
  }

  /** @param {number | bigint} timestamp */
  setViewportTo(timestamp) {
    return buildSetViewportTo(timestamp);
  }

  /**
   * @param {number | bigint} start
   * @param {number | bigint} end
   */
  setViewportRange(start, end) {
    return buildSetViewportRange(start, end);
  }

  /** @param {number | bigint} timestamp */
  setCursor(timestamp) {
    return buildSetCursor(timestamp);
  }

  /**
   * @param {string | { root: string, signals: readonly string[], direction?: "fanin" | "fanout" | "both", color?: string, depth?: number }} rootOrOpts
   * @param {readonly string[]} [signals]
   * @param {{ direction?: "fanin" | "fanout" | "both", color?: string, depth?: number }} [options]
   */
  highlightCone(rootOrOpts, signals, options) {
    return buildHighlightCone(rootOrOpts, signals, options);
  }

  /**
   * Convert an MCP `ConeSliceResult` directly into a WCP `highlight_cone` command.
   *
   * @param {{ root_path: string, nodes: ReadonlyArray<{ path: string }> }} cone
   * @param {{ direction?: "fanin" | "fanout" | "both", color?: string, depth?: number }} [options]
   */
  highlightConeFromSlice(cone, options = {}) {
    const signals = Array.isArray(cone?.nodes) ? cone.nodes.map((n) => n.path) : [];
    return buildHighlightCone(cone.root_path, signals, options);
  }

  /** @param {readonly Array<{ time: number | bigint, name?: string, move_focus?: boolean, moveFocus?: boolean }>} markers */
  addMarkers(markers) {
    return buildAddMarkers(markers);
  }

  /** @param {string | number} id */
  focusItem(id) {
    return buildFocusItem(id);
  }

  /**
   * @param {string | number} id
   * @param {string} color
   */
  setItemColor(id, color) {
    return buildSetItemColor(id, color);
  }

  /** @param {string} source */
  load(source) {
    return buildLoad(source);
  }

  clear() {
    return buildClear();
  }

  shutdown() {
    return buildShutdown();
  }

  /**
   * Encode a WCP command/message using this client's configured wire delimiter.
   *
   * @param {Record<string, unknown>} message
   * @param {"\0" | "\n" | ""} [delimiter]
   * @returns {string}
   */
  encode(message, delimiter = this.#delimiter) {
    return encodeWcpMessage(message, delimiter);
  }

  /**
   * Parse any WCP message frame (greeting, command, response, event, or error).
   *
   * @param {string | Record<string, any>} raw
   */
  parseMessage(raw) {
    return parseWcpMessage(raw);
  }

  /**
   * Parse a WCP response frame, throwing `WcpProtocolError` if the frame is a WCP error
   * or not a `response`.
   *
   * @param {string | Record<string, any>} raw
   */
  parseResponse(raw) {
    return parseWcpResponse(raw);
  }

  /**
   * Feed an arbitrary TCP/stdio chunk (supporting both `"\0"` and `"\n"` delimiters)
   * and return all complete parsed WCP messages.
   *
   * @param {string | Uint8Array} chunk
   * @returns {any[]}
   */
  feed(chunk) {
    const text =
      typeof chunk === "string" ? chunk : new TextDecoder("utf-8").decode(chunk);
    this.#buffer += text;

    /** @type {any[]} */
    const messages = [];
    let start = 0;
    for (let i = 0; i < this.#buffer.length; i++) {
      const ch = this.#buffer[i];
      if (ch === "\0" || ch === "\n") {
        const frame = this.#buffer.slice(start, i).trim();
        start = i + 1;
        if (frame.length > 0) {
          messages.push(parseWcpMessage(frame));
        }
      }
    }
    this.#buffer = this.#buffer.slice(start);
    return messages;
  }

  /** Clear any buffered partial frame bytes. */
  resetBuffer() {
    this.#buffer = "";
  }
}

/** Ergonomic alias for `WcpClient`. */
export const WcpCodec = WcpClient;
