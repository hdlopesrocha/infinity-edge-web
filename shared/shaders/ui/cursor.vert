layout(location=0) in vec2 aPos;
uniform vec3 uCenter, uRight, uUp;
uniform float uRadius;
uniform float uAspect;
uniform mat4 uView, uProj;
out vec2 vUV;
void main() {
  vUV = aPos * 0.5 + 0.5;
  vec3 p = uCenter + uRight * (aPos.x * uRadius * uAspect) + uUp * (aPos.y * uRadius);
  gl_Position = uProj * uView * vec4(p, 1.0);
}
