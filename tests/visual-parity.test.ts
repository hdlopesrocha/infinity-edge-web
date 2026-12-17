// Visual parity tool: PNG round-trip, SSIM/PSNR/colour metrics, masks and CLI.
import { describe, expect, it } from 'vitest';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { spawnSync } from 'node:child_process';
import { encodePng, decodePng, compareRgba, comparePngFiles } from '../tools/visual-parity.mjs';

function solid(width: number, height: number, r: number, g: number, b: number) {
  const rgba = new Uint8Array(width * height * 4);
  for (let i = 0; i < width * height; i++) {
    rgba[i * 4] = r; rgba[i * 4 + 1] = g; rgba[i * 4 + 2] = b; rgba[i * 4 + 3] = 255;
  }
  return { width, height, rgba };
}

describe('visual parity metrics', () => {
  it('round-trips RGBA PNGs through the dependency-free codec', () => {
    const src = solid(3, 2, 10, 20, 30);
    src.rgba[0] = 200; src.rgba[7] = 123;
    const png = encodePng(src);
    const back = decodePng(png);
    expect(back.width).toBe(3);
    expect(back.height).toBe(2);
    expect(Array.from(back.rgba)).toEqual(Array.from(src.rgba));
  });

  it('identical screenshots score perfect SSIM/PSNR/MAE', () => {
    const img = solid(16, 16, 100, 120, 140);
    const res = compareRgba(img, img, { minSsim: 0.99, maxMae: 0 });
    expect(res.ok).toBe(true);
    expect(res.ssim).toBeCloseTo(1, 6);
    expect(res.psnr).toBeNull();
    expect(res.mae).toBe(0);
    expect(res.meanDelta).toEqual([0, 0, 0]);
  });

  it('detects a local change and honours ignored rectangles', () => {
    const ref = solid(16, 16, 100, 100, 100);
    const cand = solid(16, 16, 100, 100, 100);
    cand.rgba[(4 * 16 + 4) * 4] = 180;
    const full = compareRgba(ref, cand, { minSsim: 0.99, maxMae: 0.5 });
    expect(full.ok).toBe(false);
    expect(full.ssim).toBeLessThan(1);
    expect(full.psnr).not.toBeNull();
    expect(full.meanDelta[0]).toBeGreaterThan(0);
    const masked = compareRgba(ref, cand, { minSsim: 1, maxMae: 0, ignore: [[4, 4, 1, 1]] });
    expect(masked.ok).toBe(true);
    expect(masked.mae).toBe(0);
  });

  it('rejects dimension mismatches', () => {
    const res = compareRgba(solid(4, 4, 1, 2, 3), solid(5, 4, 1, 2, 3));
    expect(res.ok).toBe(false);
    expect(res.error).toMatch(/dimension mismatch/);
  });

  it('works through the CLI compare and manifest entry points', () => {
    const dir = mkdtempSync(join(tmpdir(), 'ie-vp-'));
    try {
      const a = solid(8, 8, 30, 60, 90);
      const b = solid(8, 8, 30, 60, 90);
      b.rgba[0] = 40;
      writeFileSync(join(dir, 'ref.png'), encodePng(a));
      writeFileSync(join(dir, 'same.png'), encodePng(a));
      writeFileSync(join(dir, 'diff.png'), encodePng(b));
      const tool = resolve('tools/visual-parity.mjs');
      const okRun = spawnSync(process.execPath, [tool, 'compare', join(dir, 'ref.png'), join(dir, 'same.png'), '--min-ssim', '0.99', '--json'], { encoding: 'utf8' });
      expect(okRun.status).toBe(0);
      const okJson = JSON.parse(okRun.stdout);
      expect(okJson.ok).toBe(true);
      expect(okJson.ssim).toBeCloseTo(1, 6);
      const badRun = spawnSync(process.execPath, [tool, 'compare', join(dir, 'ref.png'), join(dir, 'diff.png'), '--min-ssim', '0.999', '--json'], { encoding: 'utf8' });
      expect(badRun.status).toBe(1);
      expect(JSON.parse(badRun.stdout).ok).toBe(false);
      const manifest = {
        scenes: [
          { name: 'same', reference: 'ref.png', candidate: 'same.png', minSsim: 0.99 },
          { name: 'masked', reference: 'ref.png', candidate: 'diff.png', maxMae: 0, ignore: [[0, 0, 1, 1]] },
        ],
      };
      writeFileSync(join(dir, 'scenes.json'), JSON.stringify(manifest));
      const manRun = spawnSync(process.execPath, [tool, 'manifest', join(dir, 'scenes.json'), '--json'], { encoding: 'utf8' });
      expect(manRun.status).toBe(0);
      expect(JSON.parse(manRun.stdout).scenes).toHaveLength(2);
      const diffPath = join(dir, 'out-diff.png');
      const diffRes = comparePngFiles(join(dir, 'ref.png'), join(dir, 'diff.png'), { diffPath });
      expect(diffRes.ok).toBe(true);
      expect(decodePng(readFileSync(diffPath)).width).toBe(8);
    } finally {
      rmSync(dir, { recursive: true, force: true });
    }
  });
});
