layout(location=0) in vec3 aPos;
layout(location=2) in vec2 aUV;
layout(location=3) in vec4 aData;   // x seed, y age01, z alpha, w turbulence
layout(location=4) in vec3 aTint;   // per-particle colour (player smoke)
uniform mat4 uView; uniform mat4 uProj;
out vec2 vUV; out vec4 vData; out vec3 vWorld; out vec4 vClip; out vec3 vTint;
void main() {
  vUV = aUV; vData = aData; vWorld = aPos; vTint = aTint;
  vec4 cur = uProj * uView * vec4(aPos, 1.0);
  vClip = cur;
  gl_Position = cur;
}
