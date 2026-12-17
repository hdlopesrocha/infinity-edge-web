layout(location=0) in vec2 aCorner;
uniform vec3 uCenter; uniform float uSize;
uniform vec3 uRight; uniform vec3 uUp;
uniform mat4 uView; uniform mat4 uProj;
out vec2 vUV;
void main() {
  vec3 w = uCenter + (uRight * aCorner.x + uUp * aCorner.y) * (uSize * 0.5);
  vUV = aCorner * 0.5 + 0.5;
  gl_Position = uProj * uView * vec4(w, 1.0);
}
