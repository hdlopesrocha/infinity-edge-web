precision highp float;
in vec2 vUV;
uniform sampler2D uTex; uniform vec2 uDir;
out vec4 oColor;
void main() {
  vec4 sum = texture(uTex, vUV) * 0.227;
  sum += (texture(uTex, vUV + uDir * 1.0) + texture(uTex, vUV - uDir * 1.0)) * 0.194;
  sum += (texture(uTex, vUV + uDir * 2.0) + texture(uTex, vUV - uDir * 2.0)) * 0.121;
  sum += (texture(uTex, vUV + uDir * 3.0) + texture(uTex, vUV - uDir * 3.0)) * 0.054;
  oColor = sum;
}
