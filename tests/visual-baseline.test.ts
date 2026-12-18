// Committed Web visual regression scene set and baseline manifest sanity.
import { describe, expect, it } from 'vitest';
import { existsSync, readFileSync } from 'node:fs';
import { resolve } from 'node:path';

function pngSize(file: string): { width: number; height: number } {
  const buf = readFileSync(file);
  expect(buf.subarray(0, 8).toString('hex')).toBe('89504e470d0a1a0a');
  return { width: buf.readUInt32BE(16), height: buf.readUInt32BE(20) };
}

describe('committed visual baseline set', () => {
  const manifest = JSON.parse(readFileSync(resolve('tools/visual-scenes.json'), 'utf8'));
  const width = manifest.viewport?.width ?? 1280;
  const height = manifest.viewport?.height ?? 640;
  const baselineDir = resolve(manifest.baselineDir ?? 'tests/visual-baselines/web');

  it('contains unique scenes with baseline PNGs at the configured viewport', () => {
    const scenes = manifest.scenes ?? [];
    expect(scenes.length).toBeGreaterThanOrEqual(4);
    const names = scenes.map((s: { name: string }) => s.name);
    expect(new Set(names).size).toBe(names.length);
    for (const scene of scenes) {
      expect(typeof scene.route).toBe('string');
      expect(scene.route.startsWith('/')).toBe(true);
      expect(scene.frames).toBeGreaterThan(0);
      expect(scene.dt).toBeGreaterThan(0);
      const file = resolve(baselineDir, `${scene.name}.png`);
      expect(existsSync(file), `missing baseline ${file}`).toBe(true);
      expect(pngSize(file)).toEqual({ width, height });
    }
  });

  it('declares usable comparison tolerances and ignore masks', () => {
    for (const scene of manifest.scenes ?? []) {
      expect(scene.minSsim).toBeGreaterThan(0.5);
      expect(scene.minSsim).toBeLessThanOrEqual(1);
      expect(scene.minPsnr).toBeGreaterThan(5);
      expect(scene.maxMae).toBeGreaterThanOrEqual(0);
      expect(scene.maxMeanDelta).toBeGreaterThanOrEqual(0);
      expect(Array.isArray(scene.ignore)).toBe(true);
      for (const r of scene.ignore) {
        expect(r).toHaveLength(4);
        expect(r.every((v: number) => Number.isFinite(v) && v >= 0)).toBe(true);
      }
    }
  });
});

describe('committed Android visual baseline set', () => {
  const manifest = JSON.parse(readFileSync(resolve('tools/android-visual-scenes.json'), 'utf8'));
  const width = manifest.viewport?.width ?? 1280;
  const height = manifest.viewport?.height ?? 640;
  const baselineDir = resolve(manifest.baselineDir ?? 'tests/visual-baselines/android');

  it('contains the deterministic capture scenes with committed baselines', () => {
    const scenes = manifest.scenes ?? [];
    expect(scenes.map((s: { name: string }) => s.name)).toEqual([
      'menu', 'settings', 'briefing-tt-easy-01', 'game-ctf-easy',
    ]);
    expect(manifest.app).toBe('com.infinityedge.game/.MainActivity');
    for (const scene of scenes) {
      const file = resolve(baselineDir, `${scene.name}.png`);
      expect(existsSync(file), `missing baseline ${file}`).toBe(true);
      expect(pngSize(file)).toEqual({ width, height });
    }
  });

  it('declares usable Android comparison tolerances', () => {
    for (const scene of manifest.scenes ?? []) {
      expect(scene.minSsim).toBeGreaterThan(0.5);
      expect(scene.minSsim).toBeLessThanOrEqual(1);
      expect(scene.minPsnr).toBeGreaterThan(5);
      expect(scene.maxMae).toBeGreaterThanOrEqual(0);
      expect(scene.maxMeanDelta).toBeGreaterThanOrEqual(0);
      expect(Array.isArray(scene.ignore)).toBe(true);
    }
  });
});
