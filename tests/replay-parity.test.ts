// Deterministic cross-language replay parity: the TS browser simulation and the
// shared C++ simulation (server + Android) must produce the same state for the
// same level, fixed timestep and input. The expected snapshots in
// shared/config/replay-parity.json are also checked by server/tests/test_sim.cpp.
import { describe, expect, it } from 'vitest';
import { loadReplayFixture, runTsReplay } from './replay-harness';
import type { ReplaySnapshot } from './replay-harness';

function expectClose(label: string, actual: number, expected: number, tol: number): void {
  expect(Math.abs(actual - expected), `${label}: actual=${actual} expected=${expected}`).toBeLessThanOrEqual(tol);
}

function compareSnapshot(
  scenario: string,
  actual: ReplaySnapshot,
  expected: ReplaySnapshot,
  tol: { pos: number; vel: number; rot: number; teamTimeMs: number },
): void {
  expect(actual.tick).toBe(expected.tick);
  for (let i = 0; i < 3; i++) {
    expectClose(`${scenario}@${expected.tick} pos[${i}]`, actual.pos[i], expected.pos[i], tol.pos);
    expectClose(`${scenario}@${expected.tick} vel[${i}]`, actual.vel[i], expected.vel[i], tol.vel);
  }
  for (let i = 0; i < 4; i++) {
    expectClose(`${scenario}@${expected.tick} rot[${i}]`, actual.rot[i], expected.rot[i], tol.rot);
  }
  expectClose(`${scenario}@${expected.tick} teamTimeMs`, actual.teamTimeMs, expected.teamTimeMs, tol.teamTimeMs);
  expect(actual.pathRemaining, `${scenario}@${expected.tick} pathRemaining`).toBe(expected.pathRemaining);
  expect(actual.objects, `${scenario}@${expected.tick} objects`).toBe(expected.objects);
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
        compareSnapshot(sc.name, actual[i], sc.snapshots[i], fixture.tolerances);
      }
    }
  });
});
