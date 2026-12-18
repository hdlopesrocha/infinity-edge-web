// Web shared-simulation gate: the committed WebAssembly module must be built
// from the current shared/engine sources and replay the canonical fixture
// inside the C++/WASM tolerances. Also exercises the local authoritative
// transport frames + briefing-roster effective level override.
import { createHash } from 'node:crypto';
import { readFileSync, readdirSync } from 'node:fs';
import { join } from 'node:path';
import { describe, expect, it } from 'vitest';
import { createBridgeFromRaw, LocalWasmTransport } from '../src/game/wasm/sharedsim';
import { effectiveLevelJson } from '../src/game/agents';
import { defaultOptions } from '../src/game/resources';
import { decodeMessage, encodeMessage } from '../src/game/net';
import {
  decodeEvents, decodeHud, decodeScene, decodeSnapshot, encodeInput, encodeJoin, GameMsg, Reader,
} from '../src/game/protocol';
import type { LevelDef } from '../src/game/levels';
import { loadReplayFixture } from './replay-harness';
import type { ReplayScenario, ReplaySnapshot } from './replay-harness';

const ROOT = process.cwd();
const SOURCES = [
  'shared/engine/src/json.cpp',
  'shared/engine/src/gzip.cpp',
  'shared/engine/src/proto.cpp',
  'shared/engine/src/sim_octree.cpp',
  'shared/engine/src/sim_objects.cpp',
  'shared/engine/src/sim_game.cpp',
  'shared/engine/src/ai.cpp',
  'shared/engine/src/match.cpp',
  'shared/engine/wasm/wasm_api.cpp',
];

function sourceHash(): string {
  const hash = createHash('sha256');
  for (const rel of SOURCES) {
    hash.update(rel + '\0');
    hash.update(readFileSync(join(ROOT, rel)));
    hash.update('\0');
  }
  return hash.digest('hex');
}

function levelBundleJson(): string {
  const dir = join(ROOT, 'shared/assets/levels');
  const bundle: Record<string, string> = {};
  for (const f of readdirSync(dir)) {
    if (f.endsWith('.json') && f !== 'INDEX.json') {
      bundle[f] = readFileSync(join(dir, f), 'utf8');
    }
  }
  return JSON.stringify(bundle);
}

function simJson(): string {
  return readFileSync(join(ROOT, 'shared/assets/models/SIM.json'), 'utf8');
}

function expectClose(label: string, actual: number, expected: number, tol: number): void {
  expect(Math.abs(actual - expected), `${label}: wasm=${actual} expected=${expected}`).toBeLessThanOrEqual(tol);
}

function compare(sc: ReplayScenario, actual: ReplaySnapshot, expected: ReplaySnapshot, base: {
  pos: number; vel: number; rot: number; teamTimeMs: number;
}): void {
  const tol = { ...base, ...(sc.tolerances ?? {}) };
  for (let i = 0; i < 3; i++) {
    expectClose(`${sc.name}@${actual.tick} pos[${i}]`, actual.pos[i], expected.pos[i], tol.pos);
    expectClose(`${sc.name}@${actual.tick} vel[${i}]`, actual.vel[i], expected.vel[i], tol.vel);
  }
  for (let i = 0; i < 4; i++) {
    expectClose(`${sc.name}@${actual.tick} rot[${i}]`, actual.rot[i], expected.rot[i], tol.rot);
  }
  expectClose(`${sc.name}@${actual.tick} teamTimeMs`, actual.teamTimeMs, expected.teamTimeMs, tol.teamTimeMs);
  expect(actual.pathRemaining, `${sc.name}@${actual.tick} pathRemaining`).toBe(expected.pathRemaining);
  expect(actual.objects, `${sc.name}@${actual.tick} objects`).toBe(expected.objects);
  for (const probe of sc.probes ?? []) {
    const a = actual.probes?.[probe];
    const e = expected.probes?.[probe];
    expect(a, `${sc.name} probe ${probe}`).toBeTruthy();
    expect(e, `${sc.name} expected probe ${probe}`).toBeTruthy();
    if (!a || !e) continue;
    for (let i = 0; i < 3; i++) expectClose(`${sc.name} ${probe}.pos[${i}]`, a.pos[i], e.pos[i], tol.pos);
    for (let i = 0; i < 4; i++) expectClose(`${sc.name} ${probe}.rot[${i}]`, a.rot[i], e.rot[i], tol.rot);
  }
}

