// WASM hosted-room bridge: one shared C++ game streams per-view frames to the
// local host NetGame and every remote guest (used by WasmHostSession).
import { readFileSync, readdirSync } from 'node:fs';
import { join } from 'node:path';
import { describe, expect, it } from 'vitest';
import { createBridgeFromRaw, LocalWasmTransport } from '../src/game/wasm/sharedsim';
import { effectiveLevelJson } from '../src/game/agents';
import { decodeMessage, encodeMessage } from '../src/game/net';
import {
  decodeHud, decodeScene, decodeSnapshot, encodeInput, encodeJoin, GameMsg, Reader,
} from '../src/game/protocol';
import type { LevelDef } from '../src/game/levels';

const ROOT = process.cwd();

function simJson(): string {
  return readFileSync(join(ROOT, 'shared/assets/models/SIM.json'), 'utf8');
}

function levels(): string {
  const dir = join(ROOT, 'shared/assets/levels');
  const bundle: Record<string, string> = {};
  for (const f of readdirSync(dir)) {
    if (f.endsWith('.json') && f !== 'INDEX.json') bundle[f] = readFileSync(join(dir, f), 'utf8');
  }
  return JSON.stringify(bundle);
}

describe('WASM host bridge', () => {
  it('serves host + guest views from one shared simulation', async () => {
    const bridge = await createBridgeFromRaw(simJson(), levels());
    const def = {
      ...JSON.parse(readFileSync(join(ROOT, 'shared/assets/levels/SinglePlayer_CTF_Easy_Level.json'), 'utf8')),
      key: 'ctf-easy',
    } as LevelDef;
    const roster = [
      { id: 'HS1', name: 'HS1', role: 'player' as const, team: 'team1', ai: '', enabled: true, added: false },
      { id: 'HS2', name: 'HS2', role: 'bot' as const, team: 'team1', ai: 'AIGoRandomOffensive', enabled: true, added: false },
      { id: 'AS1', name: 'AS1', role: 'bot' as const, team: 'team2', ai: 'AIGoRandomOffensive', enabled: true, added: false },
    ];
    let clock = 1000;
    const transport = new LocalWasmTransport(bridge, {
      levelKey: 'ctf-easy',
      levelJson: JSON.stringify(effectiveLevelJson(def, roster)),
      countdownMs: 0,
      aimbot: 'rookie',
      hostTeam: 'team2',
    }, () => clock);
    const hostFrames: Uint8Array[] = [];
    transport.onmessage = (data) => hostFrames.push(data instanceof Uint8Array ? data.slice() : new Uint8Array(data.slice()));
    transport.send(encodeMessage(GameMsg.Join, encodeJoin('ctf-easy', {
      smartAI: false, distance: 192, axisX: false, axisY: false,
    })));
    const decodeAll = async (frames: Uint8Array[]) => Promise.all(frames.splice(0).map((f) => decodeMessage(f)));
    const hostInitial = await decodeAll(hostFrames);
    const hostScene = decodeScene(new Reader(hostInitial.find((f) => f.type === GameMsg.Scene)!.payload));
    const hostSnap = decodeSnapshot(
      new Reader(hostInitial.find((f) => f.type === GameMsg.Snapshot)!.payload), hostScene.mapSize / 2,
    );
    const hostSpawn = hostSnap.spawns.find((s) => s.id === hostScene.playerId)!;
    expect(hostScene.teams[hostSpawn.teamIdx].name).toBe('team2');

    // Add a guest on team1 and send its Join frame.
    const guestId = bridge.hostAddGuest('ab'.repeat(32), 'WingPilot', 'team1');
    expect(guestId).toBeGreaterThan(0);
    bridge.hostSetGuestTeam(guestId, 'team1');
    const guestJoin = encodeMessage(GameMsg.Join, encodeJoin('ctf-easy', {
      smartAI: false, distance: 192, axisX: false, axisY: false,
    }));
    expect(bridge.hostGuestFrame(guestId, guestJoin, clock)).toBe(true);
    const guestFrames = (): Uint8Array[] => {
      const out: Uint8Array[] = [];
      for (;;) {
        const f = bridge.hostPollGuestFrame(guestId);
        if (!f) break;
        out.push(f);
      }
      return out;
    };
    const guestInitial = await Promise.all(guestFrames().map((f) => decodeMessage(f)));
    const guestScene = decodeScene(new Reader(guestInitial.find((f) => f.type === GameMsg.Scene)!.payload));
    expect(guestScene.playerId).not.toBe(hostScene.playerId);
    const guestSnap = decodeSnapshot(
      new Reader(guestInitial.find((f) => f.type === GameMsg.Snapshot)!.payload), guestScene.mapSize / 2,
    );
    const guestSpawn = guestSnap.spawns.find((s) => s.id === guestScene.playerId)!;
    expect(guestScene.teams[guestSpawn.teamIdx].name).toBe('team1');
    expect(guestInitial.find((f) => f.type === GameMsg.Hud)).toBeTruthy();

    // Guest input moves the guest ship and is visible in both views.
    const input = encodeMessage(GameMsg.Input, encodeInput({
      stickX: 0, stickY: 0, throttle: 1, fire: false, homing: false, nitro: false,
    }));
    const guestStart: [number, number, number] = [guestSpawn.x, guestSpawn.y, guestSpawn.z];
    expect(bridge.hostGuestFrame(guestId, input, clock)).toBe(true);
    let guestSpeed = 0;
    let guestPos: [number, number, number] = guestStart;
    let hostSawGuest = false;
    for (let i = 0; i < 40; i++) {
      clock += 33.3334;
      transport.pump(33.3334);
      const hf = await decodeAll(hostFrames);
      for (const f of hf.filter((x) => x.type === GameMsg.Snapshot)) {
        const hs = decodeSnapshot(new Reader(f.payload), hostScene.mapSize / 2);
        if (hs.poses.some((p) => p.id === guestScene.playerId) ||
            hs.spawns.some((sp) => sp.id === guestScene.playerId)) hostSawGuest = true;
      }
      const gf = await Promise.all(guestFrames().map((f) => decodeMessage(f)));
      const gh = gf.filter((f) => f.type === GameMsg.Hud).map((f) => decodeHud(new Reader(f.payload)));
      if (gh.length) guestSpeed = gh[gh.length - 1].speed;
      const snaps = gf.filter((f) => f.type === GameMsg.Snapshot)
        .map((f) => decodeSnapshot(new Reader(f.payload), guestScene.mapSize / 2));
      if (snaps.length) {
        const pose = snaps[snaps.length - 1].poses.find((p) => p.id === guestScene.playerId);
        if (pose) guestPos = [pose.x, pose.y, pose.z];
      }
    }
    expect(guestSpeed).toBeGreaterThan(0);
    expect(Math.hypot(
      guestPos[0] - guestStart[0], guestPos[1] - guestStart[1], guestPos[2] - guestStart[2],
    )).toBeGreaterThan(1);
    expect(hostSawGuest).toBe(true);
    const debug: unknown = bridge.hostDebugJson(clock);
    expect(Array.isArray(debug)).toBe(true);
    const guests = debug as { id: number; joined: boolean; throttle: number }[];
    expect(guests.find((g) => g.id === guestId)?.joined).toBe(true);
    expect(bridge.hostGuestCount()).toBe(1);

    // Suspend + reattach: a fresh Join re-sends Scene/Snapshot/Hud on the same ship.
    bridge.hostSuspendGuest(guestId);
    bridge.hostReattachGuest(guestId);
    expect(bridge.hostGuestFrame(guestId, guestJoin, clock)).toBe(true);
    const rejoined = await Promise.all(guestFrames().map((f) => decodeMessage(f)));
    expect(rejoined.some((f) => f.type === GameMsg.Scene)).toBe(true);
    expect(rejoined.some((f) => f.type === GameMsg.Snapshot)).toBe(true);
    bridge.hostRemoveGuest(guestId);
    expect(bridge.hostGuestCount()).toBe(0);
    transport.close();
  });
});
