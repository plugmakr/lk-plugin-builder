#!/usr/bin/env node
/**
 * LoopKit Creator — native plugin exporter (Windows VST3, macOS VST3 + AUv2).
 *
 * Usage:
 *   node tools/export-plugin.mjs <project.json> <outDir> [options]
 *
 * Options:
 *   --target win|mac        Target platform (default: host platform)
 *   --no-build              Generate sources/CMake only; do not invoke CMake
 *   --build-dir <dir>       Where the generated CMake tree + build lives
 *                           (default: <outDir>/build-<slug>)
 *   --sdk <vst3sdkDir>      Pinned Steinberg VST3 SDK location
 *                           (default: $LK_VST3SDK_DIR or ~/lk-creator-cache/vst3sdk)
 *   --arch universal|native macOS architectures (default: universal)
 *   --generator <name>      CMake generator override (default: "Visual Studio 17 2022"
 *                           on Windows, "Xcode" on macOS; Ninja also works on Windows)
 *
 * What it does
 *   1. Validates the project spec with the authoritative validator (tools/creatorSpec.mjs,
 *      a copy of server/functions-server/creatorSpec.mjs from lk-live).
 *   2. Generates a self-contained CMake project in <buildDir>/: generated C++ config
 *      header (lk_generated_config.h), wrapper.cpp, copies of the DSP core sources,
 *      CMakeLists.txt bound to the pinned Steinberg VST3 SDK (tag v3.8.1_build_84),
 *      an AUv2 Info.plist on macOS, and a copy of the project document.
 *   3. On Windows: configures + builds `<Name>.vst3` with MSVC x64 (Release) via the
 *      SDK's smtg_add_vst3plugin, copies it to <outDir>/<Name>.vst3.
 *   4. On macOS: configures with the Xcode generator, builds `<Name>.vst3` AND
 *      `<Name>.component` (AUv2 via the SDK's SMTG_AddVST3AuV2.cmake module — a thin
 *      wrapper that loads `Contents/Resources/plugin.vst3`), embeds the VST3 bundle
 *      inside the AU component so it is self-contained, copies both to <outDir>.
 *   5. Writes <outDir>/<slug>.export.json.
 *
 * No JUCE, no VSTGUI, no VSTGUI-dependent SDK samples.
 *
 * Environment overrides:
 *   LK_VST3SDK_DIR    cached vst3sdk path
 *   LK_VST3SDK_TAG    SDK git tag to clone if missing (default v3.8.1_build_84)
 *   LK_CMAKE          cmake executable
 *   LK_GENERATOR      CMake generator override
 */

import { spawnSync } from 'node:child_process';
import crypto from 'node:crypto';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

import {
  MODULES,
  MODULE_CODES,
  UUID_PATTERN,
  VERSION_PATTERN,
  paramNames,
  validateProject,
} from './creatorSpec.mjs';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, '..');

const VST3SDK_TAG = process.env.LK_VST3SDK_TAG || 'v3.8.1_build_84';
const VST3SDK_COMMIT = '3cdf9ca5d1f5b1b21e0a86832aa4abe55607bd96';
const VST3SDK_REPO = 'https://github.com/steinbergmedia/vst3sdk.git';
const VST3SDK_SUBMODULES = ['base', 'pluginterfaces', 'public.sdk', 'cmake'];
// The VST3 SDK's AUv2 wrapper builds on Apple's AudioUnitSDK, which the SDK's
// cmake/modules/SMTG_CoreAudioSupport.cmake auto-detects at
// <vst3sdk>/external.apple.audiounitsdk (needs AudioUnitSDK.xcodeproj).
const AUDIOUNITSDK_REPO = 'https://github.com/apple/AudioUnitSDK.git';
const AUDIOUNITSDK_DIRNAME = 'external.apple.audiounitsdk';
const DEFAULT_SDK_DIR = process.env.LK_VST3SDK_DIR
  || path.join(os.homedir(), 'lk-creator-cache', 'vst3sdk');

const TARGET_NAME = 'lk_creator_plugin';
const AU_TARGET_NAME = 'lk_creator_au';
const WRAPPER_SRC = path.join(REPO_ROOT, 'wrapper', 'wrapper.cpp');
const DSP_ROOT = path.join(REPO_ROOT, 'dsp');

// ---------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------

function fail(msg) {
  console.error(`export-plugin: ${msg}`);
  process.exit(1);
}

function toNative(p) {
  return path.resolve(p).replace(/\\/g, '/');
}

function sha256File(file) {
  const h = crypto.createHash('sha256');
  const fd = fs.openSync(file, 'r');
  try {
    const buf = Buffer.allocUnsafe(1024 * 1024);
    let n;
    while ((n = fs.readSync(fd, buf, 0, buf.length, null)) > 0) h.update(buf.subarray(0, n));
  } finally {
    fs.closeSync(fd);
  }
  return h.digest('hex');
}

function slugify(name) {
  const s = String(name).toLowerCase().replace(/[^a-z0-9]+/g, '-').replace(/^-+|-+$/g, '');
  return (s || 'plugin').slice(0, 40);
}

