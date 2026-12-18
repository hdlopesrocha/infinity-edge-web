// Instanced camera-facing billboard quad. Per-instance attributes are a world
// centre, premultiplied colour+alpha and world size; the static quad corner is
// expanded in the vertex shader using the view matrix's camera basis. One draw
// per texture batch replaces CPU-expanded per-quad vertices on both WebGL2 and
// Vulkan (additive blending is commutative, so no depth sort is needed).
layout(location=0) in vec2 aCorner;
layout(location=1) in vec3 iCenter;
layout(location=2) in vec4 iColor;
layout(location=3) in float iSize;
uniform mat4 uView; uniform mat4 uProj;
out vec2 vUV; out vec3 vColor; out float vAlpha;
void main() {
  // Camera right/up in world space (view rows 0/1, gl-matrix column-major).
  vec3 right = vec3(uView[0][0], uView[1][0], uView[2][0]);
  vec3 up = vec3(uView[0][1], uView[1][1], uView[2][1]);
  vec3 world = iCenter + (right * aCorner.x + up * aCorner.y) * iSize;
  // CPU corner mapping: (-1,-1)->(1,0), (-1,+1)->(1,1), (+1,-1)->(0,0), (+1,+1)->(0,1).
  vUV = vec2((1.0 - aCorner.x) * 0.5, (aCorner.y + 1.0) * 0.5);
  vColor = iColor.rgb;
  vAlpha = iColor.a;
  gl_Position = uProj * uView * vec4(world, 1.0);
}
