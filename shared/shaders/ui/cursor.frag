precision mediump float;
in vec2 vUV;
uniform vec3 uColor;
uniform float uProgress;
uniform sampler2D uIcon;
uniform float uUseIcon;
out vec4 o;
void main() {
  if (uUseIcon > 0.5) {
    vec4 icon = texture(uIcon, vUV);
    if (icon.a <= 0.01) discard;
    o = vec4(icon.rgb, icon.a * 0.95);
    return;
  }
  vec2 p = vUV * 2.0 - 1.0;
  float r = length(p);
  float ring = smoothstep(0.10, 0.02, abs(r - 0.62));
  float dot0 = smoothstep(0.16, 0.0, r);
  float cross = 0.0;
  if (abs(p.x) < 0.04 && abs(p.y) < 0.52) cross = 1.0;
  if (abs(p.y) < 0.04 && abs(p.x) < 0.52) cross = 1.0;
  float a = max(max(ring, cross * 0.85), dot0);
  vec3 col = mix(uColor, vec3(1.0), dot0);
  // Dwell arc: starts at the top and fills clockwise.
  float ang = atan(p.x, p.y);
  float frac = ang < 0.0 ? (ang + 6.2831853) / 6.2831853 : ang / 6.2831853;
  float arc = (abs(r - 0.62) < 0.13 && uProgress > 0.001 && frac <= uProgress) ? 1.0 : 0.0;
  col = mix(col, vec3(1.0, 0.83, 0.47), arc);
  a = max(a, arc);
  if (a < 0.01) discard;
  o = vec4(col, a);
}
