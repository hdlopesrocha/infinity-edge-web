precision highp float;
in vec2 vUV;
uniform sampler2D uColor; uniform float uThreshold;
out vec4 oColor;
void main() {
  // Bright pass - used ONLY for the lens-flare ghosts now (the blur layer
  // takes stage 2 unfiltered): thresholding the whole layer and then feeding
  // it to the ghosts made them a mirrored second copy of the scene.
  vec3 c = texture(uColor, vUV).rgb;
  float l = dot(c, vec3(0.2126, 0.7152, 0.0722));
  float k = smoothstep(uThreshold, uThreshold + 0.4, l);
  oColor = vec4(c * k, 1.0);
}
