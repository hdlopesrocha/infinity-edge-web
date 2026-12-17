// Deterministic cross-language replay parity: the TS browser simulation and the
// shared C++ simulation (server + Android) must produce the same state for the
// same level, fixed timestep and input. The expected snapshots in
// shared/config/replay-parity.json are also checked by server/tests/test_sim.cpp.
import { describe, expect, it } from 'vitest';
import { loadReplayFixture, runTsReplay } from './replay-harness';
import type { ReplaySnapshot, ReplayScenario } from './replay-harness';

function expectClose(label: string, actual: number, expected: number, tol: number): void {
  expect(Math.abs(actual - expected), `${label}: actual=${actual} expected=${expected}`).toBeLessThanOrEqual(tol);
}

function compareSnapshot(
  scenario: ReplayScenario,
  actual: ReplaySnapshot,
  expected: ReplaySnapshot,
  baseTol: { pos: number; vel: number; rot: number; teamTimeMs: number },
): void {
  const tol = { ...baseTol, ...(scenario.tolerances ?? {}) };
  const name = scenario.name;
  expect(actual.tick).toBe(expected.tick);
  for (let i = 0; i < 3; i++) {
    expectClose(`${name}@${expected.tick} pos[${i}]`, actual.pos[i], expected.pos[i], tol.pos);
    expectClose(`${name}@${expected.tick} vel[${i}]`, actual.vel[i], expected.vel[i], tol.vel);
  }
  for (let i = 0; i < 4; i++) {
    expectClose(`${name}@${expected.tick} rot[${i}]`, actual.rot[i], expected.rot[i], tol.rot);
  }
  expectClose(`${name}@${expected.tick} teamTimeMs`, actual.teamTimeMs, expected.teamTimeMs, tol.teamTimeMs);
  expect(actual.pathRemaining, `${name}@${expected.tick} pathRemaining`).toBe(expected.pathRemaining);
  expect(actual.objects, `${name}@${expected.tick} objects`).toBe(expected.objects);
  for (const probe of scenario.probes ?? []) {
    const a = actual.probes?.[probe];
    const e = expected.probes?.[probe];
    expect(a, `${name}@${expected.tick} probe ${probe} missing`).toBeTruthy();
    expect(e, `${name}@${expected.tick} expected probe ${probe} missing`).toBeTruthy();
    if (!a || !e) continue;
    for (let i = 0; i < 3; i++) {
      expectClose(`${name}@${expected.tick} ${probe}.pos[${i}]`, a.pos[i], e.pos[i], tol.pos);
    }
    for (let i = 0; i < 4; i++) {
      expectClose(`${name}@${expected.tick} ${probe}.rot[${i}]`, a.rot[i], e.rot[i], tol.rot);
    }
  }
}

describe('deterministic TS/C++ replay parity', () => {
  it('has fixture scenarios with snapshots', () => {
    const fixture = loadReplayFixture();
    expect(fixture.version).toBe(1);
    expect(fixture.scenarios.length).toBeGreaterThanOrEqual(2);
    for (const sc of fixture.scenarios) {
      expect(sc.snapshots.length, sc.name).toBe(sc.checkpoints.length);
    }
  });

  it('matches the shared replay traces within tolerance', async () => {
    const fixture = loadReplayFixture();
    expect(fixture.tolerances.pos).toBeGreaterThan(0);
    for (const sc of fixture.scenarios) {
      const actual = await runTsReplay(sc);
      expect(actual.length, sc.name).toBe(sc.snapshots.length);
      for (let i = 0; i < actual.length; i++) {
        compareSnapshot(sc, actual[i], sc.snapshots[i], fixture.tolerances);
      }
    }
  });
});