function safeFileStem(name) {
  // File-name safe version of the plugin name (keeps spaces).
  const s = String(name).replace(/[<>:"/\\|?*\x00-\x1f]/g, ' ').replace(/\s+/g, ' ').trim();
  return s || 'Plugin';
}

function cppStr(s) {
  const escaped = String(s)
    .replace(/\\/g, '\\\\')
    .replace(/"/g, '\\"')
    .replace(/\r/g, '\\r')
    .replace(/\n/g, '\\n')
    .replace(/[\x00-\x1f]/g, (c) => `\\x${c.charCodeAt(0).toString(16).padStart(2, '0')}`);
  return `"${escaped}"`;
}

function cmakeQuoted(s) {
  return `"${String(s).replace(/\\/g, '/').replace(/"/g, '\\"')}"`;
}

function xmlEscape(s) {
  return String(s)
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;')
    .replace(/'/g, '&apos;');
}

/** Deterministic VST3 class id from the spec UUID: the 16 UUID bytes, BE. */
function uidFromIdentity(identity) {
  const hex = identity.replace(/-/g, '').toLowerCase();
  if (!/^[0-9a-f]{32}$/.test(hex)) throw new Error(`bad identity UUID: ${identity}`);
  const words = [];
  for (let i = 0; i < 4; i += 1) words.push(`0x${hex.slice(i * 8, i * 8 + 8).toUpperCase()}`);
  const macro = `INLINE_UID(${words.join(', ')})`;
  // Human readable FUID-style string (matches VST3's non-COM FUID::toString layout).
  const fuid = `${hex.slice(0, 8).toUpperCase()}-${hex.slice(8, 16).toUpperCase()}-${hex.slice(16, 24).toUpperCase()}-${hex.slice(24, 32).toUpperCase()}`;
  return { macro, hex, fuid };
}

/** Deterministic 4-char AU subtype from the spec UUID (first 4 hex chars). */
function auSubtypeFromIdentity(identity) {
  const hex = identity.replace(/-/g, '').toLowerCase();
  if (!/^[0-9a-f]{32}$/.test(hex)) throw new Error(`bad identity UUID: ${identity}`);
  return hex.slice(0, 4);
}

function moduleLabel(moduleId) {
  const words = moduleId
    .replace(/([a-z0-9])([A-Z])/g, '$1 $2')
    .replace(/_/g, ' ')
    .trim()
    .split(/\s+/);
  return words.map((w) => w.toUpperCase()).join(' ');
}

const UNIT_SUFFIX = { Db: 'dB', Ms: 'ms', Hz: 'Hz' };

/** "thresholdDb" (unit dB) -> "THRESHOLD"; "midFreq" (unit Hz) -> "MID FREQ". */
function humanizeParam(paramName, unit) {
  let base = paramName;
  for (const [suffix, u] of Object.entries(UNIT_SUFFIX)) {
    if (unit === u && base.length > suffix.length && base.endsWith(suffix)) {
      base = base.slice(0, -suffix.length);
      break;
    }
  }
  const words = base
    .replace(/([a-z0-9])([A-Z])/g, '$1 $2')
    .replace(/_/g, ' ')
    .trim()
    .split(/\s+/)
    .filter(Boolean);
  return words.map((w) => w.toUpperCase()).join(' ');
}

// ---------------------------------------------------------------------------
// instrument engines: fixed parameter tables (paramIndex == C++ enum order)
// ---------------------------------------------------------------------------

// Arp parameters use paramIndex values offset by LKC_ARP_PARAM_BASE (100) so
// they cannot collide with the synth/sampler engine enum indices. Index 100
// is the wrapper-level ARP ON toggle; 101..104 map to lk::creator::ArpParam
// (Pattern, RateHz, Octaves, Gate).
const ARP_PARAM_BASE = 100;
const ARP_PARAMS = [
  { name: 'ArpOn', title: 'ARP ON', units: '', min: 0, max: 1, def: 0, isBool: true, paramIndex: ARP_PARAM_BASE + 0 },
  { name: 'ArpPattern', title: 'ARP PATTERN', units: '', min: 0, max: 3, def: 0, steps: 3, paramIndex: ARP_PARAM_BASE + 1 },
  { name: 'ArpRate', title: 'ARP RATE', units: 'Hz', min: 0.1, max: 40, def: 4, steps: 0, paramIndex: ARP_PARAM_BASE + 2 },
  { name: 'ArpOctaves', title: 'ARP OCTAVES', units: '', min: 1, max: 4, def: 1, steps: 3, paramIndex: ARP_PARAM_BASE + 3 },
  { name: 'ArpGate', title: 'ARP GATE', units: '', min: 0, max: 1, def: 0.5, steps: 0, paramIndex: ARP_PARAM_BASE + 4 },
];

// Canonical order matches lk::creator::SynthParam (creator_synth.h).
const SYNTH_PARAMS = [
  { name: 'Wave', title: 'OSC1 WAVE', units: '', min: 0, max: 5, def: 2, steps: 5 },
  { name: 'Osc2Wave', title: 'OSC2 WAVE', units: '', min: 0, max: 5, def: 3, steps: 5 },
  { name: 'Osc2Mix', title: 'OSC MIX', units: '', min: 0, max: 1, def: 0, steps: 0 },
  { name: 'Osc2Semi', title: 'OSC2 DETUNE', units: 'st', min: -24, max: 24, def: 0, steps: 48 },
  { name: 'AmpAttack', title: 'AMP ATTACK', units: 's', min: 0, max: 10, def: 0.005, steps: 0 },
  { name: 'AmpDecay', title: 'AMP DECAY', units: 's', min: 0, max: 10, def: 0.15, steps: 0 },
  { name: 'AmpSustain', title: 'AMP SUSTAIN', units: '', min: 0, max: 1, def: 0.7, steps: 0 },
  { name: 'AmpRelease', title: 'AMP RELEASE', units: 's', min: 0, max: 10, def: 0.2, steps: 0 },
  { name: 'FilterType', title: 'FILTER TYPE', units: '', min: 0, max: 2, def: 0, steps: 2 },
  { name: 'FilterCutoff', title: 'FILTER CUTOFF', units: 'Hz', min: 20, max: 20000, def: 1200, steps: 0 },
  { name: 'FilterResonance', title: 'FILTER RESONANCE', units: '', min: 0, max: 1, def: 0.2, steps: 0 },
  { name: 'FilterEnvAmount', title: 'FILTER ENV AMOUNT', units: 'oct', min: -8, max: 8, def: 2.5, steps: 0 },
  { name: 'FilterAttack', title: 'FILTER ATTACK', units: 's', min: 0, max: 10, def: 0.005, steps: 0 },
  { name: 'FilterDecay', title: 'FILTER DECAY', units: 's', min: 0, max: 10, def: 0.3, steps: 0 },
  { name: 'FilterSustain', title: 'FILTER SUSTAIN', units: '', min: 0, max: 1, def: 0.3, steps: 0 },
  { name: 'FilterRelease', title: 'FILTER RELEASE', units: 's', min: 0, max: 10, def: 0.25, steps: 0 },
  { name: 'LfoRate', title: 'LFO RATE', units: 'Hz', min: 0, max: 40, def: 5, steps: 0 },
  { name: 'LfoDepth', title: 'LFO DEPTH', units: '', min: 0, max: 1, def: 0, steps: 0 },
  { name: 'LfoWave', title: 'LFO WAVE', units: '', min: 0, max: 3, def: 0, steps: 3 },
  { name: 'LfoTarget', title: 'LFO TARGET', units: '', min: 0, max: 3, def: 0, steps: 3 },
  { name: 'LfoAmount', title: 'LFO AMOUNT', units: '', min: 0, max: 1, def: 0.5, steps: 0 },
  { name: 'MasterGain', title: 'MASTER GAIN', units: '', min: 0, max: 1, def: 0.5, steps: 0 },
  { name: 'WtBank', title: 'WT BANK', units: '', min: 0, max: 3, def: 0, steps: 3 },
  { name: 'WtPos', title: 'WT POS', units: '', min: 0, max: 1, def: 0, steps: 0 },
  { name: 'Osc2WtPos', title: 'OSC2 WT POS', units: '', min: 0, max: 1, def: 0, steps: 0 },
];

// Subset of lk::creator::SamplerParam; paramIndex is the C++ enum value.
function samplerParamTable(rootNote) {
  return [
    { name: 'RootNote', title: 'ROOT NOTE', units: '', min: 0, max: 127, def: rootNote, steps: 127, paramIndex: 0 },
    { name: 'PitchSemitones', title: 'PITCH TRANSPOSE', units: 'st', min: -48, max: 48, def: 0, steps: 96, paramIndex: 1 },
    { name: 'Loop', title: 'LOOP', units: '', min: 0, max: 1, def: 0, isBool: true, paramIndex: 5 },
    { name: 'AmpAttack', title: 'AMP ATTACK', units: 's', min: 0, max: 10, def: 0.001, steps: 0, paramIndex: 9 },
    { name: 'AmpDecay', title: 'AMP DECAY', units: 's', min: 0, max: 10, def: 0.1, steps: 0, paramIndex: 10 },
    { name: 'AmpSustain', title: 'AMP SUSTAIN', units: '', min: 0, max: 1, def: 1, steps: 0, paramIndex: 11 },
    { name: 'AmpRelease', title: 'AMP RELEASE', units: 's', min: 0, max: 10, def: 0.1, steps: 0, paramIndex: 12 },
    { name: 'Gain', title: 'GAIN', units: '', min: 0, max: 1, def: 1, steps: 0, paramIndex: 13 },
  ];
}

// ---------------------------------------------------------------------------
// WAV parsing (PCM 16/24/32-bit int or 32-bit float; mono or stereo)
// ---------------------------------------------------------------------------

function parseWav(filePath) {
  const buf = fs.readFileSync(filePath);
  if (buf.length < 44 || buf.toString('ascii', 0, 4) !== 'RIFF' ||
      buf.toString('ascii', 8, 12) !== 'WAVE') {
    fail(`sample is not a RIFF/WAVE file: ${filePath}`);
  }
  let fmt = null;
  let dataOff = -1;
  let dataLen = 0;
  let off = 12;
  while (off + 8 <= buf.length) {
    const id = buf.toString('ascii', off, off + 4);
    const size = buf.readUInt32LE(off + 4);
    const body = off + 8;
    if (id === 'fmt ') {
      if (size < 16 || body + 16 > buf.length) fail(`WAV fmt chunk truncated: ${filePath}`);
      let format = buf.readUInt16LE(body);
      const channels = buf.readUInt16LE(body + 2);
      const sampleRate = buf.readUInt32LE(body + 4);
      const bits = buf.readUInt16LE(body + 14);
      if (format === 0xFFFE && size >= 40 && body + 26 <= buf.length) {
        format = buf.readUInt16LE(body + 24); // WAVE_FORMAT_EXTENSIBLE subformat
      }
      fmt = { format, channels, sampleRate, bits };
    } else if (id === 'data') {
      dataOff = body;
      dataLen = Math.min(size, buf.length - body);
    }
    off = body + size + (size & 1);
  }
  if (!fmt) fail(`WAV has no fmt chunk: ${filePath}`);
  if (dataOff < 0) fail(`WAV has no data chunk: ${filePath}`);
  const { format, channels, sampleRate, bits } = fmt;
  if (channels !== 1 && channels !== 2) {
    fail(`unsupported WAV channel count ${channels} (only mono/stereo): ${filePath}`);
  }
  if (!(sampleRate > 0) || sampleRate > 384000) fail(`unsupported WAV sample rate ${sampleRate}: ${filePath}`);
  const isFloat = format === 3 && bits === 32;
  const isPcm = format === 1 && (bits === 16 || bits === 24 || bits === 32);
  if (!isFloat && !isPcm) {
    fail(`unsupported WAV format (format=${format}, bits=${bits}); need PCM 16/24/32-bit or float32: ${filePath}`);
  }
  const bytesPerSample = bits / 8;
  const frameBytes = bytesPerSample * channels;
  const frames = Math.floor(dataLen / frameBytes);
  if (frames < 1) fail(`WAV contains no sample frames: ${filePath}`);
  const out = new Float32Array(frames * 2);
  const dview = new DataView(buf.buffer, buf.byteOffset + dataOff, frames * frameBytes);
  for (let i = 0; i < frames; i += 1) {
    const base = i * frameBytes;
    const vals = [0, 0];
    for (let c = 0; c < 2; c += 1) {
      const src = channels === 1 ? 0 : c;
      const p = base + src * bytesPerSample;
      let v;
      if (isFloat) {
        v = dview.getFloat32(p, true);
      } else if (bits === 16) {
        v = dview.getInt16(p, true) / 32768;
      } else if (bits === 24) {
        let x = dview.getUint8(p) | (dview.getUint8(p + 1) << 8) | (dview.getUint8(p + 2) << 16);
        if (x & 0x800000) x -= 0x1000000;
        v = x / 8388608;
      } else {
        v = dview.getInt32(p, true) / 2147483648;
      }
      vals[c] = Number.isFinite(v) ? Math.max(-1, Math.min(1, v)) : 0;
    }
    out[2 * i] = vals[0];
    out[2 * i + 1] = vals[1];
  }
  return { frames, sampleRate, channels, bits, format, data: out, file: path.resolve(filePath), sha256: sha256File(filePath) };
}

// ---------------------------------------------------------------------------
// compile the spec into the native description
// ---------------------------------------------------------------------------

function isPlainObject(v) {
  return v !== null && typeof v === 'object' && !Array.isArray(v);
}

/** Instrument spec: minimal plugin identity + optional params overrides. */
function compileInstrumentSpec(spec, { engine, rootNote, sample }) {
  const errors = [];
  const err = (p, m) => errors.push({ path: p, message: m });
  if (!isPlainObject(spec)) fail('instrument project spec must be a JSON object');
  if (spec.schemaVersion !== 1) err('schemaVersion', 'schemaVersion must be 1.');
  if (spec.catalogVersion !== '0.1.0') err('catalogVersion', 'catalogVersion must be 0.1.0.');
  const plugin = spec.plugin;
  if (!isPlainObject(plugin)) {
    err('plugin', 'plugin must be an object.');
  } else {
    if (typeof plugin.identity !== 'string' || !UUID_PATTERN.test(plugin.identity)) {
      err('plugin.identity', 'plugin.identity must be a UUID.');
    }
    if (typeof plugin.name !== 'string' || plugin.name.length < 1 || plugin.name.length > 120) {
      err('plugin.name', 'plugin.name must be 1-120 characters.');
    }
    if (typeof plugin.vendor !== 'string' || plugin.vendor.length < 1 || plugin.vendor.length > 120) {
      err('plugin.vendor', 'plugin.vendor must be 1-120 characters.');
    }
    if (typeof plugin.version !== 'string' || !VERSION_PATTERN.test(plugin.version)) {
      err('plugin.version', 'plugin.version must be MAJOR.MINOR.PATCH.');
    }
    if (plugin.kind !== 'instrument') {
      err('plugin.kind', 'plugin.kind must be "instrument" for instrument builds.');
    }
    if (plugin.channels !== 2) err('plugin.channels', 'plugin.channels must be 2 (stereo).');
  }
  if (engine !== 'synth' && engine !== 'sampler') {
    err('plugin.engine', `engine must be "synth" or "sampler" (got "${String(engine)}").`);
  }
  if (engine === 'sampler' && !sample) {
    err('sample', 'sampler engine requires --sample <file.wav> (or a decoded sample_wav_b64 input).');
  }
  if (engine === 'synth' && sample) {
    err('sample', '--sample is only supported with --engine sampler.');
  }
  if (!Number.isInteger(rootNote) || rootNote < 0 || rootNote > 127) {
    err('root', 'root note must be an integer in 0..127.');
  }
  if (errors.length) {
    const lines = errors.map((e) => `  ${e.path}: ${e.message}`);
    fail(`instrument project validation failed (${errors.length} error(s)):\n${lines.join('\n')}`);
  }

  let table;
  if (engine === 'synth') {
    table = SYNTH_PARAMS.map((p, i) => ({ ...p, paramIndex: i, isBool: false }));
    if (table.length !== 25) fail('internal error: synth parameter table must match SynthParam::Count (25)');
    // ARPEGGIATOR section (wrapper-level toggle + CreatorArp params), synth only.
    table = table.concat(ARP_PARAMS.map((p) => ({ ...p, isBool: !!p.isBool })));
  } else {
    table = samplerParamTable(rootNote);
  }

  // Optional default-value overrides: spec.params = { "FilterCutoff": 800, "Loop": true }
  const overrides = isPlainObject(spec.params) ? spec.params : {};
  for (const [key, raw] of Object.entries(overrides)) {
    const p = table.find((x) => x.name === key);
    if (!p) fail(`unknown instrument parameter "${key}" for engine ${engine}`);
    let v = raw;
    if (typeof raw === 'boolean') v = raw ? 1 : 0;
    if (typeof v !== 'number' || !Number.isFinite(v)) fail(`param ${key} must be a finite number`);
    v = Math.min(p.max, Math.max(p.min, v));
    p.def = p.isBool ? (v >= 0.5 ? 1 : 0) : v;
  }

  const params = table.map((p, i) => ({
    title: p.title.slice(0, 127),
    units: p.units || '',
    tag: i,
    slot: 0,
    paramIndex: p.paramIndex,
    min: p.isBool ? 0 : p.min,
    max: p.isBool ? 1 : p.max,
    def: p.isBool ? (p.def ? 1 : 0) : p.def,
    isBool: !!p.isBool,
    steps: p.steps || 0,
    sourceName: p.name,
  }));

  return {
    kind: 'instrument',
    engine,
    compiled: { plugin: { ...plugin } },
    plugin: { ...plugin },
    name: safeFileStem(plugin.name),
    nodes: [],
    params,
    sample: sample || null,
  };
}

function compileSpec(spec) {
  const res = validateProject(spec);
  if (!res.ok) {
    const lines = res.errors.map((e) => `  ${e.path}: [${e.code}] ${e.message}`);
    fail(`project validation failed (${res.errors.length} error(s)):\n${lines.join('\n')}`);
  }
  const compiled = res.compiled;
  const plugin = compiled.plugin;
  const name = safeFileStem(plugin.name);
  const effects = compiled.nodes.filter((n) => MODULES[n.module].role === 'effect');
  if (effects.length > 12) fail(`project has ${effects.length} effect nodes; creator DSP supports at most 12`);

  const nodes = [];
  const params = [];
  for (const node of effects) {
    const code = MODULE_CODES[node.module];
    const mod = MODULES[node.module];
    const names = paramNames(node.module);
    const firstParam = params.length;
    for (const pname of names) {
      const ps = mod.params[pname];
      const isBool = ps.type === 'boolean';
      const unit = typeof ps.unit === 'string' ? ps.unit : '';
      let prefix = node.id.toUpperCase();
      const human = humanizeParam(pname, unit);
      if (human === prefix) prefix = moduleLabel(node.module);
      const title = `${prefix} ${human}`.slice(0, 127);
      const defValue = node.params[pname] !== undefined ? node.params[pname] : ps.default;
      params.push({
        title,
        units: unit,
        tag: params.length,
        slot: nodes.length,
        paramIndex: names.indexOf(pname),
        min: isBool ? 0 : ps.min,
        max: isBool ? 1 : ps.max,
        def: isBool ? (defValue ? 1 : 0) : defValue,
        isBool,
        sourceName: pname,
        nodeId: node.id,
        module: node.module,
      });
    }
    nodes.push({
      code,
      id: node.id,
      module: node.module,
      firstParam,
      paramCount: names.length,
    });
  }
  return { compiled, plugin, name, nodes, params };
}

function generateConfigHeader({ plugin, name, nodes, params, kind = 'effect', engine = 'synth', sample = null }) {
  const uid = uidFromIdentity(plugin.identity);
  const isInstrument = kind === 'instrument';
  const L = [];
  L.push('// GENERATED by tools/export-plugin.mjs — do not edit by hand.');
  L.push('// LoopKit Creator project compiled into a VST3 plug-in.');
  L.push('#pragma once');
  L.push('');
  L.push('namespace lk::gen {');
  L.push('');
  L.push(`inline constexpr const char* kPluginName = ${cppStr(name)};`);
  L.push(`inline constexpr const char* kVendor = ${cppStr(plugin.vendor)};`);
  L.push(`inline constexpr const char* kVersion = ${cppStr(plugin.version)};`);
  L.push(`inline constexpr const char* kIdentity = ${cppStr(plugin.identity)};`);
  L.push(`inline constexpr const char* kPluginUidHex = ${cppStr(uid.hex)};`);
  L.push('');
  L.push(`#define LK_PLUGIN_UID ${uid.macro}`);
  L.push(`#define LKC_PLUGIN_KIND ${isInstrument ? 1 : 0}`);
  L.push(`#define LKC_ENGINE ${isInstrument && engine === 'sampler' ? 1 : 0}`);
  if (isInstrument && sample) L.push('#define LKC_SAMPLE_EMBEDDED 1');
  L.push(`inline constexpr int kArpParamBase = ${ARP_PARAM_BASE};`);
  L.push('');
  L.push('struct ParamSpec {');
  L.push('  const char* title;');
  L.push('  const char* units;');
  L.push('  int tag;');
  L.push('  int slot;');
  L.push('  int paramIndex;');
  L.push('  float min;');
  L.push('  float max;');
  L.push('  float def;');
  L.push('  bool isBool;');
  L.push('  int steps;');
  L.push('};');
  L.push('');
  L.push('struct NodeSpec {');
  L.push('  int code;');
  L.push('  const char* id;');
  L.push('  const char* module;');
  L.push('  int firstParam;');
  L.push('  int paramCount;');
  L.push('};');
  L.push('');
  L.push(`inline constexpr int kNodeCount = ${nodes.length};`);
  L.push('inline constexpr NodeSpec kNodes[] = {');
  for (const n of nodes) {
    L.push(`    {${n.code}, ${cppStr(n.id)}, ${cppStr(n.module)}, ${n.firstParam}, ${n.paramCount}},`);
  }
  if (nodes.length === 0) L.push('    {0, "", "", 0, 0},  // placeholder: empty chain');
  L.push('};');
  L.push('');
  L.push(`inline constexpr int kParamCount = ${params.length};`);
  L.push('inline constexpr ParamSpec kParams[] = {');
  const fnum = (v) => {
    const n = Number(v);
    if (!Number.isFinite(n)) return '0.0f';
    const s = n.toPrecision(9);
    return Number.isInteger(n) ? `${n}.0f` : `${s}f`;
  };
  for (const p of params) {
    const units = p.units ? cppStr(p.units) : 'nullptr';
    L.push(
      `    {${cppStr(p.title)}, ${units}, ${p.tag}, ${p.slot}, ${p.paramIndex}, ${fnum(p.min)}, ${fnum(p.max)}, ${fnum(p.def)}, ${p.isBool ? 'true' : 'false'}, ${p.steps || 0}},`,
    );
  }
  if (params.length === 0) L.push('    {"", nullptr, 0, 0, 0, 0.0f, 1.0f, 0.0f, false, 0},  // placeholder: no params');
  L.push('};');
  L.push('');
  L.push('}  // namespace lk::gen');
  L.push('');
  return L.join('\n');
}

/** Embedded sample header: interleaved stereo float32 PCM compiled into the plugin. */
function generateSampleHeader(sample) {
  const L = [];
  L.push('// GENERATED by tools/export-plugin.mjs — do not edit by hand.');
  L.push('// Embedded WAV sample (interleaved stereo float32, L R L R ...).');
  L.push('#pragma once');
  L.push('');
  L.push('namespace lk::gen {');
  L.push('');
  L.push(`inline constexpr int kSampleFrames = ${sample.frames};`);
  const sr = Number(sample.sampleRate);
  L.push(`inline constexpr double kSampleRate = ${Number.isInteger(sr) ? `${sr}.0` : String(sr)};`);
  L.push('alignas(64) inline constexpr float kSampleData[] = {');
  const data = sample.data;
  const perLine = 12;
  let line = [];
  const flush = () => {
    if (line.length) L.push(`    ${line.join(', ')},`);
    line = [];
  };
  const fnum = (v) => {
    if (!Number.isFinite(v) || v === 0) return '0.0f';
    // 7 significant digits keeps source compact without audible quantization.
    return `${Number(v.toPrecision(7))}f`;
  };
  for (let i = 0; i < data.length; i += 1) {
    line.push(fnum(data[i]));
    if (line.length >= perLine) flush();
  }
  flush();
  if (data.length === 0) L.push('    0.0f,');
  L.push('};');
  L.push('');
  L.push('}  // namespace lk::gen');
  L.push('');
  return L.join('\n');
}

/** macOS AUv2 Info.plist. AudioComponents entry describes the AUWrapperFactory. */
function generateAuInfoPlist({ plugin, name, slug, kind = 'effect' }) {
  const version3 = /^[0-9]+\.[0-9]+\.[0-9]+$/.test(plugin.version) ? plugin.version : '1.0.0';
  const subtype = auSubtypeFromIdentity(plugin.identity);
  const manufacturer = 'Lkcp'; // LoopKit Creator Plugins (AU Ostype, 4 chars)
  const isInstrument = kind === 'instrument';
  const auType = isInstrument ? 'aumu' : 'aufx'; // music device vs effect
  const L = [];
  L.push('<?xml version="1.0" encoding="UTF-8"?>');
  L.push('<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">');
  L.push('<plist version="1.0">');
  L.push('<dict>');
  L.push('  <key>CFBundleDevelopmentRegion</key>');
  L.push('  <string>English</string>');
  L.push('  <key>CFBundleExecutable</key>');
  L.push('  <string>$(EXECUTABLE_NAME)</string>');
  L.push('  <key>CFBundleIdentifier</key>');
  L.push('  <string>$(PRODUCT_BUNDLE_IDENTIFIER)</string>');
  L.push('  <key>CFBundleName</key>');
  L.push('  <string>$(PRODUCT_NAME)</string>');
  L.push('  <key>CFBundleInfoDictionaryVersion</key>');
  L.push('  <string>6.0</string>');
  L.push('  <key>CFBundlePackageType</key>');
  L.push('  <string>BNDL</string>');
  L.push('  <key>CFBundleSignature</key>');
  L.push('  <string>????</string>');
  L.push('  <key>CFBundleShortVersionString</key>');
  L.push(`  <string>${xmlEscape(version3)}</string>`);
  L.push('  <key>CFBundleVersion</key>');
  L.push(`  <string>${xmlEscape(version3)}</string>`);
  L.push('  <key>AudioComponents</key>');
  L.push('  <array>');
  L.push('    <dict>');
  L.push('      <key>factoryFunction</key>');
  L.push('      <string>AUWrapperFactory</string>');
  L.push('      <key>description</key>');
  L.push(`      <string>${xmlEscape(name)}</string>`);
  L.push('      <key>manufacturer</key>');
  L.push(`      <string>${manufacturer}</string>`);
  L.push('      <key>name</key>');
  L.push(`      <string>${xmlEscape(`${plugin.vendor}: ${name}`)}</string>`);
  L.push('      <key>subtype</key>');
  L.push(`      <string>${subtype}</string>`);
  L.push('      <key>type</key>');
  L.push(`      <string>${auType}</string>`);
  L.push('      <key>version</key>');
  L.push('      <integer>65536</integer>');
  L.push('    </dict>');
  L.push('  </array>');
  L.push('  <key>AudioUnit SupportedNumChannels</key>');
  L.push('  <array>');
  L.push('    <dict>');
  L.push('      <key>Inputs</key>');
  L.push(`      <string>${isInstrument ? '0' : '2'}</string>`);
  L.push('      <key>Outputs</key>');
  L.push('      <string>2</string>');
  L.push('    </dict>');
  L.push('  </array>');
  L.push('</dict>');
  L.push('</plist>');
  L.push('');
  return { text: L.join('\n'), subtype, manufacturer, bundleId: `com.loopkit.creator.${slug}` };
}

function generateCMakeLists({ plugin, name, slug, sdkDir, target, hasSample = false }) {
  const version = /^[0-9]+\.[0-9]+\.[0-9]+$/.test(plugin.version) ? plugin.version : '1.0.0';
  const isMac = target === 'mac';
  const L = [];
  L.push('# GENERATED by tools/export-plugin.mjs — do not edit by hand.');
  L.push('cmake_minimum_required(VERSION 3.25)');
  L.push(`project(lk_creator_plugin VERSION ${version} LANGUAGES CXX)`);
  L.push('');
  L.push('set(CMAKE_CXX_STANDARD 17)');
  L.push('set(CMAKE_CXX_STANDARD_REQUIRED ON)');
  L.push('set(CMAKE_CXX_EXTENSIONS OFF)');
  L.push('');
  L.push(`set(LK_VST3SDK_DIR ${cmakeQuoted(sdkDir)} CACHE PATH "Pinned Steinberg VST3 SDK (${VST3SDK_TAG})")`);
  L.push('');
  L.push('# Custom minimal wrapper: no VSTGUI, no SDK example plug-ins, no symlink into');
  L.push("# the user's VST3 folder. The SDK validator + moduleinfotool run post-build.");
  L.push('set(SMTG_ENABLE_VSTGUI_SUPPORT OFF CACHE BOOL "" FORCE)');
  L.push('set(SMTG_ENABLE_VST3_PLUGIN_EXAMPLES OFF CACHE BOOL "" FORCE)');
  L.push('set(SMTG_ENABLE_VST3_HOSTING_EXAMPLES ON CACHE BOOL "" FORCE)');
  L.push('set(SMTG_RUN_VST_VALIDATOR ON CACHE BOOL "" FORCE)');
  L.push('set(SMTG_CREATE_MODULE_INFO ON CACHE BOOL "" FORCE)');
  L.push('set(SMTG_CREATE_BUNDLE_FOR_WINDOWS ON CACHE BOOL "" FORCE)');
  L.push('set(SMTG_CREATE_PLUGIN_LINK OFF CACHE BOOL "" FORCE)');
  L.push('');
  L.push('if(NOT EXISTS "${LK_VST3SDK_DIR}/CMakeLists.txt")');
  L.push('  message(FATAL_ERROR "VST3 SDK not found at ${LK_VST3SDK_DIR}. Clone ' + VST3SDK_TAG + ' there or pass -DLK_VST3SDK_DIR=...")');
  L.push('endif()');
  L.push('');
  L.push('# The SDK\'s own CMakeLists set public_sdk_SOURCE_DIR in *its* scope only; the SDK');
  L.push('# helper functions (smtg_target_add_library_main, smtg_target_add_auv2) read it from');
  L.push('# the caller scope, so define it here for the generated targets.');
  L.push('set(public_sdk_SOURCE_DIR "${LK_VST3SDK_DIR}/public.sdk")');
  L.push('');
  L.push('add_subdirectory("${LK_VST3SDK_DIR}" "${CMAKE_BINARY_DIR}/vst3sdk")');
  L.push('');
  L.push('add_library(lk_creator_dsp STATIC');
  L.push('  dsp/creator_delay.cpp');
  L.push('  dsp/creator_chain.cpp');
  L.push('  dsp/creator_seq.cpp');
  L.push('  dsp/creator_synth.cpp');
  L.push('  dsp/creator_sampler.cpp');
  L.push('  dsp/creator_arp.cpp');
  L.push(')');
  L.push('target_include_directories(lk_creator_dsp PUBLIC dsp/include)');
  L.push('if(MSVC)');
  L.push('  target_compile_options(lk_creator_dsp PRIVATE /W4 /permissive- /fp:precise)');
  L.push('endif()');
  L.push('');
  L.push('set(LK_PLUGIN_TARGET ' + TARGET_NAME + ')');
  L.push('smtg_add_vst3plugin(${LK_PLUGIN_TARGET}');
  L.push(`  PACKAGE_NAME ${cmakeQuoted(name)}`);
  L.push('  SOURCES_LIST');
  L.push('    wrapper.cpp');
  L.push('    generated/lk_generated_config.h');
  if (hasSample) L.push('    generated/lk_sample_data.h');
  L.push('    ${LK_VST3SDK_DIR}/public.sdk/source/vst/vstsinglecomponenteffect.cpp');
  L.push('    ${LK_VST3SDK_DIR}/public.sdk/source/vst/vstsinglecomponenteffect.h');
  L.push(')');
  L.push('smtg_target_add_library_main(${LK_PLUGIN_TARGET})');
  L.push('');
  L.push('target_include_directories(${LK_PLUGIN_TARGET} PRIVATE');
  L.push('  "${CMAKE_CURRENT_SOURCE_DIR}/generated"');
  L.push('  "${CMAKE_CURRENT_SOURCE_DIR}/dsp/include"');
  L.push(')');
  L.push('target_link_libraries(${LK_PLUGIN_TARGET} PRIVATE sdk lk_creator_dsp)');
  L.push('target_compile_features(${LK_PLUGIN_TARGET} PRIVATE cxx_std_17)');
  L.push('if(MSVC)');
  L.push('  target_compile_options(${LK_PLUGIN_TARGET} PRIVATE /W3 /EHsc)');
  L.push('endif()');
  if (isMac) {
    L.push('');
    L.push('# --- macOS Audio Unit v2 wrapper -------------------------------------------');
    L.push('# Uses the SDK\'s SMTG_AddVST3AuV2.cmake module: a thin AUv2 component that hosts');
    L.push('# the VST3 plug-in. It needs the Xcode generator and the AudioUnitSDK checkout at');
    L.push('# <vst3sdk>/external.apple.audiounitsdk (auto-detected by the SDK cmake).');
    L.push('if(SMTG_MAC AND XCODE AND SMTG_ENABLE_AUV2_BUILDS)');
    L.push('  list(APPEND CMAKE_MODULE_PATH "${LK_VST3SDK_DIR}/cmake/modules")');
    L.push('  include(SMTG_AddVST3AuV2)');
    L.push(`  smtg_target_add_auv2(${AU_TARGET_NAME}`);
    L.push(`    BUNDLE_NAME ${cmakeQuoted(name)}`);
    L.push(`    BUNDLE_IDENTIFIER ${cmakeQuoted(`com.loopkit.creator.${slug}`)}`);
    L.push('    INFO_PLIST_TEMPLATE "${CMAKE_CURRENT_SOURCE_DIR}/generated/au-info.plist"');
    L.push('    VST3_PLUGIN_TARGET ${LK_PLUGIN_TARGET}');
    L.push('  )');
    L.push('  # The SDK adds "${SMTG_AUDIOUNIT_SDK_PATH}/include/**" (a literal glob that does not');
    L.push('  # resolve); add the real header dir for #include "AudioUnitSDK/AUBase.h".');
    L.push('  if(EXISTS "${LK_VST3SDK_DIR}/' + AUDIOUNITSDK_DIRNAME + '/include")');
    L.push('    target_include_directories(' + AU_TARGET_NAME + ' PRIVATE "${LK_VST3SDK_DIR}/' + AUDIOUNITSDK_DIRNAME + '/include")');
    L.push('  endif()');
    L.push('  # AudioUnitSDK headers need C++23 (concepts, std::span, std::expected): compile the AU wrapper as C++23.');
    L.push('  set_target_properties(' + AU_TARGET_NAME + ' PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON)');
    L.push('  target_compile_features(' + AU_TARGET_NAME + ' PRIVATE cxx_std_23)');
    L.push('else()');
    L.push('  message(WARNING "[lk] AUv2 target disabled (needs Xcode generator + SMTG_ENABLE_AUV2_BUILDS + AudioUnitSDK)")');
    L.push('endif()');
  }
  L.push('');
  return L.join('\n');
}

// ---------------------------------------------------------------------------
// SDK cache + toolchain
// ---------------------------------------------------------------------------

function runCapture(cmd, args, opts = {}) {
  return spawnSync(cmd, args, {
    encoding: 'utf8',
    maxBuffer: 64 * 1024 * 1024,
    ...opts,
  });
}

function sdkLooksComplete(sdkDir, target) {
  const need = [
    path.join(sdkDir, 'CMakeLists.txt'),
    path.join(sdkDir, 'public.sdk', 'source', 'vst', 'vstsinglecomponenteffect.cpp'),
    path.join(sdkDir, 'public.sdk', 'source', 'main', 'dllmain.cpp'),
    path.join(sdkDir, 'public.sdk', 'source', 'main', 'macmain.cpp'),
    path.join(sdkDir, 'public.sdk', 'source', 'vst', 'auwrapper', 'auwrapper.mm'),
    path.join(sdkDir, 'cmake', 'modules', 'SMTG_AddVST3Library.cmake'),
    path.join(sdkDir, 'cmake', 'modules', 'SMTG_AddVST3AuV2.cmake'),
    path.join(sdkDir, 'base', 'source', 'fstring.cpp'),
    path.join(sdkDir, 'pluginterfaces', 'base', 'funknown.h'),
  ];
  if (!need.every((p) => fs.existsSync(p))) return false;
  if (target === 'mac') {
    const au = path.join(sdkDir, AUDIOUNITSDK_DIRNAME, 'AudioUnitSDK.xcodeproj');
    if (!fs.existsSync(au)) return false;
  }
  return true;
}

function ensureSdk(sdkDir, target) {
  const nativeSdk = toNative(sdkDir);
  let cloned = false;
  const coreOk = [
    'CMakeLists.txt',
    'public.sdk/source/vst/vstsinglecomponenteffect.cpp',
    'cmake/modules/SMTG_AddVST3Library.cmake',
    'public.sdk/source/main/dllmain.cpp',
    'base/source/fstring.cpp',
    'pluginterfaces/base/funknown.h',
  ].every((f) => fs.existsSync(path.join(sdkDir, f)));

  if (!coreOk) {
    console.error(`export-plugin: VST3 SDK missing at ${nativeSdk}; cloning ${VST3SDK_TAG} (base, pluginterfaces, public.sdk, cmake only)`);
    fs.mkdirSync(path.dirname(sdkDir), { recursive: true });
    if (fs.existsSync(sdkDir)) fs.rmSync(sdkDir, { recursive: true, force: true });
    const clone = runCapture('git', ['clone', '--depth', '1', '--branch', VST3SDK_TAG, VST3SDK_REPO, nativeSdk]);
    if (clone.status !== 0) fail(`git clone vst3sdk failed:\n${clone.stderr || clone.stdout}`);
    const sub = runCapture('git', ['-C', nativeSdk, 'submodule', 'update', '--init', '--depth', '1', ...VST3SDK_SUBMODULES]);
    if (sub.status !== 0) fail(`git submodule update failed:\n${sub.stderr || sub.stdout}`);
    const head = runCapture('git', ['-C', nativeSdk, 'rev-parse', 'HEAD']);
    const headSha = (head.stdout || '').trim();
    if (headSha && headSha !== VST3SDK_COMMIT) {
      console.error(`export-plugin: note: vst3sdk HEAD ${headSha} differs from pinned ${VST3SDK_COMMIT}`);
    }
    cloned = true;
  }

  if (target === 'mac') {
    const auDir = path.join(sdkDir, AUDIOUNITSDK_DIRNAME);
    if (!fs.existsSync(path.join(auDir, 'AudioUnitSDK.xcodeproj'))) {
      console.error(`export-plugin: AudioUnitSDK missing at ${toNative(auDir)}; cloning ${AUDIOUNITSDK_REPO}`);
      if (fs.existsSync(auDir)) fs.rmSync(auDir, { recursive: true, force: true });
      const clone = runCapture('git', ['clone', '--depth', '1', AUDIOUNITSDK_REPO, toNative(auDir)]);
      if (clone.status !== 0) fail(`git clone AudioUnitSDK failed:\n${clone.stderr || clone.stdout}`);
      cloned = true;
    }
  }
  return { cloned };
}

function resolveCmake() {
  if (process.env.LK_CMAKE && fs.existsSync(process.env.LK_CMAKE)) return process.env.LK_CMAKE;
  const probe = runCapture('cmake', ['--version']);
  if (probe.status === 0) return 'cmake';
  for (const p of ['C:/Program Files/CMake/bin/cmake.exe', 'C:/Program Files (x86)/CMake/bin/cmake.exe']) {
    if (fs.existsSync(p)) return p;
  }
  fail('cmake not found (set LK_CMAKE or add cmake to PATH)');
}

/** Pick the Visual Studio generator matching the installed MSVC toolchain. */
function detectWindowsGenerator() {
  const vswhere = 'C:/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe';
  if (fs.existsSync(vswhere)) {
    const r = runCapture(vswhere, [
      '-latest', '-products', '*',
      '-requires', 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64',
      '-property', 'installationVersion',
    ]);
    const ver = (r.stdout || '').trim().split(/\r?\n/)[0] || '';
    const major = parseInt(ver.split('.')[0], 10);
    if (major === 17) return 'Visual Studio 17 2022';
    if (major === 18) return 'Visual Studio 18 2026';
    if (major === 16) return 'Visual Studio 16 2019';
  }
  return 'Visual Studio 17 2022';
}

function runLogged(cmd, args, logFile, label, timeoutMs) {
  const fd = fs.openSync(logFile, 'a');
  fs.writeSync(fd, `\n$ ${cmd} ${args.join(' ')}\n`);
  const start = Date.now();
  const r = spawnSync(cmd, args, { stdio: ['ignore', fd, fd], timeout: timeoutMs });
  fs.closeSync(fd);
  const secs = ((Date.now() - start) / 1000).toFixed(1);
  if (r.error) fail(`${label} failed to launch: ${r.error.message}`);
  if (r.status !== 0) {
    const tail = fs.readFileSync(logFile, 'utf8').split(/\r?\n/).slice(-80).join('\n');
    fail(`${label} failed (exit ${r.status}, ${secs}s). Last log lines (${logFile}):\n${tail}`);
  }
  return Number(secs);
}

function copyDir(src, dst) {
  fs.mkdirSync(dst, { recursive: true });
  for (const entry of fs.readdirSync(src, { withFileTypes: true })) {
    const s = path.join(src, entry.name);
    const d = path.join(dst, entry.name);
    if (entry.isDirectory()) copyDir(s, d);
    else if (entry.isFile()) fs.copyFileSync(s, d);
  }
}

function rmrf(p) {
  if (!fs.existsSync(p) && !isSymlink(p)) return;
  try {
    fs.rmSync(p, { recursive: true, force: true, maxRetries: 5, retryDelay: 200 });
  } catch {
    // fall through: retry children individually (Windows file locks)
    try {
      for (const e of fs.readdirSync(p)) {
        fs.rmSync(path.join(p, e), { recursive: true, force: true, maxRetries: 5, retryDelay: 200 });
      }
    } catch { /* best effort */ }
  }
}

function isSymlink(p) {
  try {
    return fs.lstatSync(p).isSymbolicLink();
  } catch {
    return false;
  }
}

/** Locate the loadable binary inside a .vst3 / .component bundle. */
function findBundleBinary(bundleDir) {
  const macos = path.join(bundleDir, 'Contents', 'MacOS');
  if (fs.existsSync(macos)) {
    for (const e of fs.readdirSync(macos, { withFileTypes: true })) {
      if (e.isFile()) return path.join(macos, e.name);
    }
  }
  const contents = path.join(bundleDir, 'Contents');
  if (!fs.existsSync(contents)) return null;
  const stack = [contents];
  while (stack.length) {
    const dir = stack.pop();
    for (const e of fs.readdirSync(dir, { withFileTypes: true })) {
      const p = path.join(dir, e.name);
      if (e.isDirectory()) stack.push(p);
      else if (e.isFile() && e.name.toLowerCase().endsWith('.vst3')) return p;
    }
  }
  return null;
}

/** Find the built bundle directory inside the CMake build tree. */
function findBuiltBundle(cmakeBuildDir, ext) {
  const candidates = [
    path.join(cmakeBuildDir, 'VST3', 'Release'),
    path.join(cmakeBuildDir, 'VST3', 'RelWithDebInfo'),
    path.join(cmakeBuildDir, 'VST3'),
    path.join(cmakeBuildDir, 'Release'),
    cmakeBuildDir,
  ];
  for (const dir of candidates) {
    if (!fs.existsSync(dir)) continue;
    for (const e of fs.readdirSync(dir, { withFileTypes: true })) {
      if (e.isDirectory() && e.name.toLowerCase().endsWith(ext)) return path.join(dir, e.name);
    }
  }
  return null;
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

function main() {
  const argv = process.argv.slice(2);
  const flags = new Map();
  const positional = [];
  const valueFlags = new Set(['--target', '--build-dir', '--sdk', '--arch', '--generator', '--kind', '--engine', '--sample', '--root']);
  for (let i = 0; i < argv.length; i += 1) {
    const a = argv[i];
    if (!a.startsWith('--')) {
      positional.push(a);
    } else if (valueFlags.has(a)) {
      const v = argv[i + 1];
      if (v === undefined || v.startsWith('--')) fail(`missing value for ${a}`);
      flags.set(a, v);
      i += 1;
    } else if (a === '--no-build' || a === '--help' || a === '-h') {
      flags.set(a, true);
    } else {
      fail(`unknown flag ${a}`);
    }
  }
  const USAGE = 'usage: node tools/export-plugin.mjs <project.json> <outDir> [--target win|mac] [--kind effect|instrument] [--engine synth|sampler] [--sample <file.wav> [--root <0..127>]] [--no-build] [--build-dir <dir>] [--sdk <vst3sdkDir>] [--arch universal|native] [--generator <name>]';
  if (flags.has('--help') || flags.has('-h')) {
    console.log(USAGE);
    return;
  }
  if (positional.length !== 2) {
    fail(USAGE);
  }
  const noBuild = flags.has('--no-build');
  const hostTarget = process.platform === 'darwin' ? 'mac' : (process.platform === 'win32' ? 'win' : null);
  const target = flags.get('--target') || hostTarget;
  if (target !== 'win' && target !== 'mac') fail(`unsupported target: ${target} (use win or mac)`);
  if (!noBuild && target !== hostTarget) {
    fail(`target '${target}' can only be built on ${target === 'mac' ? 'macOS' : 'Windows'} (this host is ${process.platform}); use --no-build to only generate sources`);
  }
  const archMode = flags.get('--arch') || (process.env.LK_MAC_ARCH || 'universal');
  if (archMode !== 'universal' && archMode !== 'native') fail(`--arch must be universal or native (got ${archMode})`);

  const [projectPath, outDirArg] = positional;
  if (!fs.existsSync(projectPath)) fail(`project file not found: ${projectPath}`);

  let spec;
  try {
    spec = JSON.parse(fs.readFileSync(projectPath, 'utf8'));
  } catch (e) {
    fail(`invalid JSON in ${projectPath}: ${e.message}`);
  }

  const t0 = Date.now();
  const kind = flags.get('--kind') || (spec && spec.plugin && spec.plugin.kind) || 'effect';
  if (kind !== 'effect' && kind !== 'instrument') {
    fail(`--kind must be effect or instrument (got "${kind}")`);
  }
  let engine = flags.get('--engine') || (spec && spec.plugin && spec.plugin.engine) || 'synth';
  if (kind !== 'instrument') engine = 'synth';
  if (kind === 'instrument' && engine !== 'synth' && engine !== 'sampler') {
    fail(`--engine must be synth or sampler (got "${engine}")`);
  }
  let rootNote = 60;
  if (flags.has('--root')) {
    rootNote = Number(flags.get('--root'));
    if (!Number.isInteger(rootNote) || rootNote < 0 || rootNote > 127) {
      fail(`--root must be an integer 0..127 (got "${flags.get('--root')}")`);
    }
  }
  let sample = null;
  const desc = kind === 'instrument'
    ? compileInstrumentSpec(spec, {
        engine,
        rootNote,
        sample: (() => {
          if (!flags.has('--sample')) return null;
          const wavPath = flags.get('--sample');
          if (!fs.existsSync(wavPath)) fail(`sample file not found: ${wavPath}`);
          return parseWav(wavPath);
        })(),
      })
    : compileSpec(spec);
  if (kind === 'instrument' && desc.sample) sample = desc.sample;
  const { plugin, name, nodes, params } = desc;
  const uid = uidFromIdentity(plugin.identity);
  const slug = slugify(name);
  const sdkDir = path.resolve(flags.get('--sdk') || DEFAULT_SDK_DIR);

  const outDir = path.resolve(outDirArg);
  fs.mkdirSync(outDir, { recursive: true });
  const buildDir = path.resolve(flags.get('--build-dir') || path.join(outDir, `build-${slug}`));
  const cmakeBuildDir = path.join(buildDir, 'build');
  rmrf(buildDir);
  fs.mkdirSync(path.join(buildDir, 'generated'), { recursive: true });
  fs.mkdirSync(path.join(buildDir, 'dsp', 'include', 'lk'), { recursive: true });

  // Copy wrapper + core DSP sources into the generated build directory so the
  // export is reproducible from <buildDir> alone.
  fs.copyFileSync(WRAPPER_SRC, path.join(buildDir, 'wrapper.cpp'));
  for (const f of ['creator_chain.h', 'creator_delay.h', 'creator_synth.h', 'creator_sampler.h', 'creator_envelope.h', 'creator_arp.h', 'creator_seq.h']) {
    fs.copyFileSync(path.join(DSP_ROOT, 'include', 'lk', f), path.join(buildDir, 'dsp', 'include', 'lk', f));
  }
  for (const f of ['creator_chain.cpp', 'creator_seq.cpp', 'creator_delay.cpp', 'creator_synth.cpp', 'creator_sampler.cpp', 'creator_arp.cpp']) {
    fs.copyFileSync(path.join(DSP_ROOT, 'src', f), path.join(buildDir, 'dsp', f));
  }
  fs.writeFileSync(
    path.join(buildDir, 'generated', 'lk_generated_config.h'),
    generateConfigHeader({ ...desc, kind: desc.kind || 'effect', engine: desc.engine || 'synth', sample: desc.sample || null }),
  );
  const hasSample = !!(desc.sample && desc.sample.data && desc.sample.data.length);
  if (hasSample) {
    fs.writeFileSync(path.join(buildDir, 'generated', 'lk_sample_data.h'), generateSampleHeader(desc.sample));
  }
  let auInfo = null;
  if (target === 'mac') {
    auInfo = generateAuInfoPlist({ plugin, name, slug, kind });
    fs.writeFileSync(path.join(buildDir, 'generated', 'au-info.plist'), auInfo.text);
  }
  fs.writeFileSync(path.join(buildDir, 'CMakeLists.txt'), generateCMakeLists({ plugin, name, slug, sdkDir, target, hasSample }));
  // Keep the original project document next to the generated sources.
  fs.writeFileSync(path.join(buildDir, 'project.json'), JSON.stringify(spec, null, 2) + '\n');

  const summary = {
    ok: false,
    target,
    host: process.platform,
    kind,
    engine: kind === 'instrument' ? engine : null,
    plugin: {
      name, slug, vendor: plugin.vendor, version: plugin.version, identity: plugin.identity, fuid: uid.fuid,
      ...(auInfo ? { auSubtype: auInfo.subtype, auManufacturer: auInfo.manufacturer, bundleId: auInfo.bundleId } : {}),
    },
    nodes: nodes.map((n) => ({ id: n.id, module: n.module, code: n.code, paramCount: n.paramCount })),
    paramCount: params.length,
    params: params.map((p) => ({ tag: p.tag, title: p.title, units: p.units || null, min: p.min, max: p.max, def: p.def, isBool: p.isBool, steps: p.steps || 0 })),
    ...(sample ? {
      sample: {
        file: toNative(sample.file),
        frames: sample.frames,
        sampleRate: sample.sampleRate,
        channels: sample.channels,
        bits: sample.bits,
        format: sample.format === 3 ? 'float32' : `pcm${sample.bits}`,
        sha256: sample.sha256,
        rootNote,
      },
    } : {}),
    buildDir: toNative(buildDir),
    bundle: null,
    dll: null,
    bytes: null,
    sha256: null,
    moduleinfo: null,
    au: null,
    buildSkipped: noBuild,
  };

  if (noBuild) {
    summary.ok = true;
    console.log(JSON.stringify(summary, null, 2));
    return;
  }

  const sdkState = ensureSdk(sdkDir, target);
  if (!sdkLooksComplete(sdkDir, target)) fail(`VST3 SDK at ${toNative(sdkDir)} is incomplete after ensureSdk`);
  const cmake = resolveCmake();
  const logFile = path.join(buildDir, 'build.log');
  fs.writeFileSync(logFile, '');

  const isMac = target === 'mac';
  const generator = flags.get('--generator') || process.env.LK_GENERATOR
    || (isMac ? 'Xcode' : detectWindowsGenerator());

  const configureArgs = [
    '-S', toNative(buildDir),
    '-B', toNative(cmakeBuildDir),
    '-G', generator,
  ];
  if (!isMac && /Visual Studio/i.test(generator)) configureArgs.push('-A', 'x64');
  configureArgs.push(`-DLK_VST3SDK_DIR=${toNative(sdkDir)}`);
  configureArgs.push('-DCMAKE_POLICY_VERSION_MINIMUM=3.5');
  if (isMac) {
    // Ad-hoc signing by default; the workflow may re-sign with a Developer ID cert.
    // (The SDK's default identity is "Apple Development", which fails on runners.)
    const certIdentity = process.env.LK_MAC_CODESIGN_IDENTITY || '-';
    configureArgs.push(`-DSMTG_DISABLE_CODE_SIGNING=ON`);
    configureArgs.push(`-DCMAKE_XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY=${certIdentity}`);
    // Explicit AudioUnitSDK path (the SDK also auto-detects <sdk>/external.apple.audiounitsdk).
    configureArgs.push(`-DSMTG_AUDIOUNIT_SDK_PATH=${toNative(path.join(sdkDir, AUDIOUNITSDK_DIRNAME))}`);
    if (archMode === 'universal') {
      configureArgs.push('-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64');
    } else {
      configureArgs.push('-DSMTG_BUILD_UNIVERSAL_BINARY=OFF');
      configureArgs.push(`-DCMAKE_OSX_ARCHITECTURES=${process.arch === 'arm64' ? 'arm64' : 'x86_64'}`);
    }
  }

  const cfgSecs = runLogged(cmake, configureArgs, logFile, 'cmake configure', 900_000);

  const buildTargets = isMac ? [TARGET_NAME, AU_TARGET_NAME] : [TARGET_NAME];
  let buildSecs = 0;
  for (const bt of buildTargets) {
    buildSecs += runLogged(
      cmake,
      ['--build', toNative(cmakeBuildDir), '--config', 'Release', '--target', bt, '--parallel'],
      logFile,
      `cmake build (${bt})`,
      2_400_000,
    );
  }

  // Locate the built VST3 bundle (the SDK places it under <build>/VST3/<Config>/).
  const builtBundle = findBuiltBundle(cmakeBuildDir, '.vst3');
  if (!builtBundle) {
    const tail = fs.readFileSync(logFile, 'utf8').split(/\r?\n/).slice(-50).join('\n');
    fail(`build finished but no .vst3 bundle found under ${cmakeBuildDir}\n${tail}`);
  }
  const finalBundle = path.join(outDir, path.basename(builtBundle));
  rmrf(finalBundle);
  copyDir(builtBundle, finalBundle);

  const dll = findBundleBinary(finalBundle);
  if (!dll) fail(`bundle ${finalBundle} has no inner plug-in binary`);
  const stat = fs.statSync(dll);
  const sha256 = sha256File(dll);
  const moduleInfo = path.join(finalBundle, 'Contents', 'Resources', 'moduleinfo.json');

  summary.ok = true;
  summary.bundle = toNative(finalBundle);
  summary.dll = toNative(dll);
  summary.bytes = stat.size;
  summary.sha256 = sha256;
  summary.moduleinfo = fs.existsSync(moduleInfo) ? toNative(moduleInfo) : null;

  if (isMac) {
    const builtAu = findBuiltBundle(cmakeBuildDir, '.component');
    if (!builtAu) {
      const tail = fs.readFileSync(logFile, 'utf8').split(/\r?\n/).slice(-50).join('\n');
      fail(`build finished but no .component (AU) bundle found under ${cmakeBuildDir}\n${tail}`);
    }
    const finalAu = path.join(outDir, path.basename(builtAu));
    rmrf(finalAu);
    copyDir(builtAu, finalAu);

    // The SDK's AU target only symlinks `Contents/Resources/plugin.vst3` to the
    // build-tree VST3. Replace that with a real copy of the VST3 bundle so the
    // .component is self-contained and the exported artifact is relocatable.
    const embedded = path.join(finalAu, 'Contents', 'Resources', 'plugin.vst3');
    rmrf(embedded);
    fs.mkdirSync(path.dirname(embedded), { recursive: true });
    copyDir(finalBundle, embedded);

    const auBin = findBundleBinary(finalAu);
    if (!auBin) fail(`AU bundle ${finalAu} has no inner binary`);
    const auStat = fs.statSync(auBin);
    const auSha = sha256File(auBin);
    summary.au = {
      bundle: toNative(finalAu),
      binary: toNative(auBin),
      bytes: auStat.size,
      sha256: auSha,
      embeddedVst3: toNative(embedded),
      embeddedVst3Binary: toNative(path.join(embedded, 'Contents', 'MacOS', path.basename(dll))),
      embeddedVst3Exists: fs.existsSync(path.join(embedded, 'Contents')),
    };
  }

  summary.sdk = {
    dir: toNative(sdkDir),
    tag: VST3SDK_TAG,
    commit: VST3SDK_COMMIT,
    clonedThisRun: sdkState.cloned,
    ...(isMac ? { audioUnitSdk: toNative(path.join(sdkDir, AUDIOUNITSDK_DIRNAME)) } : {}),
  };
  summary.generator = generator;
  if (isMac) {
    summary.mac = {
      archMode,
      architectures: archMode === 'universal' ? ['arm64', 'x86_64'] : [process.arch],
      signed: false,
      note: 'ad-hoc / unsigned unless the workflow re-signs with a Developer ID Application certificate',
    };
  }
  summary.timing = {
    configureSeconds: cfgSecs,
    buildSeconds: buildSecs,
    totalSeconds: Number(((Date.now() - t0) / 1000).toFixed(1)),
  };
  fs.writeFileSync(path.join(outDir, `${slug}.export.json`), JSON.stringify(summary, null, 2) + '\n');
  console.log(JSON.stringify(summary, null, 2));
}

main();
