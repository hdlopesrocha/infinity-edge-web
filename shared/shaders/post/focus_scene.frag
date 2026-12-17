precision highp float;
in vec2 vUV;
uniform sampler2D uSky; uniform sampler2D uModels;
uniform sampler2D uBloom; uniform sampler2D uBillboards;
out vec4 oColor;
void main() {
  vec3 col = texture(uSky, vUV).rgb;
  vec4 blurred = texture(uBloom, vUV);
  vec4 models = texture(uModels, vUV);
  col = col * (1.0 - blurred.a) + blurred.rgb;
  col = col * (1.0 - models.a) + models.rgb;
  col += texture(uBillboards, vUV).rgb;
  oColor = vec4(col, 1.0);
}
