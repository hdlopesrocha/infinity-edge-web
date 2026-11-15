// Level data contract: ships, bases and flags have no authored position — the
// engine computes those at build time. Static level dressing keeps its data.
import { describe, expect, it } from 'vitest';
import { readdirSync, readFileSync } from 'node:fs';
import { join } from 'node:path';

const LEVELS = join(process.cwd(), 'public', 'assets', 'levels');
const COMPUTED = new Set(['spaceShip', 'spaceShipRespawn', 'base', 'flag']);

describe('level JSON', () => {
  it('omits positions for ships, bases and flags', () => {
    for (const file of readdirSync(LEVELS)) {
      if (!file.endsWith('.json') || file === 'INDEX.json') continue;
      const level = JSON.parse(readFileSync(join(LEVELS, file), 'utf8')) as {
        objects?: { type?: string; position?: string }[];
      };
      for (const obj of level.objects ?? []) {
        if (!obj.type || !COMPUTED.has(obj.type)) continue;
        expect(obj, `${file}: ${obj.type} must not author a position`)
          .not.toHaveProperty('position');
      }
    }
  });

  it('keeps authored positions on the static dressing', () => {
    const file = join(LEVELS, 'kots-solo-easy.json');
    const level = JSON.parse(readFileSync(file, 'utf8')) as {
      objects: { type: string; position?: string }[];
    };
    const sun = level.objects.find((o) => o.type === 'sun');
    expect(sun?.position).toBe('0|0|0');
    expect(level.objects.filter((o) => o.type === 'asteroid').every((o) => typeof o.position === 'string'))
      .toBe(true);
  });
});
