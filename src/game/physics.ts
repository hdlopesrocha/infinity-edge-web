// Physics presets shared with the C++ engine (shared/config/physics.json) +
// NextPosition (vel>0 gate) + PreviewDirection.

import { ObKind } from '../engine/octree';
import { vec3 } from '../engine/math';
import physicsCfg from '../../shared/config/physics.json';

export class Physics {
  constructor(
    public name: string,
    public accelMax: number,
    public velMax: number,
    public maxAngular: number,
    public reSpawns: boolean,
    public collector: boolean,
    public objectType: ObKind,
  ) {}
}

interface PhysicsPresetJson {
  accelMax: number;
  velMax: number;
  maxAngular: number;
  reSpawns: boolean;
  collector: boolean;
  objectType: 'Interactive' | 'Environment' | 'Uncollidable';
}

const KINDS: Record<string, ObKind> = {
  Uncollidable: ObKind.Uncollidable,
  Environment: ObKind.Environment,
  Interactive: ObKind.Interactive,
};

function preset(name: keyof typeof physicsCfg.presets): Physics {
  const c = physicsCfg.presets[name] as PhysicsPresetJson;
  return new Physics(name, c.accelMax, c.velMax, c.maxAngular, c.reSpawns, c.collector, KINDS[c.objectType]);
}

export const P: Record<string, Physics> = {
  SSTT: preset('SSTT'),
  SS1: preset('SS1'),
  SS1R: preset('SS1R'),
  FRAG: preset('FRAG'),
  STATIC: preset('STATIC'),
  ISTATIC: preset('ISTATIC'),
  BULLET: preset('BULLET'),
  MISSILE: preset('MISSILE'),
  EMPTY: preset('EMPTY'),
};

export interface BodyState {
  pos: vec3;
  vel: vec3;
  accel: vec3;
  multiplier: number;
  friction: number;
  physics: Physics;
}

export function nextPosition(b: BodyState, dtMs: number): void {
  const dt = dtMs / 1000;
  const m = b.multiplier;
  b.vel[0] += (b.accel[0] * m - b.friction * b.vel[0]) * dt;
  b.vel[1] += (b.accel[1] * m - b.friction * b.vel[1]) * dt;
  b.vel[2] += (b.accel[2] * m - b.friction * b.vel[2]) * dt;
  const len = vec3.length(b.vel);
  const max = b.physics.velMax * m;
  if (len > 0) {
    if (len > max) vec3.scale(b.vel, b.vel, max / len);
    b.pos[0] += b.vel[0] * dt;
    b.pos[1] += b.vel[1] * dt;
    b.pos[2] += b.vel[2] * dt;
  }
  b.multiplier = b.multiplier + (1 - b.multiplier) * 0.2;
}

export function previewDirection(
  out: vec3, fromPos: vec3, fromDir: vec3, targetPos: vec3, targetVel: vec3,
): vec3 {
  const tx = targetPos[0] - fromPos[0];
  const ty = targetPos[1] - fromPos[1];
  const tz = targetPos[2] - fromPos[2];
  const tl = Math.hypot(tx, ty, tz) || 1;
  const dot = (tx * fromDir[0] + ty * fromDir[1] + tz * fromDir[2]) / tl;
  if (dot > 0.985) {
    const tv2 = vec3.squaredLength(targetVel);
    const a = tv2 - P.BULLET.velMax * P.BULLET.velMax;
    const b = 2 * (targetVel[0] * tx + targetVel[1] * ty + targetVel[2] * tz);
    const c = tx * tx + ty * ty + tz * tz;
    const p = -b / (2 * a);
    const disc = b * b - 4 * a * c;
    const q = Math.sqrt(disc) / (2 * a);
    const t1 = p - q;
    const t2 = p + q;
    const t = t1 > t2 && t2 > 0 ? t2 : t1;
    out[0] = tx + targetVel[0] * t;
    out[1] = ty + targetVel[1] * t;
    out[2] = tz + targetVel[2] * t;
    vec3.normalize(out, out);
    return out;
  }
  return vec3.copy(out, fromDir);
}

export function clampInside(pos: vec3, size: number): boolean {
  const h = size / 2;
  let clamped = false;
  for (let i = 0; i < 3; i++) {
    if (pos[i] < -h) { pos[i] = -h; clamped = true; } else if (pos[i] > h) { pos[i] = h; clamped = true; }
  }
  return clamped;
}
