layout(location=0) in vec2 aPos;
uniform vec3 uCenter, uRight, uUp;
uniform vec2 uHalf;
uniform mat4 uView, uProj;
out vec2 vUV;
void main() {
  vUV = aPos * 0.5 + 0.5;
  vec3 p = uCenter + uRight * (aPos.x * uHalf.x) + uUp * (aPos.y * uHalf.y);
  gl_Position = uProj * uView * vec4(p, 1.0);
}
