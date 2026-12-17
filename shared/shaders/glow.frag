precision highp float;
in vec3 vN; in vec3 vW; in vec2 vUV;
uniform vec3 uCamPos; uniform vec3 uColor; uniform float uIntensity; uniform float uSoftness;
layout(location = 0) out vec4 oColor;
void main() {
  vec3 V = normalize(uCamPos - vW);
  // uSoftness: high = tight hot spot (engine glow), low = broad fireball
  float a = pow(max(0.0, abs(dot(normalize(vN), V))), uSoftness) * uIntensity;
  if (a <= 0.002) discard;
  oColor = vec4(uColor * a, a);
}
