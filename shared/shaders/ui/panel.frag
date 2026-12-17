precision mediump float;
in vec2 vUV;
uniform sampler2D uTex;
out vec4 o;
void main() {
  vec4 c = texture(uTex, vUV);
  if (c.a <= 0.003) discard;
  o = c;
}