describe('Web WASM shared simulation', () => {
  it('has a committed module built from the current shared engine sources', () => {
    const generated = readFileSync(join(ROOT, 'src/game/wasm/ie_wasm.js'), 'utf8');
    const m = /^\/\/ source-sha256: ([0-9a-f]{64})$/m.exec(generated);
    expect(m, 'rebuild with `source emsdk_env.sh && npm run wasm:build`').toBeTruthy();
    expect(m![1]).toBe(sourceHash());
  });

  it('matches the shared deterministic replay fixture', async () => {
    const fixture = loadReplayFixture();
    const bridge = await createBridgeFromRaw(simJson(), levelBundleJson());
    for (const sc of fixture.scenarios) {
      expect(
        bridge.gameCreate(sc.level, 123456789, sc.countdownMs, 192, false, false, false),
        bridge.lastError(),
      ).toBe(true);
      bridge.setInput(
        sc.input.stickX, sc.input.stickY, sc.input.throttle,
        sc.input.fire, sc.input.homing, sc.input.nitro,
      );
      let snapshotIndex = 0;
      for (let tick = 1; tick <= sc.ticks; tick++) {
        bridge.step(sc.dtMs);
        if (sc.checkpoints[snapshotIndex] !== tick) continue;
        const s = bridge.selectedSnapshot();
        expect(s, `${sc.name}@${tick} selected snapshot`).not.toBeNull();
        const snap = s!;
        const expected = sc.snapshots[snapshotIndex++];
        const probes: Record<string, { pos: [number, number, number]; rot: [number, number, number, number] }> = {};
        for (const name of sc.probes ?? []) {
          const p = bridge.probeSnapshot(name);
          expect(p, `${sc.name}@${tick} probe ${name}`).not.toBeNull();
          probes[name] = p!;
        }
        compare(sc, { tick, ...snap, probes }, expected, fixture.tolerances);
      }
      expect(snapshotIndex, sc.name).toBe(sc.snapshots.length);
    }
  });

  it('streams protocol frames through the local authoritative transport', async () => {
    const bridge = await createBridgeFromRaw(simJson(), levelBundleJson());
    const levelPath = join(ROOT, 'shared/assets/levels/SinglePlayer_CTF_Easy_Level.json');
    const def = { ...JSON.parse(readFileSync(levelPath, 'utf8')), key: 'ctf-easy' } as LevelDef;
    const roster = [
      { id: 'HS1', name: 'HS1', role: 'player' as const, team: 'team1', ai: '', enabled: true, added: false },
      { id: 'HS2', name: 'HS2', role: 'bot' as const, team: 'team2', ai: 'AIHunt', enabled: true, added: false },
      { id: 'BOT1', name: 'BOT1', role: 'bot' as const, team: 'team2', ai: 'AIGoRandomOffensive', enabled: true, added: true },
    ];
    const effective = effectiveLevelJson(def, roster);
    expect(effective.objects.some((o) => o.name === 'BOT1' && o.type === 'spaceShipRespawn')).toBe(true);
    expect(effective.actions.find((a) => a.from === 'HS2')?.name).toBe('AIHunt');

    const transport = new LocalWasmTransport(bridge, {
      levelKey: 'ctf-easy',
      levelJson: JSON.stringify(effective),
      countdownMs: 0,
      aimbot: defaultOptions().aimbot,
    });
    const rawFrames: Uint8Array[] = [];
    transport.onmessage = (data) => {
      rawFrames.push(data instanceof Uint8Array ? data.slice() : new Uint8Array(data.slice(0)));
    };
    const joinFrame = encodeMessage(GameMsg.Join, encodeJoin('ctf-easy', {
      smartAI: false, distance: 192, axisX: false, axisY: false,
    }));
    transport.send(joinFrame);
    expect(rawFrames.length).toBeGreaterThanOrEqual(3);
    const initial = await Promise.all(rawFrames.splice(0).map((f) => decodeMessage(f)));
    const types = initial.map((f) => f.type);
    expect(types).toContain(GameMsg.Scene);
    expect(types).toContain(GameMsg.Snapshot);
    expect(types).toContain(GameMsg.Hud);
    const scene = decodeScene(new Reader(initial[types.indexOf(GameMsg.Scene)].payload));
    expect(scene.levelKey).toBe('ctf-easy');
    expect(scene.playerId).toBeGreaterThan(0);
    const firstSnap = decodeSnapshot(
      new Reader(initial[types.indexOf(GameMsg.Snapshot)].payload), scene.mapSize / 2,
    );
    expect(firstSnap.spawns.some((s) => s.id === scene.playerId)).toBe(true);
    // Roster override applied: HS2 retagged to team2 and BOT1 spawned.
    expect(firstSnap.spawns.length).toBeGreaterThan(0);
    const firstHud = decodeHud(new Reader(initial[types.indexOf(GameMsg.Hud)].payload));
    expect(firstHud.finished).toBe(false);

    // Send throttle input and advance 30 ticks (1 s at 30 Hz).
    transport.send(encodeMessage(GameMsg.Input, encodeInput({
      stickX: 0, stickY: 0, throttle: 1, fire: false, homing: false, nitro: false,
    })));
    for (let i = 0; i < 30; i++) transport.pump(1000 / 30);
    const tickFrames = await Promise.all(rawFrames.splice(0).map((f) => decodeMessage(f)));
    const snapshots = tickFrames.filter((f) => f.type === GameMsg.Snapshot).map((f) => decodeSnapshot(new Reader(f.payload), scene.mapSize / 2));
    const huds = tickFrames.filter((f) => f.type === GameMsg.Hud).map((f) => decodeHud(new Reader(f.payload)));
    expect(snapshots.length).toBeGreaterThan(0);
    expect(huds.length).toBeGreaterThan(0);
    const lastHud = huds[huds.length - 1];
    expect(lastHud.speed).toBeGreaterThan(0);
    expect(lastHud.teams.find((t) => t.name === 'team1')!.timeMs).toBeGreaterThan(0);
    // Events frames are optional in a quiet tick; decode any present ones.
    for (const f of tickFrames.filter((x) => x.type === GameMsg.Events)) {
      expect(() => decodeEvents(new Reader(f.payload), scene.mapSize / 2)).not.toThrow();
    }
    transport.close();
  });
});
