precision mediump float;
in vec2 vUv;
uniform sampler2D uTex;
out vec4 o;
void main(){
  vec4 c = texture(uTex, vUv);
  if (c.a <= 0.003) discard;
  o = c;
}
