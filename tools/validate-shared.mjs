#!/usr/bin/env node
// Validates shared/config JSON schemas/versions and shared/shaders manifests.
// Run with: node tools/validate-shared.mjs [--shaders]
import { readFileSync, existsSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const CONFIG = join(ROOT, 'shared', 'config');
const SHADERS = join(ROOT, 'shared', 'shaders');
let errors = 0;
const fail = (m) => { errors++; console.error('config: ' + m); };
const isNum = (v) => typeof v === 'number' && Number.isFinite(v);
const isStr = (v) => typeof v === 'string' && v.length > 0;
const isVec3 = (v) => Array.isArray(v) && v.length === 3 && v.every(isNum);

function load(name) {
  const p = join(CONFIG, name + '.json');
  if (!existsSync(p)) { fail('missing ' + name + '.json'); return null; }
  try {
    const d = JSON.parse(readFileSync(p, 'utf8'));
    if (d.version !== 1) fail(`${name}.json version must be 1`);
    return d;
  } catch (e) { fail(`${name}.json parse error: ${e.message}`); return null; }
}

const gameplay = load('gameplay');
if (gameplay) {
  if (!isNum(gameplay.defaultSeed)) fail('gameplay.defaultSeed');
  if (!Array.isArray(gameplay.models) || gameplay.models.length === 0) fail('gameplay.models');
  for (const m of gameplay.models ?? []) {
    if (!isStr(m.name) || !isStr(m.directory) || !Number.isInteger(m.detail)) fail('gameplay.models entry ' + m.name);
    for (const f of [...(m.engineFlares ?? []), ...(m.colorFlares ?? [])]) if (!isVec3(f)) fail('model flare ' + m.name);
  }
  if (!Array.isArray(gameplay.teams) || gameplay.teams.length < 2) fail('gameplay.teams');
  for (const t of gameplay.teams ?? []) {
    if (!isStr(t.name) || !isVec3(t.color) || t.color.some((c) => c < 0 || c > 1)) fail('team ' + t.name);
  }
  if (!Array.isArray(gameplay.skirmishTeams) || gameplay.skirmishTeams.length !== 4) fail('gameplay.skirmishTeams');
  if (!Array.isArray(gameplay.voices) || !Array.isArray(gameplay.sfx)) fail('gameplay voices/sfx');
}
const graphics = load('graphics');
if (graphics) {
  for (const [k, v] of Object.entries(graphics.skyHsb ?? {})) {
    if (!k.startsWith('Sky') || !isVec3(v)) fail('graphics.skyHsb ' + k);
  }
  if (!graphics.textures || typeof graphics.textures !== 'object') fail('graphics.textures');
  if (!isNum(graphics.renderDefaults?.detail) || !isNum(graphics.renderDefaults?.distance)) fail('graphics.renderDefaults');
}
const physics = load('physics');
if (physics) {
  const req = ['SSTT', 'SS1', 'SS1R', 'FRAG', 'STATIC', 'ISTATIC', 'BULLET', 'MISSILE', 'EMPTY'];
  for (const k of req) {
    const p = physics.presets?.[k];
    if (!p) { fail('physics preset missing ' + k); continue; }
    if (!isNum(p.accelMax) || !isNum(p.velMax) || !isNum(p.maxAngular)) fail('physics preset values ' + k);
    if (typeof p.reSpawns !== 'boolean' || typeof p.collector !== 'boolean') fail('physics preset flags ' + k);
    if (!['Interactive', 'Environment', 'Uncollidable'].includes(p.objectType)) fail('physics objectType ' + k);
  }
}
const audio = load('audio');
if (audio) {
  if (!isStr(audio.music?.file) || !isNum(audio.music?.defaultVolume)) fail('audio.music');
  if (!Array.isArray(audio.voices) || audio.voices.length !== 17) fail('audio.voices count');
  if (!Array.isArray(audio.sfx) || audio.sfx.length !== 8) fail('audio.sfx count');
}
const controls = load('controls');
if (controls) {
  if (!Array.isArray(controls.actions) || !controls.actions.includes('fire')) fail('controls.actions');
  if (!isNum(controls.touch?.stickBackSize) || !isNum(controls.touch?.stickDeadzone)) fail('controls.touch');
}
const devices = load('device-profiles');
if (devices) {
  for (const name of ['low', 'medium', 'high', 'ultra']) {
    const p = devices.profiles?.[name];
    if (!p) { fail('device profile missing ' + name); continue; }
    if (!isNum(p.renderScale) || p.renderScale <= 0 || p.renderScale > 2) fail('profile renderScale ' + name);
    if (!Number.isInteger(p.targetFps) || p.targetFps <= 0) fail('profile targetFps ' + name);
    if (typeof p.motionBlur !== 'boolean') fail('profile motionBlur ' + name);
  }
}
const protocol = load('protocol');
if (protocol) {
  if (protocol.protocolVersion !== 1 || protocol.frameHeaderBytes !== 8) fail('protocol header');
  if (protocol.snapshotHz !== 30) fail('protocol snapshotHz');
  if (protocol.gameMessages?.Scene !== 100 || protocol.gameMessages?.Error !== 65535) fail('protocol message ids');
  if (protocol.nostrKinds?.Room !== 30333) fail('protocol nostr kinds');
}

// Shader manifest/interface sanity.
const smPath = join(SHADERS, 'shaders.json');
if (!existsSync(smPath)) fail('shared/shaders/shaders.json missing');
else {
  const sm = JSON.parse(readFileSync(smPath, 'utf8'));
  if (sm.version !== 1) fail('shaders.json version');
  for (const [name, spec] of Object.entries(sm.programs ?? {})) {
    for (const key of ['vert', 'frag']) {
      if (!spec[key] || !existsSync(join(SHADERS, spec[key]))) fail(`shader ${name}.${key} missing file`);
    }
    if (!Array.isArray(spec.uniforms) || !Array.isArray(spec.samplers)) fail(`shader ${name} uniform lists`);
  }
  // Ensure no backend directory duplicates full shader implementations.
  for (const dup of ['shared/shaders/vulkan', 'shared/shaders/webgl', 'shared/shaders/android']) {
    if (existsSync(join(ROOT, dup))) fail(`duplicated backend shader directory exists: ${dup}`);
  }
}

if (errors > 0) {
  console.error(`validate-shared: ${errors} error(s)`);
  process.exit(1);
}
console.log('validate-shared: ok');
