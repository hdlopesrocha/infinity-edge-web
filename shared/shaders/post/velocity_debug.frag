precision highp float;
in vec2 vUV;
uniform sampler2D uVelocity;  // UV per frame, signed
uniform float uScale;
out vec4 oColor;
void main() {
  vec2 v = texture(uVelocity, vUV).xy * uScale;
  oColor = vec4(clamp(v.x, -1.0, 1.0) * 0.5 + 0.5,
                clamp(v.y, -1.0, 1.0) * 0.5 + 0.5,
                clamp(length(v), 0.0, 1.0), 1.0);
}
