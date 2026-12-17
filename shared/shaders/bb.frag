precision highp float;
in vec2 vUV;
uniform sampler2D uTex; uniform bool uHasTex; uniform vec3 uColor; uniform float uAlpha;
out vec4 oColor;
void main() {
  vec4 t = uHasTex ? texture(uTex, vUV) : vec4(1.0);
  oColor = vec4(uColor * t.rgb, uAlpha * t.a);
}
