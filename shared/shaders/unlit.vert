layout(location=0) in vec3 aPos;
layout(location=1) in vec3 aNormal;
layout(location=2) in vec2 aUV;
uniform mat4 uWorld; uniform mat4 uView; uniform mat4 uProj;
out vec2 vUV;
void main() {
  vUV = aUV;
  vec4 cur = uProj * uView * uWorld * vec4(aPos, 1.0);
  gl_Position = cur;
}
