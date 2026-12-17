layout(location=0) in vec2 aPos;
uniform vec2 uCenter;
uniform vec2 uSize;
out vec2 vUV;
void main() {
  vUV = aPos * 0.5 + 0.5;
  gl_Position = vec4(uCenter + aPos * uSize, 0.0, 1.0);
}
