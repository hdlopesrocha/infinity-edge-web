precision highp float;
in vec2 vUV;
uniform sampler2D uSky; uniform sampler2D uModels;
uniform sampler2D uBloom; uniform sampler2D uFlareSrc;
uniform sampler2D uBillboards; uniform sampler2D uUI;
uniform vec4 uUIRect;  // normalized UI sub-rect sampled for this view (one eye)
uniform sampler2D uSceneBlur; // world-only low-res copy for the focus veil
uniform vec4 uFocusRect;      // UI rectangle in this view's UV (bottom-left)
uniform float uFocusQuadOn;   // 1 = use the projected panel silhouette below
uniform vec2 uFocusQuad0, uFocusQuad1, uFocusQuad2, uFocusQuad3;
uniform vec3 uFocusTint;      // player/team colour
uniform float uFocusAspect;   // view aspect, so the feather is round
uniform float uFocusFeather;  // UV height where the veil reaches full strength
uniform float uFocusStrength; // 0 disables the veil
uniform vec2 uFocusView;      // view size in physical pixels
uniform float uFocusBorderPx; // player-colour stroke just inside the UI edge
uniform sampler2D uFlareTex;
uniform float uFlare; uniform float uExposureKnee;
uniform vec2 uZoomCenter;  // screen point the ship is flying toward (UV)
uniform float uZoom;       // zoom-blur radius at the screen edge (UV)
uniform int uZoomSamples;  // taps along the zoom ray
out vec4 oColor;
void main() {
  // Stages 1, 2, 3 and 5 are single sharp taps. Only the blur (stage 4)
  // rides the zoom taps, so at speed the smeared copy stretches behind the
  // world while the models sit sharp on top of it, in spec order 1+4+2+3+5.
  int zn = (uZoom < 0.0005) ? 1 : clamp(uZoomSamples, 2, 16);
  vec2 zd = vUV - uZoomCenter;
  vec3 sky = texture(uSky, vUV).rgb;
  vec4 blur = vec4(0.0);
  for (int i = 0; i < 16; i++) {
    if (i >= zn) break;
    // Opposite direction: the blur trails away from the flight point
    // instead of collapsing toward it.
    vec2 uv = clamp(vUV + zd * (uZoom * (float(i) / float(zn))), vec2(0.0), vec2(1.0));
    blur += texture(uBloom, uv);
  }
  blur /= float(zn);
  vec4 models = texture(uModels, vUV);
  vec3 bb = texture(uBillboards, vUV).rgb;
  // 1 + 4 + 2 + 3: sky, blurred models, sharp models, billboards. The models
  // target is straight-alpha composited from a transparent clear, so its
  // colour already carries coverage: both copies go over as dst*(1-a) + rgb.
  // (mix() dimmed rgb by alpha a second time, which made the arena walls -
  // alpha ~0.1 - disappear.)
  vec3 col = sky;
  col = col * (1.0 - blur.a) + blur.rgb;      // 4: blurred models (no sky in it)
  col = col * (1.0 - models.a) + models.rgb;  // 2: sharp models on top
  col += bb;                                   // 3: billboards
  vec2 d = vUV - vec2(0.5);
  if (uFlare > 0.0) {
    vec3 flare = vec3(0.0);
    for (int i = 0; i < 5; i++) {
      float k = -0.35 + float(i) * 0.55;
      vec2 g = vec2(0.5) + d * (1.0 + k) * -1.0 + d * k;
      g = clamp(g, vec2(0.0), vec2(1.0));
      vec3 s = texture(uFlareSrc, g).rgb;
      vec2 fuv = (g - vec2(0.5)) * 1.5 + vec2(0.5);
      float shape = texture(uFlareTex, fuv).r * 0.5 + texture(uFlareTex, fuv.yx * 0.9).g * 0.5;
      flare += s * shape * (0.6 / (1.0 + float(i) * 0.8));
    }
    // The flare now reads the blurred layer, so keep its weight subtle.
    col += flare * uFlare * 0.35;
  }
  // Focus veil: outside the UI island the world is blurred and washed with
  // the player's colour. The signed distance starts at zero on the island
  // edge, so the menu/HUD itself sits in a sharp island and the effect ramps in
  // over uFocusFeather; inside the island the scene is untouched.
  float uiBorder = 0.0;
  if (uFocusStrength > 0.0) {
    float mask = 0.0;
    if (uFocusQuadOn > 0.5) {
      // The menu panel is viewed obliquely whenever the head turns; use the
      // actual four corners so the sharp island is the projected trapezoid,
      // not a wider axis-aligned box. Aspect-corrected coordinates keep the
      // feather round.
      vec2 p = vec2(vUV.x * uFocusAspect, vUV.y);
      vec2 q0 = vec2(uFocusQuad0.x * uFocusAspect, uFocusQuad0.y);
      vec2 q1 = vec2(uFocusQuad1.x * uFocusAspect, uFocusQuad1.y);
      vec2 q2 = vec2(uFocusQuad2.x * uFocusAspect, uFocusQuad2.y);
      vec2 q3 = vec2(uFocusQuad3.x * uFocusAspect, uFocusQuad3.y);
      vec2 e0 = q1 - q0, e1 = q2 - q1, e2 = q3 - q2, e3 = q0 - q3;
      // Outward normals; flip with the winding so either projection order works.
      float dir = ((q1.x - q0.x) * (q2.y - q0.y) -
                   (q1.y - q0.y) * (q2.x - q0.x)) >= 0.0 ? 1.0 : -1.0;
      float d0 = dot(p - q0, normalize(vec2(e0.y, -e0.x) * dir));
      float d1 = dot(p - q1, normalize(vec2(e1.y, -e1.x) * dir));
      float d2 = dot(p - q2, normalize(vec2(e2.y, -e2.x) * dir));
      float d3 = dot(p - q3, normalize(vec2(e3.y, -e3.x) * dir));
      float outsideD = max(max(d0, d1), max(d2, d3));
      mask = smoothstep(0.0, max(1e-4, uFocusFeather), max(0.0, outsideD)) * uFocusStrength;
    } else {
      vec2 halfSize = max(uFocusRect.zw * 0.5, vec2(1e-4));
      vec2 p = vUV - (uFocusRect.xy + uFocusRect.zw * 0.5);
      p.x *= uFocusAspect;
      halfSize.x *= uFocusAspect;
      vec2 outside = max(abs(p) - halfSize, vec2(0.0));
      mask = smoothstep(0.0, max(1e-4, uFocusFeather), length(outside)) * uFocusStrength;
    }
    if (mask > 0.0) {
      vec3 soft = texture(uSceneBlur, vUV).rgb;
      float lum = dot(soft, vec3(0.2126, 0.7152, 0.0722));
      // Keep the scene's luminance but pull its hue toward the team colour;
      // a little additive tint keeps dark space from going muddy grey.
      vec3 tinted = mix(soft, uFocusTint * (0.18 + lum * 1.45), 0.52) + uFocusTint * 0.025;
      col = mix(col, tinted, mask);
    }
    // The veil is zero on the rectangle edge and ramps outward. Mark that
    // exact boundary with a player-colour stroke just inside it, so every flat
    // UI island has a visible 2 CSS px frame. Pixel distances keep the stroke
    // even on the X and Y axes. In XR the menu quad is stroked after the panel
    // is drawn (renderer.focusQuad), so skip the AABB stroke here.
    if (uFocusBorderPx > 0.0 && uFocusQuadOn < 0.5) {
      vec2 rectMax = uFocusRect.xy + uFocusRect.zw;
      vec2 pxFromEdge = min(vUV - uFocusRect.xy, rectMax - vUV) * uFocusView;
      float inside = step(uFocusRect.x, vUV.x) * step(vUV.x, rectMax.x) *
                     step(uFocusRect.y, vUV.y) * step(vUV.y, rectMax.y);
      uiBorder = inside * step(min(pxFromEdge.x, pxFromEdge.y), uFocusBorderPx);
    }
  }
  // 5: the UI on top, unblurred - sampled from this view's own sub-rect so
  // each eye gets its undistorted copy at the same relative position.
  vec4 ui = texture(uUI, uUIRect.xy + vUV * uUIRect.zw);
  col = mix(col, ui.rgb, ui.a);
  // The frame belongs on top of the UI, not under it, so the exact boundary
  // stays legible even when a panel border reaches the rectangle edge.
  col = mix(col, uFocusTint, uiBorder);
  // gentle knee above 1.0 so additive highlights roll off instead of clipping
  vec3 over = max(vec3(0.0), col - 1.0);
  col = col - over * uExposureKnee;
  oColor = vec4(col, 1.0);
}
