precision highp float;
in vec2 vUV;
uniform vec2 uView;
uniform vec2 uP0, uP1, uP2, uP3;
uniform vec3 uColor;
uniform float uThickness;
out vec4 o;

float cross2(vec2 a, vec2 b) { return a.x * b.y - a.y * b.x; }
float segDist(vec2 p, vec2 a, vec2 b) {
  vec2 ab = b - a;
  float len2 = dot(ab, ab);
  float t = len2 > 1e-6 ? clamp(dot(p - a, ab) / len2, 0.0, 1.0) : 0.0;
  return length(p - (a + ab * t));
}

void main() {
  vec2 p = vUV * uView;
  vec2 p0 = uP0 * uView;
  vec2 p1 = uP1 * uView;
  vec2 p2 = uP2 * uView;
  vec2 p3 = uP3 * uView;
  // Convex quad, either winding; the border is stroked inside its silhouette.
  float c0 = cross2(p1 - p0, p - p0);
  float c1 = cross2(p2 - p1, p - p1);
  float c2 = cross2(p3 - p2, p - p2);
  float c3 = cross2(p0 - p3, p - p3);
  bool allPos = c0 >= 0.0 && c1 >= 0.0 && c2 >= 0.0 && c3 >= 0.0;
  bool allNeg = c0 <= 0.0 && c1 <= 0.0 && c2 <= 0.0 && c3 <= 0.0;
  if (!allPos && !allNeg) discard;
  float d = min(min(segDist(p, p0, p1), segDist(p, p1, p2)),
                min(segDist(p, p2, p3), segDist(p, p3, p0)));
  if (d > uThickness) discard;
  o = vec4(uColor, 1.0);
}
