# Shared Shader Architecture

Single source of truth: `shared/shaders/`. WebGL 2 and Android Vulkan consume
the same shader algorithm files; backend-specific interface code is generated
mechanically by `tools/shader-build.mjs`. No complete shader is copied into a
platform directory.

## Directory layout

```
shared/shaders/
  common/hsv.glsl              rgb2hsv / hsv2rgb used by lit + unlit
  lit.vert / lit.frag          BasicEffect-style per-pixel lit model shader
  unlit.vert / unlit.frag      sky / walls / HSB-graded unlit shader
  bb.vert / bb.frag            single camera-facing billboard
  bbq.vert / bbq.frag          instanced camera-facing billboard quad (static corner + per-instance centre/colour+alpha/size; additive premultiplied)
  smoke.vert / smoke.frag      3D Perlin smoke + soft depth fade
  plume.vert / plume.frag      volumetric engine flare cone
  glow.frag                    additive glow shell (uses plume.vert)
  post/fs.vert                 full-screen triangle vertex shader
  post/motion_blur.frag        per-object motion blur (2..32 taps)
  post/velocity_debug.frag     velocity buffer visualisation
  post/bright.frag             lens-flare bright pass
  post/blur.frag               separable blur
  post/focus_scene.frag        low-res world copy for focus veil
  post/composite.frag          final composite (flare, zoom, focus, UI)
  ui/quad.vert / quad.frag     full-screen textured UI quad (HUD + menus)
  ui/panel.vert / panel.frag   world-space ScreenUi panel
  ui/border.vert / border.frag projected panel border stroke
  ui/cursor.* / screen_cursor.*  VR gaze cursor
  shaders.json                 program + uniform/sampler interface manifest
```

Shared files are GLSL ES 3.00-compatible bodies without `#version` lines.
`#include "path"` directives are resolved relative to `shared/shaders/`.

## Web integration (Vite)

- `tools/vite-shader-plugin.mjs` intercepts imports of `shared/shaders/**/*.{vert,frag,glsl}`
  and returns a module exporting the resolved WebGL 2 source (`#version 300 es`
  prepended, includes expanded).
- The same plugin is registered in `vite.config.ts` (dev/build) and
  `vitest.config.ts` (unit tests).
- `src/engine/shaders.ts` re-exports the shared sources under their existing
  names (`LIT_VERT`, `LIT_FRAG`, ...), keeping renderer call sites intact.
  HUD and menu overlays both import `ui/quad.*`; `vrpanel.ts` imports its four
  UI program pairs from `shared/shaders/ui/`. No inline GLSL remains in
  TypeScript (`tests/shared-config.test.ts` enforces this).
- `shared/assets/` is served at `/assets/` by `tools/vite-shared-assets-plugin.mjs`
  in dev and copied into `dist/assets/` on build.

## Android / Vulkan integration

`tools/shader-build.mjs` reads `shared/shaders/shaders.json` and processes each
program pair:

1. Resolves includes and validates the declared uniform/sampler interface
   (every uniform in the manifest must exist in source and vice versa).
2. **WebGL 2 validation output:** `build/shaders/webgl/<program>.<stage>`.
3. **Vulkan GLSL 450 wrapper:**
   - strips `precision` statements;
   - merges all non-sampler uniforms across vertex+fragment into one `std140`
     uniform block `layout(set=0, binding=0) uniform IeUniforms { ... } ie;`
     and rewrites references to `ie.<name>` (uniform offset/size/type metadata
     is emitted to `shader_layout.json`; verified against SPIR-V Offset
     decorations);
   - places samplers at `set=1` with deterministic bindings in declaration
     order across stages;
   - assigns `layout(location=N)` to vertex outputs and matching fragment
     inputs by varying name, and adds `layout(location=0)` to bare fragment
     outputs.
   - prepends `#version 450`, compiles with
     `glslangValidator -V --target-env vulkan1.1` to `.spv` and validates with
     `spirv-val --target-env vulkan1.1` under `--validate`.

