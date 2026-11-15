// Radial team-base layout: combatant bases sit on a circle around the arena
// centre, evenly spaced in the plane perpendicular to world UP (+Y), in the
// stable TEAMS config order so the layout is deterministic.

/**
 * Base orbit radius as a fraction of the arena half-size. 0.37 keeps the bases
 * comfortably inside the arena (well clear of the border) while still leaving
 * the centre open for the fight.
 */
export const BASE_RADIUS_FRACTION = 0.37;

/**
 * Position of combatant base `index` (0-based, in stable team order) out of
 * `count` bases in an arena of the given `size`.
 *
 * Angle = index / count * 2π; the point lies in the ground plane (y = 0), which
 * is perpendicular to world UP (+Y). Two bases land on opposite sides, three
 * are 120° apart and four are 90° apart.
 */
export function radialBasePosition(
  index: number,
  count: number,
  size: number,
): [number, number, number] {
  const n = Math.max(1, count);
  const angle = (index / n) * Math.PI * 2;
  const radius = BASE_RADIUS_FRACTION * (size / 2);
  return [Math.cos(angle) * radius, 0, Math.sin(angle) * radius];
}

/** Golden angle: successive Fibonacci-sphere points turn by this much. */
const GOLDEN_ANGLE = Math.PI * (3 - Math.sqrt(5));

/**
 * Offset of point `index` (0-based) out of `count` on a Fibonacci sphere of
 * `radius`, centred on the origin.
 *
 * Latitudes are spaced evenly over the full sphere (`y` from +radius to
 * -radius) and longitudes advance by the golden angle, which gives a stable,
 * near-uniform spread for any count — no two initial spawns share a point and
 * no random draw is involved. `index`/`count` are the ship's place in its
 * team's spawn list, so the layout is deterministic across clients.
 */
export function fibonacciSphereOffset(
  index: number,
  count: number,
  radius: number,
): [number, number, number] {
  const n = Math.max(1, count);
  // Midpoint latitudes keep the bands evenly sized and avoid exact poles.
  const y = 1 - ((index + 0.5) * 2) / n;
  const ring = Math.sqrt(Math.max(0, 1 - y * y));
  const angle = index * GOLDEN_ANGLE;
  return [Math.cos(angle) * ring * radius, y * radius, Math.sin(angle) * ring * radius];
}
