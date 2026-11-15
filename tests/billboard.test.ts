// Billboard sizing: mini stars keep their world size far away but are shrunk
// near the camera so a close pass never turns them into huge discs.
import { describe, expect, it } from 'vitest';
import { billboardSize, MINI_STAR_MAX_ANGULAR } from '../src/game/objects';

describe('mini-star billboard size', () => {
  it('keeps the authored world size beyond the angular cap', () => {
    const far = 2 / MINI_STAR_MAX_ANGULAR + 1;
    expect(billboardSize(2, far, MINI_STAR_MAX_ANGULAR)).toBe(2);
  });

  it('caps the size close to the camera', () => {
    const d = 40;
    const size = billboardSize(2, d, MINI_STAR_MAX_ANGULAR);
    expect(size).toBeLessThan(2);
    expect(size / d).toBeCloseTo(MINI_STAR_MAX_ANGULAR, 9);
  });

  it('leaves world-sized billboards (clouds) untouched', () => {
    expect(billboardSize(100, 10, 0)).toBe(100);
  });
});
