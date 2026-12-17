layout(location=0) in vec3 aPos;
layout(location=1) in vec3 aNormal;
layout(location=2) in vec2 aUV;
uniform mat4 uWorld; uniform mat4 uView; uniform mat4 uProj; uniform mat4 uWorldInvT;
out vec3 vN; out vec3 vW; out vec2 vUV;
void main() {
  vec4 w = uWorld * vec4(aPos, 1.0);
  vW = w.xyz; vN = mat3(uWorldInvT) * aNormal; vUV = aUV;
  vec4 cur = uProj * uView * w;
  gl_Position = cur;
}
