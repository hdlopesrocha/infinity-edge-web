precision highp float;
in vec2 vUV;
uniform sampler2D uTex; uniform bool uHasTex; uniform vec3 uColor; uniform float uAlpha;
// Hue (degrees), saturation and value multipliers: one skysphere texture is
// recoloured per difficulty by the fragment shader instead of baking three.
uniform float uHue; uniform float uSat; uniform float uVal;
uniform float uContrast;
layout(location = 0) out vec4 oColor;

#include "common/hsv.glsl"

void main() {
  vec4 t = uHasTex ? texture(uTex, vUV) : vec4(1.0);
  vec3 c = t.rgb;
  if (uHue != 0.0 || uSat != 1.0 || uVal != 1.0) {
    vec3 hsv = rgb2hsv(c);
    hsv.x = fract(hsv.x + uHue / 360.0);
    hsv.y = clamp(hsv.y * uSat, 0.0, 1.0);
    hsv.z = clamp(hsv.z * uVal, 0.0, 1.0);
    c = hsv2rgb(hsv);
  }
  c = clamp((c - 0.5) * uContrast + 0.5, 0.0, 1.0);
  oColor = vec4(uColor * c, uAlpha * t.a);
}
