// Shared config + shader extraction contracts (Web and Android single source).
import { describe, expect, it } from 'vitest';
import { readFileSync, readdirSync, existsSync } from 'node:fs';
import { join } from 'node:path';
import { spawnSync } from 'node:child_process';
import { MODELS, SKY_HSB, TEAMS, TEXTURES, VOICES, SFX, DEFAULT_SEED } from '../src/game/config';
import { P } from '../src/game/physics';
import * as shaders from '../src/engine/shaders';

const ROOT = process.cwd();
const manifest = JSON.parse(readFileSync(join(ROOT, 'shared/shaders/shaders.json'), 'utf8'));

describe('shared configuration', () => {
  it('loads the same gameplay tables the Web code consumes', () => {
    expect(DEFAULT_SEED).toBe(123456789);
    expect(MODELS.find((m) => m.name === 'Fighter3')?.engineFlares).toHaveLength(2);
    expect(TEAMS.map((t) => t.name)).toEqual(['team1', 'team2', 'team3', 'team4', 'ambient', 'falcon', 'viper', 'raptor', 'comet', 'nova']);
    expect(SKY_HSB.Sky2[0]).toBeCloseTo(-73.8);
    expect(Object.keys(TEXTURES)).toContain('_aim');
    expect(VOICES).toHaveLength(17);
    expect(SFX).toHaveLength(8);
  });

  it('builds physics presets from shared/config/physics.json', () => {
    expect(P.SS1.velMax).toBe(64);
    expect(P.SS1.accelMax).toBe(128);
    expect(P.BULLET.velMax).toBe(256);
    expect(P.MISSILE.velMax).toBe(1024);
    expect(P.SS1R.reSpawns).toBe(true);
    expect(P.STATIC.objectType).toBe(1);
  });

  it('validates every shared config file with schema checks', () => {
    const r = spawnSync(process.execPath, [join(ROOT, 'tools/validate-shared.mjs')], { encoding: 'utf8' });
    expect(r.status, r.stderr).toBe(0);
  });
});

describe('shared shader architecture', () => {
  it('has no inline GLSL copies in TypeScript engine sources', () => {
    const dir = join(ROOT, 'src/engine');
    for (const f of readdirSync(dir).filter((x) => x.endsWith('.ts'))) {
      const src = readFileSync(join(dir, f), 'utf8');
      expect(src.includes('#version 300 es'), `${f} contains inline GLSL`).toBe(false);
      expect(src.includes('void main()'), `${f} contains inline GLSL`).toBe(false);
    }
  });

  it('exports every shared program and keeps the manifest in sync', () => {
    const exported = Object.keys(shaders).filter((k) => k.endsWith('_VERT') || k.endsWith('_FRAG'));
    expect(exported.length).toBeGreaterThanOrEqual(20);
    for (const [name, spec] of Object.entries(manifest.programs) as [string, { vert: string; frag: string; uniforms: string[]; samplers: string[] }][]) {
      expect(existsSync(join(ROOT, 'shared/shaders', spec.vert)), `${name} vert`).toBe(true);
      expect(existsSync(join(ROOT, 'shared/shaders', spec.frag)), `${name} frag`).toBe(true);
      for (const u of spec.uniforms) expect(typeof u).toBe('string');
    }
    for (const key of [
      'LIT_VERT', 'LIT_FRAG', 'UNLIT_VERT', 'UNLIT_FRAG', 'BB_VERT', 'BB_FRAG',
      'BBQ_VERT', 'BBQ_FRAG', 'SMOKE_VERT', 'SMOKE_FRAG', 'PLUME_VERT', 'PLUME_FRAG',
      'GLOW_VERT', 'GLOW_FRAG', 'FS_VERT', 'POST_MB_FRAG', 'POST_BRIGHT_FRAG',
      'POST_BLUR_FRAG', 'POST_FOCUS_SCENE_FRAG', 'POST_COMPOSITE_FRAG',
    ]) {
      expect(typeof (shaders as Record<string, unknown>)[key]).toBe('string');
    }
  });

  it('resolves WebGL 2 sources with #version and includes expanded', () => {
    const src = (shaders as Record<string, string>).LIT_FRAG;
    expect(src.startsWith('#version 300 es\n')).toBe(true);
    expect(src).toContain('vec3 rgb2hsv');
    expect(src).not.toContain('#include');
  });

  it('compiles all shaders for WebGL 2 and Vulkan SPIR-V when glslangValidator is available', () => {
    const probe = spawnSync('glslangValidator', ['--version'], { encoding: 'utf8' });
    if (probe.error) {
      // Tool absent: the manifest/source checks above still run; CI installs it.
      expect(manifest.programs).toBeTruthy();
      return;
    }
    const r = spawnSync(process.execPath, [join(ROOT, 'tools/shader-build.mjs'), '--validate', '--out', join(ROOT, 'build/test-shaders')], { encoding: 'utf8' });
    expect(r.status, r.stdout + r.stderr).toBe(0);
  }, 60000);
});
