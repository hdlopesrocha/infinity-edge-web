# Rendering Performance

This document records measured rendering baselines and optimization results.
No optimization is claimed without before/after measurements on the same
hardware, resolution, quality settings and scene.

## Methodology

- Web baseline tool: `node tools/perf-probe.mjs` (headless Chrome via CDP,
  deterministic manual frame stepping where possible; see the tool header for
  exact steps). Parameters: window size, device scale factor, levels
  (`menu`, `tt-easy-01`, `ctf-easy`), warm-up frames, measured frames.
- Metrics: frame-time average / p50 / p95 / p99, FPS, renderer stats
  (`draws`, `culled`), visible objects, JS heap (`performance.memory` where
  available), GL renderer string.
- Android measurements (once the native app runs on a device/emulator) use the
  same scenes and record GPU vendor/renderer, thermal status, resolution,
  quality profile, percentile frame times and per-pass GPU timings.
- Software rasterization results (SwiftShader/llvmpipe) are useful for
  regression and correctness only **not** as a mobile GPU performance proxy.

## Environment — 2026-12-16 Web baseline

| Item | Value |
|---|---|
| Host CPU | AMD Ryzen 9 6900HX, 16 logical CPUs |
| Host GPU | AMD Radeon 6900HX integrated (Mesa/llvmpipe path in headless runs unless noted) |
| RAM | 27 GiB |
| OS | Linux (Ubuntu 24.04 toolchain) |
| Browser | Google Chrome 153.0.8010.47 (headless, SwiftShader via `--use-angle=swiftshader`) |
| Web build | `npm run build` at commit `6fa1a0c` + Phase 0/1 changes (see git) |
| Window / DPR | 800x480 CSS, deviceScaleFactor 1 (canvas backing store 800x480 unless level sets otherwise) |
| Quality settings | Defaults: detail 2, distance 192, billboards on, zoom blur on, motion blur/flare on |
| Audio | disabled/not measured |

## Baseline results — 2026-12-17

Measured by `node tools/perf-probe.mjs https://127.0.0.1:5175 --frames 30 --out docs/perf-baseline-web.json`
against the Vite dev server (shaders loaded from `shared/shaders`, assets from
`shared/assets`). Method: open scene, wait for preload/scene build, stop RAF,
warm up 5 frames, then time 30 synchronous `renderer.onFrame(33.333)` calls
with `gl.finish()` after every frame. This captures JS update + GL command
submission + SwiftShader execution in that environment; it is a deterministic
regression harness, not a real-mobile-GPU benchmark.

| Scene | Frames | Avg ms | p50 ms | p95 ms | p99 ms | Avg FPS | Draws | Culled | Live objects | Canvas |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| menu (Background) | 30 | 2.063 | 1.000 | 8.100 | 8.700 | 484.65 | 76 | 1064 | 562 | 800x393 |
| game tt-easy-01 | 30 | 2.457 | 2.000 | 4.900 | 10.500 | 407.06 | 59 | 21980 | 11008 | 800x393 |
| game ctf-easy | 30 | 2.000 | 2.000 | 3.200 | 3.800 | 500.00 | 63 | 38008 | 19023 | 800x393 |

Renderer string reported by WebGL: `ANGLE (Google, Vulkan 1.3.0 (SwiftShader
Device (Subzero) (0x0000C0DE)), SwiftShader driver)`. The `culled` counts are
dominated by the 10k miniStar / 1k cloud billboards plus 8k asteroids in
CTF Easy; draw calls stay ~60 thanks to octree frustum culling and per-texture
billboard batching. Wall-clock RAF measurements on a real GPU browser and Android device
measurements remain to be collected. The existing `tools/verify.mjs` acceptance
run on `dist/` passed 16/17 checks; its RAF-based "stable frame rate" check
reported 10 FPS in this headless SwiftShader environment. The unmodified
baseline commit `6fa1a0c` run in the same environment also failed that check
(14 FPS), confirming the low RAF cadence is environmental rather than a
regression from the shader/asset migration; the synchronous probe above
measures actual render work at ~2 ms/frame.

## Native Android baseline (emulator) — 2026-12-17

- Device: Android 15 x86_64 emulator (`ie_test`, Google APIs image), Vulkan
  via `SwiftShader Device (Subzero)`, 640x320 surface.
- Build: `android/app/build/outputs/apk/debug/app-debug.apk` (debug, arm64-v8a + x86_64).
- Scene: shared C++ `ie::Game`, level `ctf-easy` (19 ships, 8k asteroids,
  frustum-culled each frame), sky `Sky1`, lit models, HUD strip via shared
  `ui_quad` shader.
- Observed log (emulator, FIFO present, 60 Hz loop): `fps=58.3 cpu=8.03ms
  draws=22 tris=17159` at ~10 s runtime; early frame ~13.7 ms CPU under
  SwiftShader. This validates startup/lifecycle/presentation; it is not a
  hardware GPU target result.
- Lifecycle test: KEYCODE_HOME triggered `APP_CMD_TERM_WINDOW`, re-entering the
  task triggered `APP_CMD_INIT_WINDOW`; the process kept running and frame
  count continued without reinitializing the CPU simulation.

## Known renderer cost structure (from source audit)

| Pass | Web target(s) | Resolution | Notes |
|---|---|---|---|
| Sky | `skyFbo` RGBA8 + shared depth | full | single dome draw, unlit, never blurred |
| Models | `sceneFbo` RGBA8 + velocity RG16F (if float targets) + depth24 | full | opaque/transparent models, plume/glow shells |
| Depth copy | `depthTex` | full | blit before transparent pass for soft smoke |
| Billboards/smoke | `bbFbo` RGBA8 | full | batched per texture + Perlin smoke batch |
| Motion blur | `blurA`/`blurB`/`bright` RGBA8 | full | 13-32 taps (adaptive samples) |
| Focus veil | `focusA`/`focusB` | quarter | blur + tint outside UI island |
| Lens flare | `flareA`/`flareB` | reduced (see `post.ts`) | bright pass + blur + 5 ghost taps |
| UI | `uiFbo` RGBA8 | full (canvas-sized) | Canvas2D-painted HUD/menu uploaded as texture |
| Composite | swapchain/canvas | full | sky + blurred + sharp + billboards + flare + UI + zoom blur taps (up to 16) + focus veil |
| Focus border | direct clear strips | full | post composite (not a texture pass) |

Full-resolution targets allocated in `src/engine/post.ts`: sky, scene color,
billboards, UI, depth copy, 2 blur ping-pong targets, bright target, 2 flare
targets, 2 quarter-res focus targets. On mobile tile-based GPUs this attachment
count and full-res bandwidth are the main optimization targets (merge passes,
DONT_CARE loads/stores, transient attachments, reduced-res effects).

## Optimization log

| Date | Change | Scene | Before | After | Result |
|---|---|---|---|---|---|
| — | Baseline recorded | — | — | — | Pending wall-clock/device measurement |
