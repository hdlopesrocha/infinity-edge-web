precision highp float;
in vec2 vUV; in vec3 vColor; in float vAlpha;
uniform sampler2D uTex;
layout(location = 0) out vec4 oColor;
void main() {
  vec4 t = texture(uTex, vUV);
  // Premultiplied colour, zero coverage: batched billboards (starfield,
  // nebula, debris sprites) are additive backdrops. Writing real coverage
  // made the composite draw them sharp on top of the blurred layer and hide
  // the motion blur completely.
  oColor = vec4(vColor * t.rgb * vAlpha * t.a, 0.0);
}
