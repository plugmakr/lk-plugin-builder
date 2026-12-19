/**
 * LoopKit Creator — project spec v1: module registry + validator + compiler.
 *
 * Pure ESM with no Node or browser APIs so the same file is imported by the
 * functions server (authoritative validation) and the editor (pre-flight).
 *
 * Contract notes
 * - The kit's schemas/project-v1.schema.json checks shape; this module adds the
 *   semantic checks (allow-list, ports, ranges, cycles, GUI bindings).
 * - Numeric bounds for stereoDelay MUST match
 *   creator/dsp/include/lk/creator_delay.h (enforced by creator-spec.test.mjs).
 * - Retired parameter IDs are never reused for a different meaning; bump the
 *   module version instead.
 */

export const SCHEMA_VERSION = 1;
export const CATALOG_VERSION = '0.1.0';

export const LIMITS = Object.freeze({
  maxNodes: 128,
  maxConnections: 256,
  maxControls: 256,
  maxAssets: 128,
  maxParamsPerNode: 64,
  guiWidth: [200, 2400],
  guiHeight: [120, 1600],
  stringValueMaxLength: 128,
});

export const ID_PATTERN = /^[A-Za-z][A-Za-z0-9_-]{0,63}$/;
export const UUID_PATTERN = /^[0-9a-f]{8}-[0-9a-f]{4}-[1-8][0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/i;
export const SHA256_PATTERN = /^[a-f0-9]{64}$/;
export const VERSION_PATTERN = /^[0-9]+\.[0-9]+\.[0-9]+$/;

/** Parameter types → the GUI control kinds allowed to bind to them. */
export const CONTROL_BINDINGS = Object.freeze({
  knob: 'number',
  slider: 'number',
  switch: 'boolean',
  select: 'string',
});

/**
 * Module registry v1. Every descriptor is frozen; key order is the
 * canonical parameter order used when generating code.
 */
export const MODULES = Object.freeze({
  audioInput: Object.freeze({
    version: 1,
    role: 'input',
    inputs: Object.freeze([]),
    outputs: Object.freeze([Object.freeze({ name: 'out', type: 'audio', channels: 2 })]),
    params: Object.freeze({}),
  }),
  audioOutput: Object.freeze({
    version: 1,
    role: 'output',
    inputs: Object.freeze([Object.freeze({ name: 'in', type: 'audio', channels: 2 })]),
    outputs: Object.freeze([]),
    params: Object.freeze({}),
  }),
  stereoDelay: Object.freeze({
    version: 1,
    role: 'effect',
    inputs: Object.freeze([Object.freeze({ name: 'in', type: 'audio', channels: 2 })]),
    outputs: Object.freeze([Object.freeze({ name: 'out', type: 'audio', channels: 2 })]),
    // Bounds mirrored in creator_delay.h — keep both in sync.
    params: Object.freeze({
      timeMs: Object.freeze({ type: 'number', min: 1, max: 2000, default: 375, unit: 'ms', smoothMs: 20 }),
      feedback: Object.freeze({ type: 'number', min: 0, max: 0.95, default: 0.35, unit: '', smoothMs: 20 }),
      mix: Object.freeze({ type: 'number', min: 0, max: 1, default: 0.25, unit: '', smoothMs: 20 }),
      bypass: Object.freeze({ type: 'boolean', default: false }),
    }),
  }),
  // ── Effect modules below: every one has { name, min, max, default, type }
  // mirrored 1:1 (same order, same bounds) in creator/dsp/src/creator_chain.cpp
  // ParamDef tables. creator/wasm/creator-dsp.test.mjs compares the native
  // binary's --dump-registry against this object and fails on any drift.
  toneEQ: Object.freeze({
    version: 1,
    role: 'effect',
    inputs: Object.freeze([Object.freeze({ name: 'in', type: 'audio', channels: 2 })]),
    outputs: Object.freeze([Object.freeze({ name: 'out', type: 'audio', channels: 2 })]),
    params: Object.freeze({
      lowDb: Object.freeze({ type: 'number', min: -18, max: 18, default: 0, unit: 'dB', smoothMs: 20 }),
      midDb: Object.freeze({ type: 'number', min: -18, max: 18, default: 0, unit: 'dB', smoothMs: 20 }),
      midFreq: Object.freeze({ type: 'number', min: 200, max: 6000, default: 1000, unit: 'Hz', smoothMs: 20 }),
      highDb: Object.freeze({ type: 'number', min: -18, max: 18, default: 0, unit: 'dB', smoothMs: 20 }),
      bypass: Object.freeze({ type: 'boolean', default: false }),
    }),
  }),
  lowPass: Object.freeze({
    version: 1,
    role: 'effect',
    inputs: Object.freeze([Object.freeze({ name: 'in', type: 'audio', channels: 2 })]),
    outputs: Object.freeze([Object.freeze({ name: 'out', type: 'audio', channels: 2 })]),
    params: Object.freeze({
      cutoffHz: Object.freeze({ type: 'number', min: 20, max: 20000, default: 8000, unit: 'Hz', smoothMs: 20 }),
      resonance: Object.freeze({ type: 'number', min: 0.5, max: 12, default: 0.707, unit: '', smoothMs: 20 }),
      bypass: Object.freeze({ type: 'boolean', default: false }),
    }),
  }),
  saturator: Object.freeze({
    version: 1,
    role: 'effect',
    inputs: Object.freeze([Object.freeze({ name: 'in', type: 'audio', channels: 2 })]),
    outputs: Object.freeze([Object.freeze({ name: 'out', type: 'audio', channels: 2 })]),
    params: Object.freeze({
      driveDb: Object.freeze({ type: 'number', min: 0, max: 30, default: 6, unit: 'dB', smoothMs: 20 }),
      tone: Object.freeze({ type: 'number', min: 0, max: 1, default: 0.5, unit: '', smoothMs: 20 }),
      mix: Object.freeze({ type: 'number', min: 0, max: 1, default: 1, unit: '', smoothMs: 20 }),
      bypass: Object.freeze({ type: 'boolean', default: false }),
    }),
  }),
  compressor: Object.freeze({
    version: 1,
    role: 'effect',
    inputs: Object.freeze([Object.freeze({ name: 'in', type: 'audio', channels: 2 })]),
    outputs: Object.freeze([Object.freeze({ name: 'out', type: 'audio', channels: 2 })]),
    params: Object.freeze({
      thresholdDb: Object.freeze({ type: 'number', min: -60, max: 0, default: -18, unit: 'dB', smoothMs: 20 }),
      ratio: Object.freeze({ type: 'number', min: 1, max: 20, default: 4, unit: ':1', smoothMs: 20 }),
      attackMs: Object.freeze({ type: 'number', min: 0.1, max: 100, default: 10, unit: 'ms', smoothMs: 20 }),
      releaseMs: Object.freeze({ type: 'number', min: 5, max: 2000, default: 120, unit: 'ms', smoothMs: 20 }),
      makeupDb: Object.freeze({ type: 'number', min: 0, max: 24, default: 0, unit: 'dB', smoothMs: 20 }),
      bypass: Object.freeze({ type: 'boolean', default: false }),
    }),
  }),
  limiter: Object.freeze({
    version: 1,
    role: 'effect',
    inputs: Object.freeze([Object.freeze({ name: 'in', type: 'audio', channels: 2 })]),
    outputs: Object.freeze([Object.freeze({ name: 'out', type: 'audio', channels: 2 })]),
    params: Object.freeze({
      ceilingDb: Object.freeze({ type: 'number', min: -12, max: 0, default: -0.3, unit: 'dB', smoothMs: 20 }),
      releaseMs: Object.freeze({ type: 'number', min: 10, max: 1000, default: 80, unit: 'ms', smoothMs: 20 }),
      bypass: Object.freeze({ type: 'boolean', default: false }),
    }),
  }),
  reverb: Object.freeze({
    version: 1,
    role: 'effect',
    inputs: Object.freeze([Object.freeze({ name: 'in', type: 'audio', channels: 2 })]),
    outputs: Object.freeze([Object.freeze({ name: 'out', type: 'audio', channels: 2 })]),
    params: Object.freeze({
      size: Object.freeze({ type: 'number', min: 0, max: 1, default: 0.6, unit: '', smoothMs: 20 }),
      decay: Object.freeze({ type: 'number', min: 0, max: 0.95, default: 0.6, unit: '', smoothMs: 20 }),
      damping: Object.freeze({ type: 'number', min: 0, max: 1, default: 0.4, unit: '', smoothMs: 20 }),
      predelayMs: Object.freeze({ type: 'number', min: 0, max: 200, default: 20, unit: 'ms', smoothMs: 20 }),
      mix: Object.freeze({ type: 'number', min: 0, max: 1, default: 0.25, unit: '', smoothMs: 20 }),
      bypass: Object.freeze({ type: 'boolean', default: false }),
    }),
  }),
  chorus: Object.freeze({
    version: 1,
    role: 'effect',
    inputs: Object.freeze([Object.freeze({ name: 'in', type: 'audio', channels: 2 })]),
    outputs: Object.freeze([Object.freeze({ name: 'out', type: 'audio', channels: 2 })]),
    params: Object.freeze({
      rateHz: Object.freeze({ type: 'number', min: 0.05, max: 8, default: 0.6, unit: 'Hz', smoothMs: 20 }),
      depthMs: Object.freeze({ type: 'number', min: 0, max: 20, default: 6, unit: 'ms', smoothMs: 20 }),
      mix: Object.freeze({ type: 'number', min: 0, max: 1, default: 0.4, unit: '', smoothMs: 20 }),
      bypass: Object.freeze({ type: 'boolean', default: false }),
    }),
  }),
  widener: Object.freeze({
    version: 1,
    role: 'effect',
    inputs: Object.freeze([Object.freeze({ name: 'in', type: 'audio', channels: 2 })]),
    outputs: Object.freeze([Object.freeze({ name: 'out', type: 'audio', channels: 2 })]),
    params: Object.freeze({
      width: Object.freeze({ type: 'number', min: 0, max: 2, default: 1.4, unit: '', smoothMs: 20 }),
      mix: Object.freeze({ type: 'number', min: 0, max: 1, default: 1, unit: '', smoothMs: 20 }),
      bypass: Object.freeze({ type: 'boolean', default: false }),
    }),
  }),
  bitCrusher: Object.freeze({
    version: 1,
    role: 'effect',
    inputs: Object.freeze([Object.freeze({ name: 'in', type: 'audio', channels: 2 })]),
    outputs: Object.freeze([Object.freeze({ name: 'out', type: 'audio', channels: 2 })]),
    params: Object.freeze({
      bits: Object.freeze({ type: 'number', min: 2, max: 16, default: 8, unit: 'bit', smoothMs: 20 }),
      downsample: Object.freeze({ type: 'number', min: 1, max: 64, default: 8, unit: 'x', smoothMs: 20 }),
      mix: Object.freeze({ type: 'number', min: 0, max: 1, default: 1, unit: '', smoothMs: 20 }),
      bypass: Object.freeze({ type: 'boolean', default: false }),
    }),
  }),
  noiseGate: Object.freeze({
    version: 1,
    role: 'effect',
    inputs: Object.freeze([Object.freeze({ name: 'in', type: 'audio', channels: 2 })]),
    outputs: Object.freeze([Object.freeze({ name: 'out', type: 'audio', channels: 2 })]),
    params: Object.freeze({
      thresholdDb: Object.freeze({ type: 'number', min: -80, max: 0, default: -45, unit: 'dB', smoothMs: 20 }),
      rangeDb: Object.freeze({ type: 'number', min: 0, max: 80, default: 40, unit: 'dB', smoothMs: 20 }),
      attackMs: Object.freeze({ type: 'number', min: 0.1, max: 50, default: 2, unit: 'ms', smoothMs: 20 }),
      releaseMs: Object.freeze({ type: 'number', min: 10, max: 1000, default: 150, unit: 'ms', smoothMs: 20 }),
      bypass: Object.freeze({ type: 'boolean', default: false }),
    }),
  }),
  tremolo: Object.freeze({
    version: 1,
    role: 'effect',
    inputs: Object.freeze([Object.freeze({ name: 'in', type: 'audio', channels: 2 })]),
    outputs: Object.freeze([Object.freeze({ name: 'out', type: 'audio', channels: 2 })]),
    params: Object.freeze({
      rateHz: Object.freeze({ type: 'number', min: 0.1, max: 20, default: 4, unit: 'Hz', smoothMs: 20 }),
      depth: Object.freeze({ type: 'number', min: 0, max: 1, default: 0.5, unit: '', smoothMs: 20 }),
      spread: Object.freeze({ type: 'boolean', default: false }),
      bypass: Object.freeze({ type: 'boolean', default: false }),
    }),
  }),
});

/**
 * Effect module codes shared with the WASM bridge / C++ ModuleCode enum in
 * creator/dsp/include/lk/creator_chain.h. Asserted by creator-dsp.test.mjs.
 */
export const MODULE_CODES = Object.freeze({
  stereoDelay: 1,
  toneEQ: 2,
  lowPass: 3,
  saturator: 4,
  compressor: 5,
  limiter: 6,
  reverb: 7,
  chorus: 8,
  widener: 9,
  bitCrusher: 10,
  noiseGate: 11,
  tremolo: 12,
});

export const EFFECT_MODULES = Object.freeze(Object.keys(MODULE_CODES));

/** Canonical parameter order for a module (same order as the C++ ParamDef table). */
export function paramNames(moduleId) {
  const mod = Object.hasOwn(MODULES, moduleId) ? MODULES[moduleId] : null;
  return mod ? Object.keys(mod.params) : [];
}

export const DEFAULT_MODULE_VERSION = Object.fromEntries(
  Object.entries(MODULES).map(([key, m]) => [key, m.version]),
);

const isPlainObject = (v) => v !== null && typeof v === 'object' && !Array.isArray(v);

const describeType = (v) => (v === null ? 'null' : Array.isArray(v) ? 'array' : typeof v);

/**
 * Validate and compile a project spec.
 * @param {unknown} input parsed JSON (untrusted)
 * @returns {{ ok: boolean, errors: Array<{path: string, code: string, message: string}>, compiled: object|null }}
 */
export function validateProject(input) {
  const errors = [];
  const err = (path, code, message) => {
    if (errors.length < 200) errors.push({ path, code, message });
  };
  const fail = () => ({ ok: false, errors, compiled: null });

  if (!isPlainObject(input)) {
    err('$', 'invalid_type', `Project must be an object, got ${describeType(input)}.`);
    return fail();
  }

  if (input.schemaVersion !== SCHEMA_VERSION) {
    err('schemaVersion', 'unsupported_schema', `schemaVersion must be ${SCHEMA_VERSION}.`);
  }
  if (input.catalogVersion !== CATALOG_VERSION) {
    err('catalogVersion', 'unsupported_catalog', `catalogVersion must be ${CATALOG_VERSION}.`);
  }

  // ---- plugin identity ----
  const plugin = input.plugin;
  if (!isPlainObject(plugin)) {
    err('plugin', 'invalid_type', 'plugin must be an object.');
  } else {
    rejectUnknown(err, 'plugin', plugin, ['identity', 'name', 'vendor', 'version', 'kind', 'channels']);
    if (typeof plugin.identity !== 'string' || !UUID_PATTERN.test(plugin.identity)) {
      err('plugin.identity', 'invalid_identity', 'plugin.identity must be a UUID.');
    }
    checkText(err, 'plugin.name', plugin.name, 1, 120);
    checkText(err, 'plugin.vendor', plugin.vendor, 1, 120);
    if (typeof plugin.version !== 'string' || !VERSION_PATTERN.test(plugin.version)) {
      err('plugin.version', 'invalid_version', 'plugin.version must be MAJOR.MINOR.PATCH.');
    }
    if (plugin.kind !== 'effect') {
      err('plugin.kind', 'unsupported_kind', `kind "${String(plugin.kind)}" is not supported by catalog ${CATALOG_VERSION}; only "effect" is.`);
    }
    if (plugin.channels !== 2) {
      err('plugin.channels', 'unsupported_channels', `channels "${String(plugin.channels)}" is not supported by catalog ${CATALOG_VERSION}; only stereo (2) is.`);
    }
  }

  // ---- assets ----
  const assets = [];
  if (!Array.isArray(input.assets)) {
    err('assets', 'invalid_type', 'assets must be an array.');
  } else if (input.assets.length > LIMITS.maxAssets) {
    err('assets', 'too_many', `At most ${LIMITS.maxAssets} assets are allowed.`);
  } else {
    const seenAsset = new Set();
    input.assets.forEach((a, i) => {
      const p = `assets[${i}]`;
      if (!isPlainObject(a)) return err(p, 'invalid_type', 'Asset must be an object.');
      if (typeof a.id !== 'string' || !UUID_PATTERN.test(a.id)) err(`${p}.id`, 'invalid_id', 'Asset id must be a UUID.');
      else if (seenAsset.has(a.id)) err(`${p}.id`, 'duplicate_asset', `Asset id ${a.id} is repeated.`);
      else seenAsset.add(a.id);
      if (typeof a.sha256 !== 'string' || !SHA256_PATTERN.test(a.sha256)) err(`${p}.sha256`, 'invalid_sha256', 'Asset sha256 must be 64 lowercase hex characters.');
      const extra = Object.keys(a).filter((k) => k !== 'id' && k !== 'sha256');
      if (extra.length) err(p, 'unknown_field', `Unknown asset field(s): ${extra.join(', ')}.`);
      assets.push({ id: a.id, sha256: a.sha256 });
    });
  }

  // ---- nodes ----
  const nodeById = new Map();
  const resolved = new Map();
  if (!Array.isArray(input.nodes) || input.nodes.length < 1) {
    err('nodes', 'invalid_type', 'nodes must be a non-empty array.');
  } else if (input.nodes.length > LIMITS.maxNodes) {
    err('nodes', 'too_many', `At most ${LIMITS.maxNodes} nodes are allowed.`);
  } else {
    input.nodes.forEach((n, i) => {
      const p = `nodes[${i}]`;
      if (!isPlainObject(n)) return err(p, 'invalid_type', 'Node must be an object.');
      rejectUnknown(err, p, n, ['id', 'module', 'version', 'params']);
      if (typeof n.id !== 'string' || !ID_PATTERN.test(n.id)) {
        err(`${p}.id`, 'invalid_id', 'Node id must match [A-Za-z][A-Za-z0-9_-]{0,63}.');
      } else if (nodeById.has(n.id)) {
        err(`${p}.id`, 'duplicate_node', `Node id "${n.id}" is repeated.`);
      }
      const mod = typeof n.module === 'string' && Object.hasOwn(MODULES, n.module) ? MODULES[n.module] : undefined;
      if (!mod) {
        err(`${p}.module`, 'unknown_module', `Module "${String(n.module)}" is not in catalog ${CATALOG_VERSION}.`);
        return;
      }
      if (n.version !== mod.version) {
        err(`${p}.version`, 'unsupported_module_version', `Module ${n.module} is at version ${mod.version} in this catalog.`);
      }
      if (!isPlainObject(n.params)) {
        err(`${p}.params`, 'invalid_type', 'params must be an object.');
        return;
      }
      const keys = Object.keys(n.params);
      if (keys.length > LIMITS.maxParamsPerNode) err(`${p}.params`, 'too_many', `At most ${LIMITS.maxParamsPerNode} params per node.`);
      const values = {};
      for (const [paramName, schema] of Object.entries(mod.params)) values[paramName] = schema.default;
      for (const key of keys) {
        const ps = Object.hasOwn(mod.params, key) ? mod.params[key] : undefined;
        const pp = `${p}.params.${key}`;
        if (!ps) {
          err(pp, 'unknown_param', `Module ${n.module} has no parameter "${key}".`);
          continue;
        }
        const v = n.params[key];
        if (ps.type === 'number') {
          if (typeof v !== 'number' || !Number.isFinite(v)) {
            err(pp, 'invalid_param_type', `${n.module}.${key} must be a finite number.`);
          } else if (v < ps.min || v > ps.max) {
            err(pp, 'param_out_of_range', `${n.module}.${key}=${v} is outside [${ps.min}, ${ps.max}].`);
          } else {
            values[key] = v;
          }
        } else if (ps.type === 'boolean') {
          if (typeof v !== 'boolean') err(pp, 'invalid_param_type', `${n.module}.${key} must be a boolean.`);
          else values[key] = v;
        } else if (ps.type === 'string') {
          if (typeof v !== 'string' || v.length > LIMITS.stringValueMaxLength) {
            err(pp, 'invalid_param_type', `${n.module}.${key} must be a string of at most ${LIMITS.stringValueMaxLength} characters.`);
          } else if (ps.enum && !ps.enum.includes(v)) {
            err(pp, 'param_not_allowed', `${n.module}.${key} must be one of: ${ps.enum.join(', ')}.`);
          } else {
            values[key] = v;
          }
        }
      }
      if (typeof n.id === 'string' && ID_PATTERN.test(n.id) && !nodeById.has(n.id)) {
        nodeById.set(n.id, { module: n.module, version: n.version, mod });
        resolved.set(n.id, values);
      }
    });
  }

  // ---- connections ----
  const incoming = new Map(); // "node:port" -> from
  const outgoing = new Map(); // "node:port" -> to
  const edges = new Map(); // node -> Set(node)
  if (!Array.isArray(input.connections)) {
    err('connections', 'invalid_type', 'connections must be an array.');
  } else if (input.connections.length > LIMITS.maxConnections) {
    err('connections', 'too_many', `At most ${LIMITS.maxConnections} connections are allowed.`);
  } else {
    input.connections.forEach((c, i) => {
      const p = `connections[${i}]`;
      if (!isPlainObject(c) || !isPlainObject(c.from) || !isPlainObject(c.to)) {
        return err(p, 'invalid_type', 'Connection must have { from:{node,port}, to:{node,port} }.');
      }
      const { from, to } = c;
      rejectUnknown(err, `${p}.from`, from, ['node', 'port']);
      rejectUnknown(err, `${p}.to`, to, ['node', 'port']);
      rejectUnknown(err, p, c, ['from', 'to']);
      const s = nodeById.get(from.node);
      const d = nodeById.get(to.node);
      if (!s) return err(`${p}.from.node`, 'unknown_node', `Unknown source node "${String(from.node)}".`);
      if (!d) return err(`${p}.to.node`, 'unknown_node', `Unknown destination node "${String(to.node)}".`);
      const outPort = s.mod.outputs.find((x) => x.name === from.port);
      const inPort = d.mod.inputs.find((x) => x.name === to.port);
      if (!outPort) return err(`${p}.from.port`, 'unknown_port', `Module ${s.module} has no output "${String(from.port)}".`);
      if (!inPort) return err(`${p}.to.port`, 'unknown_port', `Module ${d.module} has no input "${String(to.port)}".`);
      if (outPort.type !== inPort.type || outPort.channels !== inPort.channels) {
        return err(p, 'incompatible_ports', `Cannot connect ${s.module}.${outPort.name} to ${d.module}.${inPort.name}.`);
      }
      const fromKey = `${from.node}:${from.port}`;
      const toKey = `${to.node}:${to.port}`;
      // Record the edge even when a wiring rule rejects it, so cycle detection
      // still reports the loop rather than only the duplicate-port error.
      if (!edges.has(from.node)) edges.set(from.node, new Set());
      edges.get(from.node).add(to.node);
      if (outgoing.has(fromKey)) return err(p, 'fan_out_unsupported', `Output ${fromKey} is already connected; fan-out is not supported in catalog ${CATALOG_VERSION}.`);
      if (incoming.has(toKey)) return err(p, 'input_already_connected', `Input ${toKey} is already connected.`);
      outgoing.set(fromKey, toKey);
      incoming.set(toKey, fromKey);
    });
  }

  // ---- graph semantics ----
  const inputs = [...nodeById].filter(([, n]) => n.mod.role === 'input').map(([id]) => id);
  const outputs = [...nodeById].filter(([, n]) => n.mod.role === 'output').map(([id]) => id);
  if (nodeById.size) {
    if (inputs.length !== 1) err('nodes', 'input_count', `An effect project needs exactly one audio input node; found ${inputs.length}.`);
    if (outputs.length !== 1) err('nodes', 'output_count', `A project needs exactly one audio output node; found ${outputs.length}.`);
  }

  // Cycle detection (Kahn). A cycle anywhere is an error: feedback belongs in
  // the dedicated delay module, not in the graph wiring.
  let order = [];
  if (nodeById.size) {
    const indeg = new Map([...nodeById.keys()].map((id) => [id, 0]));
    for (const [, set] of edges) for (const t of set) indeg.set(t, (indeg.get(t) || 0) + 1);
    const queue = [...indeg].filter(([, d]) => d === 0).map(([id]) => id).sort();
    while (queue.length) {
      const id = queue.shift();
      order.push(id);
      for (const t of edges.get(id) || []) {
        indeg.set(t, indeg.get(t) - 1);
        if (indeg.get(t) === 0) queue.push(t);
      }
    }
    if (order.length !== nodeById.size) {
      err('connections', 'cycle', 'The graph contains a cycle. Use the stereoDelay feedback parameter instead of wiring a loop.');
      order = [];
    }
  }

  // Reachability: every node must carry audio from the input to the output.
  if (order.length && inputs.length === 1 && outputs.length === 1) {
    const walk = (start, next) => {
      const seen = new Set([start]);
      const stack = [start];
      while (stack.length) {
        const id = stack.pop();
        for (const t of next(id)) if (!seen.has(t)) { seen.add(t); stack.push(t); }
      }
      return seen;
    };
    const forward = walk(inputs[0], (id) => edges.get(id) || []);
    const reverse = new Map();
    for (const [a, set] of edges) for (const b of set) {
      if (!reverse.has(b)) reverse.set(b, new Set());
      reverse.get(b).add(a);
    }
    const backward = walk(outputs[0], (id) => reverse.get(id) || []);
    for (const id of nodeById.keys()) {
      if (!forward.has(id)) err(`nodes.${id}`, 'node_unreachable', `Node "${id}" is not reachable from the audio input.`);
      else if (!backward.has(id)) err(`nodes.${id}`, 'node_dangles', `Node "${id}" does not lead to the audio output.`);
    }
  }

  // ---- gui ----
  const gui = input.gui;
  let guiInfo = null;
  if (!isPlainObject(gui)) {
    err('gui', 'invalid_type', 'gui must be an object.');
  } else {
    const wOk = Number.isInteger(gui.width) && gui.width >= LIMITS.guiWidth[0] && gui.width <= LIMITS.guiWidth[1];
    const hOk = Number.isInteger(gui.height) && gui.height >= LIMITS.guiHeight[0] && gui.height <= LIMITS.guiHeight[1];
    if (!wOk) err('gui.width', 'out_of_range', `gui.width must be an integer in [${LIMITS.guiWidth.join(', ')}].`);
    if (!hOk) err('gui.height', 'out_of_range', `gui.height must be an integer in [${LIMITS.guiHeight.join(', ')}].`);
    if (!Array.isArray(gui.controls)) {
      err('gui.controls', 'invalid_type', 'gui.controls must be an array.');
    } else if (gui.controls.length > LIMITS.maxControls) {
      err('gui.controls', 'too_many', `At most ${LIMITS.maxControls} controls are allowed.`);
    } else {
      const seenControl = new Set();
      gui.controls.forEach((c, i) => {
        const p = `gui.controls[${i}]`;
        if (!isPlainObject(c)) return err(p, 'invalid_type', 'Control must be an object.');
        rejectUnknown(err, p, c, ['id', 'kind', 'label', 'x', 'y', 'width', 'height', 'node', 'param']);
        if (typeof c.id !== 'string' || !ID_PATTERN.test(c.id)) err(`${p}.id`, 'invalid_id', 'Control id must match [A-Za-z][A-Za-z0-9_-]{0,63}.');
        else if (seenControl.has(c.id)) err(`${p}.id`, 'duplicate_control', `Control id "${c.id}" is repeated.`);
        else seenControl.add(c.id);
        if (typeof c.label !== 'string' || c.label.length > 64) err(`${p}.label`, 'invalid_label', 'label must be a string of at most 64 characters.');
        const binding = CONTROL_BINDINGS[c.kind];
        if (!binding) {
          err(`${p}.kind`, 'unknown_control_kind', `Control kind "${String(c.kind)}" is not supported.`);
        }
        for (const k of ['x', 'y', 'width', 'height']) {
          const min = k === 'x' || k === 'y' ? 0 : 16;
          if (!Number.isInteger(c[k]) || c[k] < min) err(`${p}.${k}`, 'invalid_geometry', `${k} must be an integer >= ${min}.`);
        }
        if (Number.isInteger(c.x) && Number.isInteger(c.width) && wOk && c.x + c.width > gui.width) {
          err(p, 'control_out_of_bounds', `Control "${String(c.id)}" extends past the GUI width (${c.x}+${c.width} > ${gui.width}).`);
        }
        if (Number.isInteger(c.y) && Number.isInteger(c.height) && hOk && c.y + c.height > gui.height) {
          err(p, 'control_out_of_bounds', `Control "${String(c.id)}" extends past the GUI height (${c.y}+${c.height} > ${gui.height}).`);
        }
        const target = nodeById.get(c.node);
        if (!target) return err(`${p}.node`, 'unknown_node', `Control "${String(c.id)}" targets unknown node "${String(c.node)}".`);
        const ps = Object.hasOwn(target.mod.params, c.param) ? target.mod.params[c.param] : undefined;
        if (!ps) return err(`${p}.param`, 'unknown_param', `Control "${String(c.id)}" targets unknown parameter "${String(c.param)}" on ${target.module}.`);
        if (binding && binding !== ps.type) {
          err(p, 'control_type_mismatch', `A ${c.kind} control cannot bind to ${target.module}.${c.param} (${ps.type}).`);
        }
      });
      guiInfo = { width: gui.width, height: gui.height, controls: gui.controls.map((c) => ({ ...c })) };
    }
  }

  // Unknown top-level fields are rejected (mirrors additionalProperties:false).
  const topAllowed = new Set(['schemaVersion', 'catalogVersion', 'plugin', 'nodes', 'connections', 'gui', 'assets']);
  for (const k of Object.keys(input)) if (!topAllowed.has(k)) err(k, 'unknown_field', `Unknown top-level field "${k}".`);

  if (errors.length) return fail();

  const compiled = {
    schemaVersion: SCHEMA_VERSION,
    catalogVersion: CATALOG_VERSION,
    plugin: { ...plugin },
    order,
    inputNode: inputs[0],
    outputNode: outputs[0],
    nodes: order.map((id) => {
      const n = nodeById.get(id);
      return { id, module: n.module, version: n.version, params: resolved.get(id) };
    }),
    connections: input.connections.map((c) => ({ from: { ...c.from }, to: { ...c.to } })),
    gui: guiInfo,
    assets,
  };
  return { ok: true, errors, compiled };
}

function checkText(err, path, value, min, max) {
  if (typeof value !== 'string' || value.length < min || value.length > max) {
    err(path, 'invalid_text', `${path.split('.').pop()} must be a string of ${min}-${max} characters.`);
  }
}

function rejectUnknown(err, path, obj, allowed) {
  const ok = new Set(allowed);
  for (const k of Object.keys(obj)) {
    if (!ok.has(k)) err(`${path}.${k}`, 'unknown_field', `Unknown field "${k}".`);
  }
}

/**
 * Canonical JSON (sorted keys, no whitespace) used for revision content hashes.
 * Keep in sync with the SQL side: sha256 hex of this string.
 */
export function canonicalJson(value) {
  if (value === null || typeof value !== 'object') return JSON.stringify(value);
  if (Array.isArray(value)) return `[${value.map(canonicalJson).join(',')}]`;
  const keys = Object.keys(value).sort();
  return `{${keys.map((k) => `${JSON.stringify(k)}:${canonicalJson(value[k])}`).join(',')}}`;
}
