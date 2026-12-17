precision mediump float;
in vec2 vUV;
uniform sampler2D uIcon;
uniform float uUseIcon;
uniform vec3 uColor;
uniform float uProgress;
out vec4 o;
void main() {
  vec2 p = vUV * 2.0 - 1.0;
  float r = length(p);
  float ring = smoothstep(0.10, 0.02, abs(r - 0.62));
  float ang = atan(p.x, p.y);
  float frac = ang < 0.0 ? (ang + 6.2831853) / 6.2831853 : ang / 6.2831853;
  float arc = (abs(r - 0.62) < 0.13 && uProgress > 0.001 && frac <= uProgress) ? 1.0 : 0.0;
  // No target (or no dwell yet): no inner wheel, just the crosshair.
  float wheel = uProgress > 0.001 ? max(ring, arc) : 0.0;
  vec3 col = uColor;
  float a = wheel;
  if (uUseIcon > 0.5) {
    vec4 icon = texture(uIcon, vUV);
    col = mix(icon.rgb, uColor, wheel);
    a = max(icon.a * 0.95, wheel);
  }
  if (a < 0.01) discard;
  o = vec4(col, a);
}