The Android Gradle build runs `tools/shader-build.mjs` and packages all SPIR-V
files plus `shader_layout.json` under APK assets `shaders/`. The native
`VulkanRenderer` loads the layout metadata, pre-indexes uniform member names
into offsets and drives UBO writes through that index; it does not use push
constants because several programs (e.g. `post_composite`) exceed the 128-byte
guaranteed push-constant minimum.

Instanced billboard interface (both backends consume the same `bbq.vert`):
locations 0–3 are `vec2 aCorner`, `vec3 iCenter`, `vec4 iColor`,
`float iSize`; WebGL2 binds the corner buffer plus an instanced buffer with
attribute divisors, and Vulkan creates two vertex bindings (binding 0 stride 8
vertex-rate; binding 1 stride 32 instance-rate). The billboard payload is 8
floats/instance (32 B), down from the former expanded 6-vertex/54-float layout.

## Validation

```sh
npm run shaders:build      # generate WebGL validation + Vulkan GLSL/SPIR-V/layout
npm run shaders:validate   # same + glslangValidator ES + SPIR-V + spirv-val
npm run config:validate    # shared config + shader manifest consistency
npm run shared:validate    # both
npm test                   # includes shader interface/source tests
```

Current status: all 18 programs validate for GLSL ES 3.00 and Vulkan 1.1
SPIR-V; `tests/shared-config.test.ts` compiles them when `glslangValidator` is
installed. Android packages all SPIR-V modules; the native renderer instantiates
the shared programs `lit` (pipelines `lit_opaque`, `lit_blend`,
`lit_blend_nocull`, `lit_add_alpha`), `unlit` (`unlit`, `unlit_sky`,
`unlit_blend`), `bbq` (additive batched billboards), `smoke` (3D Perlin smoke),
`plume` (engine plumes), `glow` (additive shells), `ui_quad` (software-painted
HUD/menus) and the post chain `post_bright`, `post_blur`, `post_focus_scene`,
`post_composite`. `post_motion_blur` / `post_velocity_debug` validate and
package but are not called by Web's present() either; the world-space UI
panel/border/cursor shaders validate/package for future VR support. Native
texture uploads zero hidden RGB where alpha is 0 to match browser image upload
behaviour (needed by `_flare2` and `_hexagon`), and native UI compositing
mirrors the Web overlay FBO response without changing shared shader sources.

## Backend differences to preserve

| Concern | WebGL 2 | Vulkan |
|---|---|---|
| Uniforms | default-block uniforms set via `gl.uniform*` | std140 UBO at set 0 binding 0 with offsets from `shader_layout.json` |
| Samplers | texture units 0..N, default uniforms | descriptor set 1 combined image samplers, deterministic bindings |
| Varyings | matched by name, no locations needed | explicit matching locations generated from vertex outputs |
| Precision | `precision highp/mediump` declared in shared source | stripped in Vulkan wrapper |
| Clip space | OpenGL NDC z [-1,1], Y up | Vulkan NDC z [0,1], Y down; native projection negates Y and remaps z |
| Winding | shared content is D3D CW; Web loader flips triangle indices on upload and uses CCW | native loader applies the same index flip and uses CCW front face |
| Float render targets | RG16F velocity requires `EXT_color_buffer_float` | R16G16_SFLOAT capability queried via format properties; fallback disables motion vectors |
| Sampler3D | WebGL2 built-in `sampler3D` | Vulkan image view type 3D + combined sampler; capability-gated |
| Winding/culling | `CULL_FACE BACK` per pass, disabled for billboards/UI | pipeline cull mode per pipeline |

## Adding or changing a shader

1. Edit/add the algorithm under `shared/shaders/` (and `shaders.json` if adding
   a program or interface).
2. Keep declarations portable: vertex inputs/fragment outputs use
   `layout(location=N)`; varyings use matching names; uniforms are plain
   scalar/vector/matrix declarations (the Vulkan generator wraps them).
3. Run `npm run shared:validate`, `npm test`, `npm run build`, and Android
   `./gradlew :app:assembleDebug`.
4. Never copy a shader into `android/` or `src/engine/shaders.ts` to fix a
   compile error; fix the shared source or the generator wrapper.
