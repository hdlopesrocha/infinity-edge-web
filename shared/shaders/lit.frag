precision highp float;
in vec3 vN; in vec3 vW; in vec2 vUV;
uniform sampler2D uTex; uniform bool uHasTex;
uniform vec3 uDiffuse; uniform vec3 uEmissive; uniform vec3 uAmbient;
uniform vec3 uLightDir; uniform vec3 uLightDiffuse; uniform vec3 uLightSpec;
uniform float uShininess; uniform vec3 uCamPos; uniform float uAlpha;
// Per-draw presentation tint (party-mode ship) and texture hue rotation
// (party-mode asteroids). Both default to no change.
uniform vec3 uTint; uniform float uHue;
layout(location = 0) out vec4 oColor;

#include "common/hsv.glsl"

void main() {
  vec3 base = uDiffuse;
  vec4 sampled = uHasTex ? texture(uTex, vUV) : vec4(1.0);
  if (uHue != 0.0) {
    vec3 hsv = rgb2hsv(sampled.rgb);
    hsv.x = fract(hsv.x + uHue / 360.0);
    sampled.rgb = hsv2rgb(hsv);
  }
  base *= sampled.rgb * uTint;
  vec3 N = normalize(vN);
  vec3 L = normalize(uLightDir);
  float nd = max(dot(N, L), 0.0);
  vec3 V = normalize(uCamPos - vW);
  vec3 H = normalize(L + V);
  float spec = pow(max(dot(N, H), 0.0), uShininess) * step(0.001, nd);
  vec3 col = base * (uAmbient + uLightDiffuse * nd) + uLightSpec * spec + uEmissive;
  oColor = vec4(col, uAlpha * sampled.a);
}
