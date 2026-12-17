precision highp float;
precision highp sampler3D;
in vec2 vUV; in vec4 vData; in vec3 vWorld; in vec4 vClip; in vec3 vTint;
uniform sampler3D uNoise;
uniform sampler2D uDepth;
uniform float uTime; uniform float uNear; uniform float uFar;
uniform float uFreq; uniform float uSoftness; uniform float uDensity;
layout(location = 0) out vec4 oColor;

float linearDepth(float ndc) {
  float z = ndc * 2.0 - 1.0;
  return (2.0 * uNear * uFar) / (uFar + uNear - z * (uFar - uNear));
}

void main() {
  float seed = vData.x;
  float age = vData.y;
  float alpha = vData.z;
  float turb = vData.w;

  // round puff with a soft edge
  vec2 q = vUV * 2.0 - 1.0;
  float r = length(q);
  if (r > 1.0) discard;
  float edge = smoothstep(1.0, 0.1, r);

  // world-space noise field: drifts upward and swirls; two octaves move at
  // different speeds so the puff keeps "boiling" instead of scrolling rigidly
  vec3 p = vWorld * uFreq + vec3(seed * 11.7, -uTime * 0.35, seed * 3.1);
  float n = texture(uNoise, p).r;
  float ridged = texture(uNoise, p * 2.1 + vec3(uTime * 0.06, -uTime * 0.21, 0.0)).g;
  float density = n * (0.55 + 0.75 * ridged) * (1.0 - turb * 0.35 * (1.0 - age));
  density = clamp((density - 0.22) * 2.8, 0.0, 1.0);

  // life curve: quick fade-in, long fade-out
  float life = smoothstep(0.0, 0.12, age) * (1.0 - smoothstep(0.35, 1.0, age));

  float a = edge * density * life * alpha * uDensity;

  // soft particles: fade where the puff is about to intersect geometry
  vec2 suv = (vClip.xy / max(vClip.w, 1e-4)) * 0.5 + 0.5;
  float sceneZ = linearDepth(texture(uDepth, suv).r);
  float fragZ = linearDepth(vClip.z / max(vClip.w, 1e-4));
  a *= clamp((sceneZ - fragZ) * uSoftness, 0.0, 1.0);
  if (a <= 0.002) discard;

  oColor = vec4(vTint, a);
}
