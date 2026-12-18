// NetGame over the WebAssembly local authoritative session: countdown/HUD,
// input, result frame, local score + ghost persistence through the real
// GameInstance/NetGame finish path (no WebGL needed).
import { readFileSync, readdirSync } from 'node:fs';
import { join } from 'node:path';
import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { NetGame } from '../src/game/netgame';
import { createBridgeFromRaw, LocalWasmTransport } from '../src/game/wasm/sharedsim';
import { effectiveLevelJson } from '../src/game/agents';
import { defaultOptions } from '../src/game/resources';
import type { LevelDef } from '../src/game/levels';
import type { ModelData } from '../src/game/objects';
import { mp } from '../src/game/mp/manager';

const ROOT = process.cwd();
const realWindow = (globalThis as { window?: unknown }).window;
const realLocalStorage = (globalThis as { localStorage?: unknown }).localStorage;

function makeStorage(): Storage {
  const map = new Map<string, string>();
  return {
    get length() { return map.size; },
    clear: () => map.clear(),
    getItem: (k) => map.get(k) ?? null,
    key: (i) => [...map.keys()][i] ?? null,
    removeItem: (k) => { map.delete(k); },
    setItem: (k, v) => { map.set(k, String(v)); },
  };
}

function fakeModels(): Map<string, ModelData> {
  const sim = JSON.parse(readFileSync(join(ROOT, 'shared/assets/models/SIM.json'), 'utf8'));
  const models = new Map<string, ModelData>();
  for (const [alias, base] of Object.entries<string>(sim.aliases)) {
    const m = sim.models[base];
    const radius = m.solid?.radius ?? m.color?.radius ?? 1;
    const gpu = {
      meshes: [], materials: [],
      boundingSphere: { center: [0, 0, 0], radius },
      boundingBox: { min: [0, 0, 0], max: [0, 0, 0] },
      source: '',
    };
    models.set(alias, {
      name: alias, solid: [gpu as never], color: [gpu as never],
      tex: null, texes: null, icon: null,
      flares: { engine: [], color: [] }, friction: 1, detail: 1,
    });
  }
  return models;
}

function makeFakes() {
  const models = fakeModels();
  const opts = {
    ...defaultOptions(), billboards: false, partyMode: false, showMs: false,
    distance: 192, detail: 2, aimbot: 'rookie',
  };
  const rc = {
    options: opts,
    random: () => 0.5,
    model: (n: string) => models.get(n) ?? null,
    tex: () => null,
    cloudTextures: () => [],
    preload: async () => {},
    playSfx: () => {},
    playVoice: () => '',
    baseUrl: (p: string) => p,
  };
  const renderer = {
    camera: { far: opts.distance, lookAtObject: () => {}, lookAtPosition: () => {} },
    frustum: new Float32Array(24),
    gl: {},
    trackDraws: () => {},
  };
  return { rc, renderer };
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

describe('NetGame on the Web WASM local session', () => {
  beforeEach(() => {
    (globalThis as { window?: unknown }).window = {
      setTimeout: globalThis.setTimeout.bind(globalThis),
      clearTimeout: globalThis.clearTimeout.bind(globalThis),
      setInterval: globalThis.setInterval.bind(globalThis),
      clearInterval: globalThis.clearInterval.bind(globalThis),
      location: { protocol: 'http:', hostname: 'localhost', host: 'localhost', search: '', hash: '', href: 'http://localhost/' },
    };
    (globalThis as { localStorage?: unknown }).localStorage = makeStorage();
    // Finish-path profile publishing is network I/O; the local board/ghost is
    // what this test verifies.
    (mp as unknown as { fetchNostr: () => Promise<unknown[]> }).fetchNostr = async () => [];
    (mp as unknown as { publishNostr: () => Promise<boolean> }).publishNostr = async () => true;
  });

  afterEach(() => {
    (globalThis as { window?: unknown }).window = realWindow;
    (globalThis as { localStorage?: unknown }).localStorage = realLocalStorage;
  });

  it('finishes a match and saves the local score/ghost through the WASM session', async () => {
    const bridge = await createBridgeFromRaw(
      readFileSync(join(ROOT, 'shared/assets/models/SIM.json'), 'utf8'),
      levelBundleJson(),
    );
    const levelPath = join(ROOT, 'shared/assets/levels/SinglePlayer_TT_Easy_01_Level.json');
    const def = { ...JSON.parse(readFileSync(levelPath, 'utf8')), key: 'tt-easy-01' } as LevelDef;
    const roster = [
      { id: 'HS1', name: 'HS1', role: 'player' as const, team: 'team1', ai: '', enabled: true, added: false },
    ];
    // Short deterministic time-trial goal so the real C++ goal/Result path runs
    // quickly without flying the full track.
    const effective = effectiveLevelJson(def, roster);
    effective.goals = [{ reward: 'Victory', message: 'test done', goals: [{ name: 'MoreTime', value: '00:00:01' }] }];
    const transport = new LocalWasmTransport(bridge, {
      levelKey: 'tt-easy-01',
      levelJson: JSON.stringify(effective),
      countdownMs: 0,
      aimbot: 'rookie',
    });
    const { rc, renderer } = makeFakes();
    const gi = await NetGame.openTransport(
      renderer as never, rc as never, transport, 'tt-easy-01',
      { savefile: 'TT_E_01.svg', ghostFile: 'TT_E_01.ghs' },
    );
    const settle = async (): Promise<void> => {
      for (let i = 0; i < 4; i++) await new Promise((r) => setTimeout(r, 0));
    };
    await settle();
    expect(gi.gameType).toBe('TT');
    expect(gi.selectedObject).toBeTruthy();
    expect(gi.finished).toBe(false);
    expect(gi.result).toBeNull();

    const startPos = Array.from(gi.selectedObject!.pos);
    // Hold throttle: the shared C++ HILocal must move the ship.
    gi.control.update = () => {};
    gi.control.analogAcel.value = 1;
    for (let i = 0; i < 12; i++) {
      gi.update(33.3334);
      await settle();
    }
    expect(Math.hypot(
      gi.selectedObject!.pos[0] - startPos[0],
      gi.selectedObject!.pos[1] - startPos[1],
      gi.selectedObject!.pos[2] - startPos[2],
    )).toBeGreaterThan(1);
    expect(gi.ghostRecords.length).toBeGreaterThan(2);
    expect(gi.result).toBeNull();

    for (let i = 0; i < 40 && !gi.result; i++) {
      gi.update(33.3334);
      await settle();
    }
    expect(gi.result).not.toBeNull();
    expect(gi.result!.won).toBe(true);
    expect(gi.result!.reward).toBe('Victory');
    expect(gi.result!.message).toBe('test done');
    expect(gi.ghostRecords.length).toBeGreaterThan(10);
    expect(localStorage.getItem('TT_E_01.ghs')).toBeTruthy();
    const scores = JSON.parse(localStorage.getItem('TT_E_01.svg') ?? '[]');
    expect(Array.isArray(scores)).toBe(true);
    expect(scores.length).toBeGreaterThan(0);

    gi.dispose();
    transport.close();
  });
});
