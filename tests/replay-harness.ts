// Headless TS simulation runner for deterministic TS/C++ replay parity tests.
// Builds a real GameInstance with a fake Renderer/RC (no WebGL) using the
// canonical shared model radii and level JSON, then drives fixed input ticks.
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { GameInstance } from '../src/game/instance';
import { defaultOptions } from '../src/game/resources';
import type { LevelDef } from '../src/game/levels';
import type { ModelData } from '../src/game/objects';

export interface ReplayInput {
  throttle: number;
  stickX: number;
  stickY: number;
  fire: boolean;
  homing: boolean;
  nitro: boolean;
}

export interface ReplayScenario {
  name: string;
  level: string;
  file: string;
  ticks: number;
  dtMs: number;
  countdownMs: number;
  input: ReplayInput;
  checkpoints: number[];
  /** Optional named objects (AI ships, etc.) captured in each snapshot. */
  probes?: string[];
  /** Optional per-scenario tolerance overrides. */
  tolerances?: Partial<{ pos: number; vel: number; rot: number; teamTimeMs: number }>;
}

export interface ReplayProbeSnapshot {
  pos: [number, number, number];
  rot: [number, number, number, number];
}

export interface ReplaySnapshot {
  tick: number;
  pos: [number, number, number];
  vel: [number, number, number];
  rot: [number, number, number, number];
  teamTimeMs: number;
  pathRemaining: number;
  objects: number;
  probes?: Record<string, ReplayProbeSnapshot>;
}

export interface ReplayFixture {
  version: number;
  description?: string;
  tolerances: {
    pos: number;
    vel: number;
    rot: number;
    teamTimeMs: number;
  };
  scenarios: (ReplayScenario & { snapshots: ReplaySnapshot[] })[];
}

function fakeModels(root: string): Map<string, ModelData> {
  const sim = JSON.parse(readFileSync(join(root, 'shared/assets/models/SIM.json'), 'utf8'));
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
      name: alias, solid: [gpu as any], color: [gpu as any],
      tex: null, texes: null, icon: null,
      flares: { engine: [], color: [] }, friction: 1, detail: 1,
    });
  }
  return models;
}

export async function createTsGame(scenario: ReplayScenario, root = process.cwd()): Promise<{
  gi: GameInstance; rc: any; renderer: any;
}> {
  const models = fakeModels(root);
  const opts = {
    ...defaultOptions(),
    billboards: false, partyMode: false, showMs: false,
    username: 'Infinity Fan', distance: 192, detail: 2,
    aimbot: 'rookie', axisX: false, axisY: false,
  };
  let seed = 123456789;
  const rc: any = {
    options: opts,
    random: () => { seed = (seed * 1664525 + 1013904223) >>> 0; return seed / 4294967296; },
    model: (n: string) => models.get(n) ?? null,
    tex: () => null,
    cloudTextures: () => [],
    preload: async () => {},
    playSfx: () => {},
    playVoice: () => '',
    baseUrl: (p: string) => p,
  };
  const renderer: any = {
    camera: { far: opts.distance, lookAtObject: () => {}, lookAtPosition: () => {} },
    frustum: new Float32Array(24),
    gl: {},
    trackDraws: () => {},
  };
  const level = JSON.parse(readFileSync(join(root, 'shared/assets/levels', scenario.file), 'utf8')) as LevelDef;
  level.key = scenario.level;
  const gi = await GameInstance.create(renderer, rc, level, '');
  gi.startCountdownMs = scenario.countdownMs;
  return { gi, rc, renderer };
}

export async function runTsReplay(scenario: ReplayScenario, root = process.cwd()): Promise<ReplaySnapshot[]> {
  const { gi } = await createTsGame(scenario, root);
  // Fixed input: bypass Control's touch/keyboard smoothing and inject values.
  gi.control.update = () => {};
  gi.control.analogStick.value = { x: scenario.input.stickX, y: scenario.input.stickY };
  gi.control.analogAcel.value = scenario.input.throttle;
  gi.control.fireButton.value = scenario.input.fire;
  gi.control.homingButton.value = scenario.input.homing;
  gi.control.nitroButton.value = scenario.input.nitro;
  const want = new Set(scenario.checkpoints);
  const out: ReplaySnapshot[] = [];
  for (let i = 1; i <= scenario.ticks; i++) {
    gi.update(scenario.dtMs);
    if (want.has(i)) {
      const s = gi.selectedObject!;
      const t1 = gi.teams.get('team1');
      const snap: ReplaySnapshot = {
        tick: i,
        pos: [s.pos[0], s.pos[1], s.pos[2]],
        vel: [s.vel[0], s.vel[1], s.vel[2]],
        rot: [s.rot[0], s.rot[1], s.rot[2], s.rot[3]],
        teamTimeMs: t1 ? t1.timeMs : 0,
        pathRemaining: gi.map.path.length,
        objects: gi.objects.size,
      };
      if (scenario.probes && scenario.probes.length > 0) {
        snap.probes = {};
        for (const name of scenario.probes) {
          const o = gi.objects.get(name) as any;
          snap.probes[name] = {
            pos: [o.pos[0], o.pos[1], o.pos[2]],
            rot: [o.rot[0], o.rot[1], o.rot[2], o.rot[3]],
          };
        }
      }
      out.push(snap);
    }
  }
  return out;
}

export function loadReplayFixture(root = process.cwd()): ReplayFixture {
  return JSON.parse(readFileSync(join(root, 'shared/config/replay-parity.json'), 'utf8')) as ReplayFixture;
}
