layout(location=0) in vec3 aPos;
layout(location=2) in vec2 aUV;
layout(location=3) in vec3 aColor;
layout(location=4) in float aAlpha;
uniform mat4 uView; uniform mat4 uProj;
out vec2 vUV; out vec3 vColor; out float vAlpha;
void main() {
  vUV = aUV; vColor = aColor; vAlpha = aAlpha;
  vec4 cur = uProj * uView * vec4(aPos, 1.0);
  gl_Position = cur;
}
